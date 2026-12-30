/* SPDX-License-Identifier: MIT */
/* Copyright © 2026 Andrew Haines */

/*
 * libsgxemu: a model of a PowerVR SGX core and its SoC wrapper, written from
 * this repository's docs (docs/porting/sgx544-emulator.md). The library knows
 * nothing about the bus it sits on: a front end (a QEMU device, a test, the
 * fake GPU) gives it register accesses, a clock and DMA into guest memory,
 * and takes its interrupt line.
 */
#ifndef SGXEMU_H
#define SGXEMU_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct sgxemu;
struct sgxemu_profile;

/* What the front end does for the model. Every callback gets @opaque. */
struct sgxemu_host {
	void *opaque;
	/*
	 * Bus-master access to system memory at bus address @addr (the address the
	 * GPU's page tables and directory lists hold). Returns 0, or -1 for an
	 * address with no memory behind it.
	 */
	int (*dma_read)(void *opaque, uint64_t addr, void *buf, size_t len);
	int (*dma_write)(void *opaque, uint64_t addr, const void *buf, size_t len);
	/* The interrupt line's level. */
	void (*irq)(void *opaque, int level);
	/* A line of the model's own log (no newline); may be NULL. */
	void (*log)(void *opaque, const char *line);
	/*
	 * The device is on a bus with no SoC wrapper around it (a PCI function): a profile's
	 * wrapper registers then don't exist, and its interrupt reaches the host as it is.
	 */
	bool no_wrapper;
};

/* Log classes, ORed into sgxemu_set_trace(). */
#define SGXEMU_TRACE_REGS_SHIFT		0	/* host register accesses */
#define SGXEMU_TRACE_REGS_FLAG		(1u << SGXEMU_TRACE_REGS_SHIFT)
#define SGXEMU_TRACE_TASKS_SHIFT	1	/* PDS programs and USSE tasks started and ended */
#define SGXEMU_TRACE_TASKS_FLAG		(1u << SGXEMU_TRACE_TASKS_SHIFT)
#define SGXEMU_TRACE_INSNS_SHIFT	2	/* every USSE instruction */
#define SGXEMU_TRACE_INSNS_FLAG		(1u << SGXEMU_TRACE_INSNS_SHIFT)
#define SGXEMU_TRACE_MMU_SHIFT		3	/* page faults */
#define SGXEMU_TRACE_MMU_FLAG		(1u << SGXEMU_TRACE_MMU_SHIFT)
#define SGXEMU_TRACE_UREGS_SHIFT	4	/* the microkernel's str and event tasks' stores, with PCs */
#define SGXEMU_TRACE_UREGS_FLAG		(1u << SGXEMU_TRACE_UREGS_SHIFT)
#define SGXEMU_TRACE_RENDERS_SHIFT	5	/* each render: the cores kicked, each one's tiles */
#define SGXEMU_TRACE_RENDERS_FLAG	(1u << SGXEMU_TRACE_RENDERS_SHIFT)

/* The most cores a part has (the SGX544 family's sixteen), for struct sgxemu_stats. */
#define SGXEMU_MAX_CORES		16

/* The profiles built in, by name ("a31-mp2", "omap4470", ...); NULL if unknown. */
const struct sgxemu_profile *sgxemu_profile_find(const char *name);
/* The i-th profile, or NULL past the last. */
const struct sgxemu_profile *sgxemu_profile_get(unsigned int i);
const char *sgxemu_profile_name(const struct sgxemu_profile *p);
const char *sgxemu_profile_desc(const struct sgxemu_profile *p);
/* The register window's size in bytes, and the SoC's own base and interrupt (for a device tree). */
/* the cores the part has */
unsigned int sgxemu_profile_cores(const struct sgxemu_profile *p);
/* the USSE pipes a core has, 0 where the profile doesn't say (a USSE1 part) */
unsigned int sgxemu_profile_pipes(const struct sgxemu_profile *p);
uint32_t sgxemu_profile_window_bytes(const struct sgxemu_profile *p);
uint64_t sgxemu_profile_soc_base(const struct sgxemu_profile *p);
unsigned int sgxemu_profile_soc_irq(const struct sgxemu_profile *p);
/* The device-tree compatible a guest kernel binds the emulated device with. */
const char *sgxemu_profile_dt_compatible(const struct sgxemu_profile *p);
/* The real PCI function's vendor and device IDs: false where the profile names none. */
bool sgxemu_profile_pci_id(const struct sgxemu_profile *p, uint16_t *vendor, uint16_t *device);
/* sgxemu-pci's device ID under QEMU's vendor ID where the profile has no real one; 0: none */
uint16_t sgxemu_profile_emu_pci_device(const struct sgxemu_profile *p);

