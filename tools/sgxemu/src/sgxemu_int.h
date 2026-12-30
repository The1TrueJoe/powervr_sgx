/* SPDX-License-Identifier: MIT */
/* Copyright © 2026 Andrew Haines */

/* libsgxemu's internals: the profile, the register banks, the EDM and its tasks. */
#ifndef SGXEMU_INT_H
#define SGXEMU_INT_H

#include <stdarg.h>

#include "../include/sgxemu.h"
#include "sgxemu_hw.h"

_Static_assert(SGX_MAX_CORES == SGXEMU_MAX_CORES, "struct sgxemu_stats counts every core");

enum sgxemu_family {
	SGXEMU_FAMILY_SGX544,
	SGXEMU_FAMILY_SGX545,
	SGXEMU_FAMILY_SGX530,
	SGXEMU_FAMILY_SGX535,	/* the SGX530's identity and reset, the SGX545's BIF and USE */
};

enum sgxemu_isa {
	SGXEMU_ISA_USSE2,	/* SGX543/544/554: mesa/src/sgx/isa/sgx2.xml */
	SGXEMU_ISA_USSE1,	/* SGX530/535/540/545: sgx.xml (usse1.c) */
};

enum sgxemu_wrapper {
	SGXEMU_WRAPPER_NONE,
	SGXEMU_WRAPPER_TI_OCP,	/* OCP_DEBUG_CONFIG b31 lets the interrupt through */
};

enum sgxemu_bus {
	SGXEMU_BUS_MMIO,	/* a device-tree SoC: ARM virt in QEMU */
	SGXEMU_BUS_PCI,		/* the SGX545 of the CE5300 and Cedarview: x86, a PCI BAR */
};

/* One device, as far as our docs know it. A field marked guess in profile.c is one. */
struct sgxemu;

/*
 * What one core of the family does beyond the registers every core shares: its kicks and
 * the work they start (sgx544.c for the SGX544). NULL in a profile whose core has none
 * modeled yet; it then has its registers and the EDM only.
 */
struct sgxemu_core_ops {
	/* a register write the core acts on: true if it took the write */
	bool (*write)(struct sgxemu *e, unsigned int core, uint32_t off, uint32_t v);
	bool (*pending)(const struct sgxemu *e);	/* kicked work waits */
	void (*run)(struct sgxemu *e);			/* run some of it */
	void (*destroy)(struct sgxemu *e);		/* free what it holds */
};
extern const struct sgxemu_core_ops sgxemu_sgx544_ops;
extern const struct sgxemu_core_ops sgxemu_sgx545_ops;

struct sgxemu_profile {
	const char *name;
	const char *desc;
	enum sgxemu_family family;
	enum sgxemu_isa isa;
	enum sgxemu_bus bus;
	enum sgxemu_wrapper wrapper;
	unsigned int cores;
	/* USSE pipes a core, for the time estimate's instances side by side (0: the SGX544's
	 * four); the model runs a task's instances one by one whatever it is */
	unsigned int pipes;
	bool master;			/* a master bank at 0x4000 and core banks above it */
	uint32_t core_id_off, core_rev_off;
	uint32_t core_id, core_rev;	/* what bank 0 and each core read */
	uint32_t master_core_id, master_core_rev;
	uint32_t clock_hz;
	uint32_t window_bytes;
	uint64_t soc_base;		/* the SoC's own address for the window, 0 if not in our docs */
	unsigned int soc_irq;		/* the SoC's interrupt (GIC SPI number), 0 if not in our docs */
	unsigned int num_dir_lists;
	bool pds_2dword_interleave;
	bool clocks_off_at_power_on;	/* bank 0 and the cores hang the bus until the master's clock writes */
	uint32_t master_clkgate_4008;	/* what the master's 0x4008 reads; 0: by the core count */
	const char *dt_compatible;	/* the emulated device's, for the guest */
	uint16_t pci_vendor, pci_device;
	/* USE_CODE_BASE_n: the address field (b0 up) and its unit (pvrsgx_core.c's shifts) */
	uint32_t code_base_addr_mask;
	unsigned int code_base_unit_shift;
	/* the SGX530's: a DOUTU's offset in bytes (PDS.md "Word 0 on the SGX530"), the event
	 * PDS base an offset from PDS_EXEC_BASE (pvrsgx_fw.c event_pds_addr()) */
	bool doutu_offset_bytes;
	bool event_pds_offset;
	uint16_t emu_pci_device;	/* sgxemu-pci's device ID under QEMU's vendor ID, with no real one */
	const struct sgxemu_core_ops *ops;	/* the core's own work, or NULL */
};

/* The SGX530's register layout for identity, reset, invalidates and BIF_INT_STAT: the
 * SGX530's and the SGX535's (docs/porting/cores/sgx535.md "Where the SGX535 is the SGX530") */
static inline bool sgxemu_layout_530(const struct sgxemu_profile *p)
{
	return p->family == SGXEMU_FAMILY_SGX530 || p->family == SGXEMU_FAMILY_SGX535;
}

/* A core's registers, or the master's, as plain words with the model's side effects on top. */
struct sgxemu_bank {
	uint32_t w[SGX_BANK_WORDS];
};

struct sgxemu_pixel;
struct sgxemu_ta_task;
struct sgxemu_ta;
struct sgxemu_ta_scene;
struct sgxemu_tile;
struct sgx545_ta;
struct sgx545_3d;

/* output registers a task has: a TA state task's block runs to o17 */
#define SGXEMU_USSE_OUTPUTS		32
#define SGXEMU_USSE_IREGS		4
#define SGXEMU_USSE_IREG_LANES		4

/*
 * A 2 x 2 quad of pixel tasks run a step at a time together, so that a sample's derivatives
 * can take the neighbors' coordinates. Index bit 0 is x, bit 1 is y. A task records the
 * coordinate of each sample it has run, so a neighbor that runs the same sample later in
 * the step still sees the value from before the sample wrote its destination.
 */
#define SGXEMU_QUAD_TASKS		4
#define SGXEMU_QUAD_STATE_WORDS		4	/* a sample's state words (pixel.h SGXEMU_PDS_DOUTT_WORDS) */
#define SGXEMU_QUAD_X_FLAG		1u
#define SGXEMU_QUAD_Y_FLAG		2u
#define SGXEMU_QUAD_COORD_COMPS		3
struct sgxemu_quad {
	struct sgxemu_task *t[SGXEMU_QUAD_TASKS];	/* NULL: no task at that place */
	bool has[SGXEMU_QUAD_TASKS];
	bool covered[SGXEMU_QUAD_TASKS];		/* false: a helper */
	/* each task's last sample's state words (smp_state), and where that sample ran */
	bool has_state[SGXEMU_QUAD_TASKS];
	uint32_t state_pc[SGXEMU_QUAD_TASKS];
	uint32_t state[SGXEMU_QUAD_TASKS][SGXEMU_QUAD_STATE_WORDS];
	uint32_t smp_pc[SGXEMU_QUAD_TASKS];		/* where the recorded sample ran */
	float coord[SGXEMU_QUAD_TASKS][SGXEMU_QUAD_COORD_COMPS];
	/* which quad this is (struct sgxemu quad_serial, from 1): the owner of a lock it took */
	uint64_t serial;
};

/*
 * hardware: a predicated branch is decided once for the tasks that run together, by the first of
 * them, and the others follow it whatever their own predicate says: a pixel's 2 x 2 by its even x,
 * even y pixel (sgx544-a31.md, sgx_seam544 decider), a vertex task's four by the first (usse2-isa.md
 * "A divergent branch"). The first task's decisions, in the order it made them; the first runs ahead
 * of the others or a step at a time with them. A decision past its last is the task's own.
 */
#define SGXEMU_LEAD_WORD_BITS	32u
#define SGXEMU_LEAD_DECISIONS	(1u << 24)
struct sgxemu_lead {
	uint32_t n;		/* decisions made */
	uint32_t taken[SGXEMU_LEAD_DECISIONS / SGXEMU_LEAD_WORD_BITS];
};

/*
 * What a task ran, counted as it runs for the time estimate (SGXEMU_TIME, sgx544_time.c):
 * every word it issued, a predicate's false ones too, and of those the words
 * sgxemu_usse2_time_flags() marks. The interpreter and the code cache count alike
 * (sgxemu_time_word()), so SGXEMU_JIT_CHECK compares the counts too.
 */
struct sgxemu_task_time {
	uint32_t words;
	uint32_t four_lane;		/* class 0x01 words over four lanes of an internal register */
	uint32_t samples;		/* smp: a read the program makes (a dependent read) */
	uint32_t scalar;		/* fscalar: frcp, frsq, flog2, fexp2 */
	uint32_t sa_cost;		/* hundredths of a word: its sa operand reads (SGXEMU_TIME_SA) */
};

/* sgxemu_usse2_time_flags(): what the time estimate counts a word as, beside a word */
#define SGXEMU_TIME_WORD_FOUR_LANE_SHIFT	0
#define SGXEMU_TIME_WORD_FOUR_LANE_FLAG		BIT(SGXEMU_TIME_WORD_FOUR_LANE_SHIFT)
#define SGXEMU_TIME_WORD_SAMPLE_SHIFT		1
#define SGXEMU_TIME_WORD_SAMPLE_FLAG		BIT(SGXEMU_TIME_WORD_SAMPLE_SHIFT)
#define SGXEMU_TIME_WORD_SCALAR_SHIFT		2
#define SGXEMU_TIME_WORD_SCALAR_FLAG		BIT(SGXEMU_TIME_WORD_SCALAR_SHIFT)
/* what the word's sa (bank 3) operands cost past its word, in hundredths of a word (the
 * measured table, usse2_float.c sa_cost()) */
#define SGXEMU_TIME_WORD_SA_COST_SHIFT		8
#define SGXEMU_TIME_WORD_SA_COST_BITS		0xffu

/*
 * the index registers (usse2.c's destination bank 6): two per core; an indexed operand
 * reads the second's (hardware, round 4). Model: unwritten, an indexed read gives 0, as the
 * tablet's first read after loading the module did
 */
#define SGXEMU_IDX_REGS			2
#define SGXEMU_IDX_POWER_ON_RAW		0xffffffffu

/* the MOE's operands: dst, src0, src1, src2 (usse2.c, smlsi) */
#define SGXEMU_MOE_OPERANDS		4
enum { SGXEMU_MOE_DST, SGXEMU_MOE_SRC0, SGXEMU_MOE_SRC1, SGXEMU_MOE_SRC2 };

/*
 * The GPU's locks (usse2.c K_LOCK; hardware, A31 2026-12-27, usse2-isa.md "lock and
 * release"): eight, shared by every task; one held stays held after its task ends and across
 * the soft reset, until a release or the power-up
 */
#define SGXEMU_LOCKS			8