struct sgxemu *sgxemu_create(const struct sgxemu_profile *p, const struct sgxemu_host *host);
void sgxemu_destroy(struct sgxemu *e);

/* Power-on state: everything the model holds goes back to its reset values. */
void sgxemu_power_on(struct sgxemu *e);

/* A 32-bit register access at byte offset @off in the window. */
uint32_t sgxemu_read(struct sgxemu *e, uint32_t off);
void sgxemu_write(struct sgxemu *e, uint32_t off, uint32_t val);

/*
 * Time. The front end says what time it is (ns, monotonic); the model's
 * counters and timers follow, and any timer event that is due is raised.
 * sgxemu_next_event_ns() is when the model next needs to be told (UINT64_MAX:
 * nothing pending).
 */
void sgxemu_set_time(struct sgxemu *e, uint64_t now_ns);
uint64_t sgxemu_next_event_ns(const struct sgxemu *e);

/*
 * Work. Kicks and events queue tasks; sgxemu_run() runs them, at most
 * @max_insns USSE instructions (0: no limit). Returns true if work is left.
 * A front end runs it outside its register-access handler, so the host sees a
 * task finish some time after its kick, as on the hardware.
 */
bool sgxemu_run(struct sgxemu *e, uint64_t max_insns);
bool sgxemu_busy(const struct sgxemu *e);

void sgxemu_set_trace(struct sgxemu *e, uint32_t flags);

/* Counters for tests: tasks started, instructions run, faults, a bus hang (a core read with its clocks off). */
struct sgxemu_stats {
	uint64_t event_tasks;
	uint64_t emitted_tasks;
	uint64_t insns;
	uint64_t mmu_faults;
	uint64_t bus_hangs;
	uint64_t stalled_tasks;
	uint64_t unknown_insns;
	uint64_t renders;		/* 3D kicks run, a core each */
	uint64_t tiles;
	uint64_t core_tiles[SGXEMU_MAX_CORES];	/* the tiles each core drew */
	uint64_t pixel_tasks;
	uint64_t ta_kicks;
	uint64_t vertex_tasks;		/* the TA's state and vertex tasks */
	uint64_t ta_triangles;		/* triangles binned */
	uint64_t suspends;		/* the suspend word's restarts of its task */
};
void sgxemu_get_stats(const struct sgxemu *e, struct sgxemu_stats *s);

/* The last error the model stopped a task on (an unknown word, a fault); "" if none. */
const char *sgxemu_last_error(const struct sgxemu *e);
/* Forget it, so the next one shows (a host running one probe after another). */
void sgxemu_clear_error(struct sgxemu *e);

/*
 * Read or write GPU memory at device address @va as the 3D sees it (core 0's 3D page
 * tables): 0, or -1 on a fault. For a host showing or checking what was drawn.
 */
int sgxemu_gpu_read(struct sgxemu *e, uint32_t va, void *buf, size_t len);
int sgxemu_gpu_write(struct sgxemu *e, uint32_t va, const void *buf, size_t len);

/*
 * The target the pixel back end last stored to: its device address, size in
 * pixels and pitch in pixels (32-bit words). false if nothing was stored yet.
 */
bool sgxemu_last_store(const struct sgxemu *e, uint32_t *va, uint32_t *width, uint32_t *height,
		       uint32_t *pitch);

#ifdef __cplusplus
}
#endif

#endif /* SGXEMU_H */