struct sgxemu_task {
	uint32_t pc;			/* device address of the next instruction */
	uint32_t link;			/* br [link]'s return address, for lapc */
	uint32_t code_base;		/* the USE code base the task started in */
	/* USSE1 (usse1.h): idx1 and idx2 (idx[1], idx[2]), the format control (setfc) and
	 * the MOE state (smlsi: each operand slot's increment, or its swizzle) */
	uint32_t idx[3];
	uint8_t fc;
	int8_t moe_inc[4];
	bool moe_swz[4];
	uint8_t moe_sel[4];
	uint32_t entry;			/* its first instruction: the suspend word starts it there again */
	uint32_t r[128], pa[128], o[SGXEMU_USSE_OUTPUTS], i[4];
	/* USSE1: the last words run, for the stall note (usse1.c) */
	uint32_t hist_pc[8];
	uint64_t hist_w[8];
	unsigned int hist_n;
	/* the internal registers i0-i3, four 32-bit lanes each (usse2_float.c) */
	uint32_t iv[SGXEMU_USSE_IREGS][SGXEMU_USSE_IREG_LANES];
	bool p[4];
	/* USSE2: an smlsi ran, and moe_inc (by SGXEMU_MOE_*) replaces the 1 each operand starts with */
	bool moe_set;
	/*
	 * the MOE's operand offsets smoa and smbo set and imo adds to (usse2.c USSE_MOE_*), and
	 * whether any is not zero
	 */
	int16_t moe_off[SGXEMU_MOE_OPERANDS];
	bool moe_off_on;
	unsigned int mem_ops;		/* memory operations so far */
	bool limited;			/* shares the EDM's ten memory operations (sgxemu limited_ops) */
	bool ran_fa44;			/* fa440700 ran: the EDM may start another event task */
	bool suspended;			/* the suspend word started it again (usse2.c USSE_WORD_SUSPEND_RAW) */
	bool event;			/* started by an event, not an emit */
	unsigned int core;
	/* a 3D task (pixel, end of tile): its pixel and tile; NULL for the EDM's tasks */
	struct sgxemu_pixel *pix;
	/* a TA task (a draw's state or vertex task): what its emit.t1 hands on; NULL otherwise */
	struct sgxemu_ta_task *ta;
	bool failed;			/* a 3D task stopped on something the model doesn't run */
	bool killed;			/* a pixel task's atst8 killed its pixel */
	/* a pixel task's depthf ran: its pixel's depth, float32 bits (usse2.c USSE_DEPTHF_*) */
	bool depth_out;
	uint32_t depth_raw;
	struct sgxemu_quad *quad;	/* a pixel task run in a quad, or NULL */
	/* USSE2: the decisions of the tasks it runs with, whether it makes them, its next one's number */
	struct sgxemu_lead *lead;
	bool leads;
	uint32_t decision;
	bool clockwise;			/* its primitive is wound clockwise in memory */
	unsigned int quad_idx;
	bool has_phase1;		/* a phas.i named the next phase: */
	uint32_t phase1;		/* its first instruction's device address */
	/* the lines of r, pa and the internal registers written since the task was made
	 * (SGXEMU_TASK_DIRTY_*), and whether any output past the kept ones: sgx544_3d.c
	 * resets only those for the next pixel */
	uint32_t dirty;
	/* what it ran, for the time estimate (sgx544_time.c); last, so a reset clears it */
	struct sgxemu_task_time time;
};

/*
 * A task's dirty lines: r and pa in lines of SGXEMU_TASK_LINE_REGS registers, a bit each,
 * and one bit for all the internal registers. Every write to r, pa or iv marks its line.
 */
#define SGXEMU_TASK_LINE_REGS		16
#define SGXEMU_TASK_DIRTY_R_SHIFT	0
#define SGXEMU_TASK_DIRTY_R_MASK	GENMASK(7, 0)
#define SGXEMU_TASK_DIRTY_PA_SHIFT	8
#define SGXEMU_TASK_DIRTY_PA_MASK	GENMASK(15, 8)
#define SGXEMU_TASK_DIRTY_IV_SHIFT	16
#define SGXEMU_TASK_DIRTY_IV_FLAG	BIT(SGXEMU_TASK_DIRTY_IV_SHIFT)
/* the outputs past the ones a pixel keeps in its tile (pixel.h SGXEMU_PIXEL_OUTPUTS) */
#define SGXEMU_TASK_KEPT_OUTPUTS	4
#define SGXEMU_TASK_DIRTY_OHI_SHIFT	17
#define SGXEMU_TASK_DIRTY_OHI_FLAG	BIT(SGXEMU_TASK_DIRTY_OHI_SHIFT)

/* whether @t takes a predicated branch whose predicate it has as @holds */
static inline bool sgxemu_branch_taken(struct sgxemu_task *t, bool holds)
{
	struct sgxemu_lead *l = t->lead;
	uint32_t n, bit;

	if (!l || t->decision >= SGXEMU_LEAD_DECISIONS)
		return holds;
	n = t->decision++;
	bit = 1u << (n % SGXEMU_LEAD_WORD_BITS);
	if (!t->leads)
		return n < l->n ? !!(l->taken[n / SGXEMU_LEAD_WORD_BITS] & bit) : holds;
	if (holds)
		l->taken[n / SGXEMU_LEAD_WORD_BITS] |= bit;
	else
		l->taken[n / SGXEMU_LEAD_WORD_BITS] &= ~bit;
	l->n = n + 1;
	return holds;
}

/* one word a task issued, with its sgxemu_usse2_time_flags() */
static inline void sgxemu_time_word(struct sgxemu_task *t, uint32_t flags)
{
	t->time.words++;
	t->time.four_lane += (flags >> SGXEMU_TIME_WORD_FOUR_LANE_SHIFT) & 1u;
	t->time.samples += (flags >> SGXEMU_TIME_WORD_SAMPLE_SHIFT) & 1u;
	t->time.scalar += (flags >> SGXEMU_TIME_WORD_SCALAR_SHIFT) & 1u;
	t->time.sa_cost += (flags >> SGXEMU_TIME_WORD_SA_COST_SHIFT) & SGXEMU_TIME_WORD_SA_COST_BITS;
}

/* the dirty bit of r @idx, of pa @idx (each below 128) */
static inline uint32_t sgxemu_task_dirty_r(unsigned int idx)
{
	return BIT(SGXEMU_TASK_DIRTY_R_SHIFT + idx / SGXEMU_TASK_LINE_REGS);
}

static inline uint32_t sgxemu_task_dirty_pa(unsigned int idx)
{
	return BIT(SGXEMU_TASK_DIRTY_PA_SHIFT + idx / SGXEMU_TASK_LINE_REGS);
}

static inline uint32_t sgxemu_task_dirty_o(unsigned int idx)
{
	return idx >= SGXEMU_TASK_KEPT_OUTPUTS ? SGXEMU_TASK_DIRTY_OHI_FLAG : 0;
}

#define SGXEMU_TASK_QUEUE		16
#define SGXEMU_LOG_BYTES		512

#define SGXEMU_RING_ENTRIES	128
#define SGXEMU_RING_DUMPS_MAX	12
enum { SGXEMU_RING_HOST_WR, SGXEMU_RING_GPU_WR, SGXEMU_RING_HOST_RD, SGXEMU_RING_RAISE };
void sgxemu_ring(struct sgxemu *e, unsigned int kind, uint32_t off, uint32_t v);
void sgxemu_ring_dump(struct sgxemu *e, const char *why);

struct sgxemu {
	const struct sgxemu_profile *p;
	struct sgxemu_host host;
	uint32_t trace;
	char err[SGXEMU_LOG_BYTES];
	struct sgxemu_stats stats;

	bool clocks_on;			/* the master's clock writes have been made */
	unsigned int cores_on;		/* the cores MASTER_CORE enables, at most the part's */
	struct sgxemu_bank master;	/* the master's own (bank 0 on a one-core part is core 0) */
	struct sgxemu_bank core[SGX_MAX_CORES];
	uint32_t ocp_debug_config;
	int irq_level;
	/* each core's secondary attributes: they persist between tasks */
	uint32_t sa[SGX_MAX_CORES][128];
	/*
	 * an EDM task's write to sa holds only once a DOUTD has loaded the core's secondaries
	 * since the reset (hardware, round 4); until then it is dropped
	 */
	bool sa_loaded[SGX_MAX_CORES];
	/*
	 * each core's index registers, written as destination bank 6 (usse2.c): they survive
	 * the soft reset (hardware, round 4); SGXEMU_IDX_POWER_ON_RAW until written
	 */
	uint32_t idx[SGX_MAX_CORES][SGXEMU_IDX_REGS];

	/* time */
	uint64_t now_ns, timer_base_ns;
	uint64_t event_timer_next_ns[SGX_MAX_CORES];

	/* the EDM: whether it may start an event task, and what is waiting */
	bool edm_wedged;		/* a task ended without fa440700 */
	bool edm_running;
	unsigned int event_pending;	/* event tasks asked for while one ran */
	uint32_t event_pending_in0[SGXEMU_TASK_QUEUE];	/* their causes, oldest first */
	uint32_t event_pending_in2[SGXEMU_TASK_QUEUE];	/* and their in2 (the doorbell's) */
	uint32_t doorbells;		/* EVENT_KICK writes since the reset (in2 b16 up) */
	unsigned int timer_starts;	/* the event timer's starts since the reset */
	/*
	 * the memory operations limited tasks have made since the reset: ten in all, shared by
	 * every limited task (hardware, round 4); the eleventh stalls its task
	 */
	unsigned int limited_ops;
	/*
	 * the locks held (a bit each, SGXEMU_LOCKS), the quad that took each (its serial; 0: a
	 * task outside a quad) and that quad's tasks that have passed its lock word: the four
	 * instances of a pixel task share the lock (hardware, A31, S4 and Fire 2026-12-27)
	 */
	uint32_t locks_held;
	uint64_t lock_quad[SGXEMU_LOCKS];
	uint32_t lock_tasks[SGXEMU_LOCKS];
	uint64_t quad_serial;		/* the last quad's (struct sgxemu_quad serial) */
	/* an event came while a stalled task held the EDM: 0x0b10 b16 reads clear (round 4) */
	bool edm_refused;
	uint32_t emit_queue[SGXEMU_TASK_QUEUE];
	uint32_t emit_ctrl[SGXEMU_TASK_QUEUE];
	uint32_t emit_in[SGXEMU_TASK_QUEUE];		/* the emit's third operand */
	unsigned int emit_flags[SGXEMU_TASK_QUEUE];	/* SGXEMU_PDS_RUN_* */
	unsigned int emit_n;
	unsigned int emit_held;		/* of those, the live event task's: they start only if it ends with fa440700 */
	struct sgxemu_task task;
	bool task_live;
	uint32_t tasks_ended_fa44;
	/* the 3D: the cores whose 0x0428 kick waits, the tile it works on */
	uint32_t kick_3d;
	uint32_t kick_ta;
	struct sgxemu_ta *ta;		/* the TA's state and scene (sgx544_ta.c) */
	struct sgx545_ta *ta545;	/* the SGX545's TA (sgx545_ta.c) */
	struct sgx545_3d *r545;		/* the SGX545's 3D (sgx545_3d.c) */
	const struct sgxemu_ta_scene *scene_3d;	/* the scene the running 3D render draws */
	struct sgxemu_tile *tile;
	/* the PBE's last target (sgxemu_last_store()) */
	bool stored;
	uint32_t store_va, store_w, store_h, store_pitch;
	/* the DCU invalidate (sgxsim.py DcuInvalModel): reads left before its done bit */
	int dcu_pending;
	/* the last register traffic, dumped when the host resets the USE (#821) */
	struct { uint8_t kind; uint32_t off, v; } ring[SGXEMU_RING_ENTRIES];
	unsigned int ring_n, ring_dumps;
	/* the USSE2 code cache and JIT (usse2_jit.c), NULL when SGXEMU_JIT=0 */
	struct sgxemu_jit *jit;
	/* the time estimate (sgx544_time.c), NULL unless SGXEMU_TIME is set */
	struct sgxemu_time *time;
};

/*
 * A task's write to sa is dropped: an EDM task's (not a 3D or TA task's) before a DOUTD has
 * loaded its core's secondaries since the reset (hardware, round 4: limm and or to sa from
 * event and emitted tasks did not hold until an h7 DOUTD had loaded sa0-47; after it both
 * held, into the next run)
 */
static inline bool sgxemu_sa_write_dropped(const struct sgxemu *e, const struct sgxemu_task *t)
{
	return !t->pix && !t->ta && !e->sa_loaded[t->core];
}

/* core.c */
void sgxemu_logf(struct sgxemu *e, uint32_t cls, const char *fmt, ...)
	__attribute__((format(printf, 3, 4)));
void sgxemu_fail(struct sgxemu *e, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
uint32_t sgxemu_window_read(struct sgxemu *e, uint32_t off, bool from_gpu);
void sgxemu_window_write(struct sgxemu *e, uint32_t off, uint32_t val, bool from_gpu);
void sgxemu_raise(struct sgxemu *e, unsigned int core, uint32_t status_reg, uint32_t bits);
void sgxemu_update_irq(struct sgxemu *e);
struct sgxemu_bank *sgxemu_bank0(struct sgxemu *e);

/* mmu.c: a device-virtual access through the requestor's directory list */
enum sgxemu_req {
	SGXEMU_REQ_EDM,
	SGXEMU_REQ_TA,
	SGXEMU_REQ_3D,
	SGXEMU_REQ_HOST,
	SGXEMU_REQ_2D,
};
int sgxemu_mmu_read(struct sgxemu *e, unsigned int core, enum sgxemu_req req, unsigned int reqbit,
		    uint32_t va, void *buf, size_t len);
int sgxemu_mmu_write(struct sgxemu *e, unsigned int core, enum sgxemu_req req, unsigned int reqbit,
		     uint32_t va, const void *buf, size_t len);
int sgxemu_mmu_translate(struct sgxemu *e, unsigned int core, enum sgxemu_req req, uint32_t va,
			 bool write, uint64_t *pa);
/* the same walk; @tables (if not NULL) gets the directory's and the page table's addresses */
#define SGXEMU_MMU_LEVELS		2
int sgxemu_mmu_walk(struct sgxemu *e, unsigned int core, enum sgxemu_req req, uint32_t va,
		    uint64_t *pa, uint64_t tables[SGXEMU_MMU_LEVELS]);

/* pds.c: run the PDS program at @addr; launches what its DOUTU asks for */
/* @data_words: an emit's program's data (its control word's rows), or -1 for the event's;
 * @in: an event program's inputs (rows 0x20 up), or NULL for zeros */
#define SGXEMU_PDS_EVENT_INPUTS		12
/*
 * in0, the event program's cause (hardware, sgx544-a31.md "Event programs with several data
 * rows" and "Round 5")
 */
#define SGXEMU_PDS_IN_CAUSE		0	/* in0 */
#define SGXEMU_PDS_IN0_RAW_KICK2	0x00010000u
#define SGXEMU_PDS_IN0_RAW_TIMER	0x00000002u
/*
 * in0 for an event the master's enable (0x4a58) started, one flag per event (round 5,
 * C 2026-12-26 on the S4 and the A31, b2 on the S4 only): EVENT_STATUS b0 (the DPM's commit
 * or page return) gives b2, b18 (the render's end) b3, b13 (the TA finished) b4. An event
 * core 0's own enable started gives in0 0.
 */
#define SGXEMU_PDS_IN0_DPM_COMMIT_SHIFT	2
#define SGXEMU_PDS_IN0_DPM_COMMIT_FLAG	BIT(SGXEMU_PDS_IN0_DPM_COMMIT_SHIFT)
#define SGXEMU_PDS_IN0_END_RENDER_SHIFT	3
#define SGXEMU_PDS_IN0_END_RENDER_FLAG	BIT(SGXEMU_PDS_IN0_END_RENDER_SHIFT)
#define SGXEMU_PDS_IN0_TA_FINISHED_SHIFT	4
#define SGXEMU_PDS_IN0_TA_FINISHED_FLAG	BIT(SGXEMU_PDS_IN0_TA_FINISHED_SHIFT)
/* EVENT_TIMER (its run flag and count) in in4: the timer's start (round 3) and every other
 * start the S4 logged (round 5, C 2026-12-26) */
#define SGXEMU_PDS_IN_TIMER		4
/* in2: b6 on a doorbell's start, b16 up the doorbells before it since the reset (round 3) */
#define SGXEMU_PDS_IN_DOORBELL		2
#define SGXEMU_PDS_IN2_DOORBELL_SHIFT	6
#define SGXEMU_PDS_IN2_DOORBELL_FLAG	BIT(SGXEMU_PDS_IN2_DOORBELL_SHIFT)
#define SGXEMU_PDS_IN2_DOORBELLS_MASK	GENMASK(31, 16)
/* the memory operations all limited tasks share between resets (hardware, round 4) */
#define SGXEMU_LIMITED_MEM_OPS		10
/* an emitted program's own inputs from its emit's third operand (hardware, round 3) */
#define SGXEMU_PDS_EMIT_IN0_MASK	GENMASK(23, 0)
#define SGXEMU_PDS_EMIT_IN2_MASK	GENMASK(31, 24)
#define SGXEMU_PDS_IN_EMIT_HIGH		2
/* @flags: SGXEMU_PDS_RUN_SA_FLAG, the emit's h7: its DOUTD loads the core's secondaries */
#define SGXEMU_PDS_RUN_SA_SHIFT		0
#define SGXEMU_PDS_RUN_SA_FLAG		BIT(SGXEMU_PDS_RUN_SA_SHIFT)
int sgxemu_pds_run(struct sgxemu *e, unsigned int core, uint32_t addr, bool event, int data_words,
		   const uint32_t in[SGXEMU_PDS_EVENT_INPUTS], unsigned int flags);
/* where a program's code starts when nothing says (pds.c's heuristic), or -1 */
int sgxemu_pds_code_start(const uint32_t *w, unsigned int n);
/* a DOUTU word 0's code offset from its base, in bytes */
uint32_t sgxemu_pds_doutu_offset(const struct sgxemu *e, uint32_t w0);
/* false, with the error set, for an offset past the core's reach (the SGX535's 32 KiB) */
bool sgxemu_pds_doutu_reaches(struct sgxemu *e, uint32_t w0);
/* data segment word @i: its data store (*@bank, 0 or 1) and its word in that store (*@k) */
void sgxemu_pds_ds_place(const struct sgxemu *e, unsigned int i, unsigned int *bank,
			 unsigned int *k);

/* usse2.c */
void sgxemu_usse_start(struct sgxemu *e, unsigned int core, uint32_t pc, bool event, bool limited,
		       const uint32_t *pa, unsigned int npa);
/* run the live task; returns false when it ended or stalled */
bool sgxemu_usse_step(struct sgxemu *e, uint64_t *budget);
/* run a 3D task to its end; false if it stopped on an error (t->failed, sgxemu_last_error) */
bool sgxemu_usse_run(struct sgxemu *e, struct sgxemu_task *t, uint64_t budget);
/* one instruction of a 3D task: SGXEMU_TASK_STEP_* */
#define SGXEMU_TASK_STEP_RUNNING	1
#define SGXEMU_TASK_STEP_ENDED		0
#define SGXEMU_TASK_STEP_FAILED		(-1)
int sgxemu_usse_task_step(struct sgxemu *e, struct sgxemu_task *t);
/*
 * usse2_float.c: the float, vector, pack and sample classes (sgx2.xml's fma,
 * falu, f16, fdp, fscalar, sel, the moves, pck, vmov, movi, smp). _exec runs  if it
 * is one of theirs: SGXEMU_FLOAT_NOT_MINE, _RAN (go on at the next instruction),
 * _ENDED (it ended the task) or _FAILED (the error is set). _format prints it in
 * sgx2-disasm's words and returns the length, or -1 if it is not theirs.
 */
enum { SGXEMU_FLOAT_FAILED = -1, SGXEMU_FLOAT_NOT_MINE = 0, SGXEMU_FLOAT_RAN = 1,
       SGXEMU_FLOAT_ENDED = 2 };
int sgxemu_usse2_float_exec(struct sgxemu *e, struct sgxemu_task *t, uint64_t w);
/*
 * _exec in two steps: _decode reads a word's fields once into @f (false: not a float-
 * class word), and _run runs it from them, as often as the code cache likes. The form is
 * usse2_float.c's own; this is only its storage.
 */
#define SGXEMU_FLOAT_FORM_WORDS		24
struct sgxemu_float_form {
	uint64_t opaque[SGXEMU_FLOAT_FORM_WORDS];
};
bool sgxemu_usse2_float_decode(uint64_t w, struct sgxemu_float_form *f);
int sgxemu_usse2_float_run(struct sgxemu *e, struct sgxemu_task *t,
			   const struct sgxemu_float_form *f);
int sgxemu_usse2_float_format(uint32_t lo, uint32_t hi, char *buf, size_t len);
/* what the time estimate counts word @w as beside a word: SGXEMU_TIME_WORD_* (0 for a word
 * of no float class) */
uint32_t sgxemu_usse2_time_flags(uint64_t w);
/*
 * usse2_lowp.c: the lowp classes (sgx2.xml's sop2, the sop3 family, sopwm,
 * the dot products and fpma). _exec and _format work as the float ones do.
 */
enum { SGXEMU_LOWP_FAILED = -1, SGXEMU_LOWP_NOT_MINE = 0, SGXEMU_LOWP_RAN = 1,
       SGXEMU_LOWP_ENDED = 2 };
int sgxemu_usse2_lowp_exec(struct sgxemu *e, struct sgxemu_task *t, uint64_t w);
int sgxemu_usse2_lowp_format(uint32_t lo, uint32_t hi, char *buf, size_t len);
/* the registers an emit.t0 hands its unit (the end-of-tile store's r0-r5, sgx544_words.h) */
#define SGXEMU_EMIT_REGS		6
/* 3d.c: an emit.t0 of a 3D task; false if the model doesn't run its form */
bool sgxemu_3d_emit(struct sgxemu *e, struct sgxemu_task *t, unsigned int l, const uint32_t s[SGXEMU_EMIT_REGS]);
void sgxemu_3d_kick(struct sgxemu *e, unsigned int core);
/* sgx544_ta.c: a TA task's emit.t1, the state block or a vertex's outputs in o0 up */
bool sgxemu_ta_emit(struct sgxemu *e, struct sgxemu_task *t);
bool sgxemu_3d_pending(const struct sgxemu *e);
/* run the 3D kicks that wait, each to its end */
void sgxemu_3d_run(struct sgxemu *e);
/* the data words of the program an emit with control word @ctrl starts */
unsigned int sgxemu_usse_emit_data_words(uint32_t ctrl);
/* the text of one instruction, as sgx2-disasm prints the forms the model runs */
int sgxemu_usse2_format(uint32_t lo, uint32_t hi, char *buf, size_t len);

/*
 * usse2.c, for the JIT (usse2_jit.c): _exec runs one fetched word as the interpreter does
 * (false: the task ended or stopped). _fetch_exec fetches and runs one (@budget, if not
 * NULL, is taken one when the fetch worked): SGXEMU_USSE_FETCH_*. _stall stops the task.
 */
#define SGXEMU_USSE_FETCH_FAULT		(-1)	/* the fetch faulted: the task has stalled */
#define SGXEMU_USSE_FETCH_STOPPED	0	/* it ran, and the task ended or stopped */
#define SGXEMU_USSE_FETCH_RAN		1
bool sgxemu_usse_exec(struct sgxemu *e, struct sgxemu_task *t, uint64_t w);
/* the same, decoded once: _predecode fills @dec (_insn_bytes() long) and returns true if the
 * word is one of usse2.c's own classes; _exec_predecoded runs it */
size_t sgxemu_usse_insn_bytes(void);
bool sgxemu_usse_predecode(uint64_t w, void *dec);
bool sgxemu_usse_exec_predecoded(struct sgxemu *e, struct sgxemu_task *t, uint64_t w, const void *dec);
int sgxemu_usse_fetch_exec(struct sgxemu *e, struct sgxemu_task *t, uint64_t *budget);
bool sgxemu_usse_stall(struct sgxemu *e, struct sgxemu_task *t, const char *why);
/*
 * usse2.c, for the JIT's own handlers of the SGX545's instructions: lock #@n or release #@n
 * (false: the task stopped at a lock it can't take); a byte or halfword ld/st's memory
 * operation counted (false: the task stopped), then its access from the address on (false: a
 * fault stopped the task)
 */
bool sgxemu_usse_lock_op(struct sgxemu *e, struct sgxemu_task *t, unsigned int n, bool release);
bool sgxemu_usse_mem_op(struct sgxemu *e, struct sgxemu_task *t);
bool sgxemu_usse_sub_access(struct sgxemu *e, struct sgxemu_task *t, bool ld, uint32_t base,
			    uint32_t off, bool moe, unsigned int size, uint32_t *v);
/*
 * usse2.c, for the JIT's own handlers: what its decode reads in a word of the forms below
 * (false for any other). A change to how usse2.c runs one of them must be made in
 * usse2_jit.c's handler too; SGXEMU_JIT_CHECK and usse2-jit-test compare the two.
 */
enum sgxemu_usse_form_kind {
	SGXEMU_USSE_FORM_OTHER, SGXEMU_USSE_FORM_LIMM, SGXEMU_USSE_FORM_BITWISE, SGXEMU_USSE_FORM_NOP,
	SGXEMU_USSE_FORM_WDF, SGXEMU_USSE_FORM_IDF, SGXEMU_USSE_FORM_FA44, SGXEMU_USSE_FORM_PHAS,
	SGXEMU_USSE_FORM_BR, SGXEMU_USSE_FORM_BA, SGXEMU_USSE_FORM_LAPC,
	/* the SGX545's (usse2.c K_LOCK, K_SMOA ... K_RLP, K_DEPTHF) */
	SGXEMU_USSE_FORM_LOCK, SGXEMU_USSE_FORM_MOE_SET, SGXEMU_USSE_FORM_MOE_ADD,
	SGXEMU_USSE_FORM_SMR, SGXEMU_USSE_FORM_VIS_NOP, SGXEMU_USSE_FORM_DEPTHF,
	SGXEMU_USSE_FORM_LD, SGXEMU_USSE_FORM_ST, SGXEMU_USSE_FORM_IMA8, SGXEMU_USSE_FORM_ADIF,
	SGXEMU_USSE_FORM_ADIFSUM, SGXEMU_USSE_FORM_RLP,
};
enum sgxemu_usse_form_bank {
	SGXEMU_USSE_BANK_R, SGXEMU_USSE_BANK_O, SGXEMU_USSE_BANK_PA, SGXEMU_USSE_BANK_SA,
	SGXEMU_USSE_BANK_IMM, SGXEMU_USSE_BANK_OTHER,
};
enum sgxemu_usse_form_op {
	SGXEMU_USSE_BW_AND, SGXEMU_USSE_BW_OR, SGXEMU_USSE_BW_XOR, SGXEMU_USSE_BW_SHL,
	SGXEMU_USSE_BW_ROL, SGXEMU_USSE_BW_SHR, SGXEMU_USSE_BW_ASR, SGXEMU_USSE_BW_NONE,
};
struct sgxemu_usse_opnd {
	uint8_t bank;			/* SGXEMU_USSE_BANK_* */
	uint32_t num;			/* the register, or the immediate */
};
struct sgxemu_usse_form {
	uint8_t kind, pred, op;		/* SGXEMU_USSE_FORM_*, pred3's numbering, SGXEMU_USSE_BW_* */
	struct sgxemu_usse_opnd d, s1, s2;
	uint32_t imm;			/* limm's value, phas's next phase, lock's number */
	int32_t target;			/* br's and ba's */
	uint8_t rpt, rot;
	bool inv, link, end;
	/* the SGX545's forms: */
	struct sgxemu_usse_opnd s0;	/* ld/st's base, the byte ops' src0, depthf's depth */
	bool release;			/* lock: release #imm */
	uint8_t pdst;			/* rlp: its predicate */
	uint8_t size;			/* ld/st: the bytes it moves */
	bool moe, preinc, postinc;	/* ld/st */
	bool skipinv;			/* st: nothing in an uncovered pixel (usse2.c) */
	bool moe_bad;			/* smoa, smbo, imo: a value the model doesn't run */
	int16_t moe_val[SGXEMU_MOE_OPERANDS];	/* smoa, smbo (_MOE_SET), imo (_MOE_ADD) */
	/* the word runs while the MOE's operand offsets are set (usse2.c moe_offsets_run()) */
	bool moe_runs;
};
bool sgxemu_usse_describe(uint64_t w, struct sgxemu_usse_form *f);
/*
 * usse2_lowp.c, for the JIT's own handlers likewise: the fields of a sop2 or sopwm word
 * (false for any other word), with its operands, selects and ops resolved; anything its
 * exec() would refuse is _BANK_OTHER, _SEL_BAD, _OP_BAD or unmodeled.
 */
enum sgxemu_lowp_form_kind { SGXEMU_LOWP_FORM_SOP2, SGXEMU_LOWP_FORM_SOPWM };
enum sgxemu_lowp_sel {
	SGXEMU_LOWP_SEL_ZERO, SGXEMU_LOWP_SEL_ONE, SGXEMU_LOWP_SEL_S1, SGXEMU_LOWP_SEL_S2,
	SGXEMU_LOWP_SEL_S1A, SGXEMU_LOWP_SEL_S2A, SGXEMU_LOWP_SEL_ASAT, SGXEMU_LOWP_SEL_BAD,
};
enum sgxemu_lowp_op {
	SGXEMU_LOWP_OP_ADD, SGXEMU_LOWP_OP_SUB, SGXEMU_LOWP_OP_MIN, SGXEMU_LOWP_OP_MAX,
	SGXEMU_LOWP_OP_BAD,
};
struct sgxemu_lowp_sel_form {
	uint8_t sel;			/* SGXEMU_LOWP_SEL_* */
	bool comp;			/* then 1 - it */
};
struct sgxemu_lowp_form {
	uint8_t kind, pred;		/* SGXEMU_LOWP_FORM_*, pred3's numbering */
	struct sgxemu_usse_opnd d, s1, s2;
	struct sgxemu_lowp_sel_form c1, c2, a1, a2;	/* sopwm: c1 and c2 for every lane */
	uint8_t cop, aop;		/* SGXEMU_LOWP_OP_* */
	uint8_t mask;			/* sopwm: the lanes written */
	bool cs1c, as1c;		/* sop2: s1's color, its alpha, complemented first */
	bool unmodeled;		/* sop2's repeat or aneg */
	bool end;
};
bool sgxemu_usse2_lowp_describe(uint64_t w, struct sgxemu_lowp_form *f);
/* mmu.c: the reset's bypass bits are left in BIF_CTRL (nothing reaches memory) */
bool sgxemu_mmu_bypassed(struct sgxemu *e, unsigned int core);

/* edm.c */
/* @in0: the cause, SGXEMU_PDS_IN0_RAW_* (0 for an event the model knows no input of) */
void sgxemu_edm_kick(struct sgxemu *e, unsigned int core, uint32_t in0);
/* EVENT_KICK written on @core (the doorbell); the event timer's period on @core */
void sgxemu_edm_doorbell(struct sgxemu *e, unsigned int core);
void sgxemu_edm_timer(struct sgxemu *e, unsigned int core);
void sgxemu_edm_event(struct sgxemu *e, unsigned int core, uint32_t bits, uint32_t master_bits);
/* @in: the emit's third operand; @flags: SGXEMU_PDS_RUN_* for its program */
void sgxemu_edm_emit(struct sgxemu *e, uint32_t pds_addr, uint32_t ctrl, uint32_t in,
		     unsigned int flags);
void sgxemu_edm_task_end(struct sgxemu *e);
/* start the next waiting task, if any; false if none */
bool sgxemu_edm_next(struct sgxemu *e);
uint32_t sgxemu_code_base(struct sgxemu *e, unsigned int core, unsigned int idx);

#endif /* SGXEMU_INT_H */
