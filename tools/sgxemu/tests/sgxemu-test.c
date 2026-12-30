// SPDX-License-Identifier: MIT
/* Copyright © 2026 Andrew Haines */

/*
 * libsgxemu's unit tests. Each EDM test repeats a result the hardware gave
 * (docs/porting/cores/usse2-isa.md "Settled on the hardware", sgx544-a31.md);
 * the programs' words come from sgx2-asm, their text beside them.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/pixel.h"
#include "../src/usse2_jit.h"
#include "testmem.h"

static int failures, checks;

#define CHECK(cond, ...) do {						\
	checks++;							\
	if (!(cond)) {							\
		failures++;						\
		printf("FAIL %s:%d: ", __func__, __LINE__);		\
		printf(__VA_ARGS__);					\
		printf("\n");						\
	}								\
} while (0)

#define CHECK_EQ(got, want, what) CHECK((got) == (want), "%s: 0x%08x, want 0x%08x", what, \
					(unsigned int)(got), (unsigned int)(want))

/* the layout of the EDM tests, all inside the identity map */
#define T_CODE_VA		0x00010000u	/* USE_CODE_BASE 15's window */
#define T_EVENT_PDS_VA		0x00020000u
#define T_EMIT_PDS_VA		0x00020100u	/* p4's r2 << 4 */
#define T_WORKER_OFF_BYTES	0x200u
#define T_PROBE_VA		0x00030000u	/* r1 in every program */
#define T_USE_CODE_BASE_DM3	(3u << 26)
#define T_CODE_BASE_KERNEL	15u
#define T_INSN_BYTES		8u
#define T_DOUTU1_RAW		0x04000000u	/* the kernel's event program's word 1 */
/* an emitted program's DOUTU word 1 with b0 set: its task is not limited (the microkernel's) */
#define T_DOUTU1_UNLIMITED_RAW	0x00000001u
#define T_PDS_MOVS_DOUTU_RAW	0x07000185u	/* MOVS DS0[0] → DOUTU */
#define T_PDS_HALT_RAW		0xaf000000u
#define T_RUN_INSNS		100000u
#define T_ST_MOE_LO(i)		(0x80004002u | (uint32_t)(i) << 7)	/* st.a.d r1, #i, r2 [moe] */
#define T_ST_MOE_HI		0xf0220000u
#define T_CLOCK_WRITE_4020	0x2aau
#define T_CLOCK_WRITE_4004	0xau
#define T_RESET_PULSE_RAW	0x57fu
#define T_A31_CORES		2
#define T_CORE0_BANK		0x8000u	/* core 0's own bank */
#define T_EVENT_DATA0_KERNEL	1u	/* the kernel's EVENT_PDS_DATA0 */
/* a virtual part's ID: the A31's with its count in b8-11, 0 for sixteen (profile.c) */
#define VIRTUAL_T_ID(n)		((0x01191201u & ~SGX544_CR_MASTER_CORE_ID_CORES_MASK) | \
				 FIELD_PREP(SGX544_CR_MASTER_CORE_ID_CORES_MASK, (n) % SGX_MAX_CORES))

struct rig {
	struct testmem *mem;
	struct sgxemu *e;
	int irq;
	int verbose;
};

static void rig_irq(void *opaque, int level)
{
	((struct rig *)opaque)->irq = level;
}

static void rig_log(void *opaque, const char *line)
{
	if (((struct rig *)opaque)->verbose)
		printf("  | %s\n", line);
}

static int rig_dma_read(void *opaque, uint64_t pa, void *buf, size_t len)
{
	return testmem_read(((struct rig *)opaque)->mem, pa, buf, len);
}

static int rig_dma_write(void *opaque, uint64_t pa, const void *buf, size_t len)
{
	return testmem_write(((struct rig *)opaque)->mem, pa, buf, len);
}

static void rig_open(struct rig *r, const char *profile)
{
	const struct sgxemu_profile *p = sgxemu_profile_find(profile);
	const struct sgxemu_host h = {
		.opaque = r, .dma_read = rig_dma_read, .dma_write = rig_dma_write,
		.irq = rig_irq, .log = rig_log,
	};

	if (!p) {
		printf("no profile %s\n", profile);
		exit(1);
	}
	r->mem = calloc(1, sizeof(*r->mem));
	r->irq = 0;
	r->verbose = getenv("SGXEMU_TEST_VERBOSE") != NULL;
	r->e = sgxemu_create(p, &h);
	if (r->verbose)
		sgxemu_set_trace(r->e, SGXEMU_TRACE_TASKS_FLAG | SGXEMU_TRACE_INSNS_FLAG);
}

static void rig_close(struct rig *r)
{
	sgxemu_destroy(r->e);
	free(r->mem);
}

/* The host's three master writes that start the cores' clocks (sgx544-a31.md). */
static void clocks_on(struct sgxemu *e)
{
	sgxemu_write(e, SGX544_CR_MASTER_CORE, SGX544_CR_MASTER_CORE_CLOCKS_ON_RAW);
	sgxemu_write(e, SGX544_CR_MASTER_CLKGATECTL_4020, T_CLOCK_WRITE_4020);
	sgxemu_write(e, SGX544_CR_MASTER_CLKGATECTL_4004, T_CLOCK_WRITE_4004);
}

/* ---- the register window ----------------------------------------------- */

/* the profiles built in: a31-mp2, omap4470, ce5300, cedarview, omap3630 and ce4100 */
#define T_PROFILES_MIN		6u

static void test_profiles(void)
{
	unsigned int n = 0;

	for (; sgxemu_profile_get(n); n++)
		;
	CHECK(n >= T_PROFILES_MIN, "only %u profiles", n);
	CHECK(sgxemu_profile_find("a31-mp2") != NULL, "a31-mp2");
	CHECK(sgxemu_profile_find("omap4470") != NULL, "omap4470");
	CHECK(sgxemu_profile_find("nope") == NULL, "unknown name");
	CHECK_EQ(sgxemu_profile_window_bytes(sgxemu_profile_find("a31-mp2")), SGX_WINDOW_MP_BYTES,
		 "A31 window");
	CHECK_EQ(sgxemu_profile_soc_base(sgxemu_profile_find("a31-mp2")), 0x01c40000u, "A31 base");
}

/* the SGX535: the SGX530's identity offsets and BIF_INT_STAT, the SGX545's directory lists */
static void test_sgx535(void)
{
	struct rig r;

	rig_open(&r, "ce4100");
	CHECK_EQ(sgxemu_read(r.e, SGX530_CR_CORE_ID), 0x01130000u, "SGX535 CORE_ID");
	CHECK_EQ(sgxemu_read(r.e, SGX530_CR_CORE_REVISION), 0x00010201u, "SGX535 revision");
	CHECK_EQ(sgxemu_read(r.e, SGX_CR_BIF_INT_STAT), SGX530_CR_BIF_INT_STAT_FLUSH_COMPLETE_FLAG,
		 "SGX535 flush complete b15");
	sgxemu_write(r.e, SGX_CR_BIF_DIR_LIST_BASE1 + 4 * 14, 0x00123000);
	CHECK_EQ(sgxemu_read(r.e, SGX_CR_BIF_DIR_LIST_BASE1 + 4 * 14), 0x00123000u, "list 15");
	rig_close(&r);
}

static void test_identity_and_hang(void)
{
	struct rig r;
	struct sgxemu_stats s;

	rig_open(&r, "a31-mp2");
	/* hardware: the master answers at power-up, the cores hang the bus */
	CHECK_EQ(sgxemu_read(r.e, SGX544_CR_MASTER_CORE), SGX544_CR_MASTER_CORE_RESET_RAW, "0x4000");
	CHECK_EQ(sgxemu_read(r.e, SGX544_CR_MASTER_CORE_ID), 0x01191201u, "MASTER_CORE_ID");
	CHECK_EQ(sgxemu_read(r.e, SGX544_CR_MASTER_CORE_REVISION), 0x00010105u, "master rev");
	sgxemu_read(r.e, SGX544_CR_CORE_ID);
	sgxemu_get_stats(r.e, &s);
	CHECK_EQ(s.bus_hangs, 1, "a bank-0 read before the clocks hangs");
	clocks_on(r.e);
	CHECK_EQ(sgxemu_read(r.e, SGX544_CR_CORE_ID), 0x01191201u, "bank 0 CORE_ID");
	CHECK_EQ(sgxemu_read(r.e, 0x8000 + SGX544_CR_CORE_ID), 0x01191201u, "core 0 CORE_ID");
	CHECK_EQ(sgxemu_read(r.e, 0xc000 + SGX544_CR_CORE_REVISION), 0x00010105u, "core 1 rev");
	CHECK_EQ(FIELD_GET(SGX544_CR_MASTER_CORE_ID_CORES_MASK, sgxemu_read(r.e, SGX544_CR_MASTER_CORE_ID)),
		 T_A31_CORES, "cores field");
	CHECK_EQ(sgxemu_read(r.e, SGX_CR_BIF_CTRL), SGX544_CR_BIF_CTRL_RESET_RAW, "BIF_CTRL reset");
	rig_close(&r);
}

static void test_banks(void)
{
	struct rig r;

	rig_open(&r, "a31-mp2");
	clocks_on(r.e);
	/* a bank-0 write reaches both cores; a core write only its own */
	sgxemu_write(r.e, SGX_CR_USE_CODE_BASE_0 + 4 * 14, 0x0cc12340);
	CHECK_EQ(sgxemu_read(r.e, 0x8000 + SGX_CR_USE_CODE_BASE_0 + 4 * 14), 0x0cc12340u, "core 0 copy");
	CHECK_EQ(sgxemu_read(r.e, 0xc000 + SGX_CR_USE_CODE_BASE_0 + 4 * 14), 0x0cc12340u, "core 1 copy");
	sgxemu_write(r.e, 0xc000 + SGX_CR_USE_CODE_BASE_0, 0x123);
	CHECK_EQ(sgxemu_read(r.e, SGX_CR_USE_CODE_BASE_0), 0u, "bank 0 reads core 0");
	/* dir lists: bank 0 reads the master's copy */
	sgxemu_write(r.e, SGX_CR_BIF_DIR_LIST_BASE0, 0x00abc000);
	CHECK_EQ(sgxemu_read(r.e, 0x4000 + SGX_CR_BIF_DIR_LIST_BASE0), 0x00abc000u, "master dir list");
	CHECK_EQ(sgxemu_read(r.e, 0xc000 + SGX_CR_BIF_DIR_LIST_BASE0), 0x00abc000u, "core 1 dir list");
	/* EVENT_PDS_ENABLE: bank 0 is the master's (0x0804300f), core 0 drops b14 */
	sgxemu_write(r.e, 0x8000 + SGX_CR_EVENT_PDS_ENABLE, 0x2200c000);
	CHECK_EQ(sgxemu_read(r.e, 0x8000 + SGX_CR_EVENT_PDS_ENABLE), 0x22008000u, "core 0 PDS enable");
	sgxemu_write(r.e, SGX_CR_EVENT_PDS_ENABLE, 0xffffffff);
	CHECK_EQ(sgxemu_read(r.e, SGX_CR_EVENT_PDS_ENABLE), 0x0804300fu, "master PDS enable");
	/* the master reset puts the cores' banks back */
	sgxemu_write(r.e, SGX_CR_BIF_CTRL, 0);
	sgxemu_write(r.e, SGX544_CR_MASTER_SOFT_RESET, T_RESET_PULSE_RAW);
	sgxemu_write(r.e, SGX544_CR_MASTER_BIF_CTRL, 0);
	sgxemu_write(r.e, SGX544_CR_MASTER_SOFT_RESET, 0);
	CHECK_EQ(sgxemu_read(r.e, SGX_CR_BIF_CTRL), SGX544_CR_BIF_CTRL_RESET_RAW, "BIF_CTRL after reset");
	CHECK_EQ(sgxemu_read(r.e, 0xc000 + SGX_CR_USE_CODE_BASE_0 + 4 * 14), 0u, "code base after reset");
	rig_close(&r);
}

static void test_irq(void)
{
	struct rig r;
	uint32_t st;

	rig_open(&r, "a31-mp2");
	clocks_on(r.e);
	/* a DCU invalidate's done bit: STATUS2 b7 in the master and the cores */
	sgxemu_write(r.e, SGX544_CR_DCU_INVAL, SGX544_CR_DCU_INVAL_START_FLAG);
	CHECK(sgxemu_read(r.e, SGX_CR_EVENT_STATUS2) & SGX544_CR_EVENT_STATUS2_DCU_INVAL_FLAG, "DCU done");
	/* a core-only enable sets that core's b31, not the line */
	sgxemu_write(r.e, 0x8000 + SGX_CR_EVENT_HOST_ENABLE2, SGX544_CR_EVENT_STATUS2_DCU_INVAL_FLAG);
	CHECK(sgxemu_read(r.e, 0x8000 + SGX_CR_EVENT_STATUS) & SGX_CR_EVENT_STATUS_MASTER_INTERRUPT_FLAG,
	      "core 0 b31");
	CHECK_EQ(r.irq, 0, "the line with a core-only enable");
	sgxemu_write(r.e, SGX_CR_EVENT_HOST_ENABLE2, SGX544_CR_EVENT_STATUS2_DCU_INVAL_FLAG);
	CHECK_EQ(r.irq, 1, "the line with the master's enable");
	sgxemu_write(r.e, SGX_CR_EVENT_HOST_CLEAR2, SGX544_CR_EVENT_STATUS2_DCU_INVAL_FLAG);
	CHECK_EQ(r.irq, 0, "the line after the clear");
	/* the clear in bank 0 leaves the cores' copies (sgxsim DcuInvalModel) */
	CHECK(sgxemu_read(r.e, 0xc000 + SGX_CR_EVENT_STATUS2) & SGX544_CR_EVENT_STATUS2_DCU_INVAL_FLAG,
	      "core 1 keeps its copy");
	/* the timer event: core 0's EVENT_TIMER at 300 MHz, period 300000 clocks = 1 ms */
	sgxemu_write(r.e, SGX_CR_EVENT_HOST_ENABLE, SGX_CR_EVENT_STATUS_TIMER_FLAG);
	sgxemu_write(r.e, SGX_CR_EVENT_TIMER, SGX_CR_EVENT_TIMER_RUN_FLAG | 300000);
	CHECK_EQ(sgxemu_next_event_ns(r.e), 1000000u, "next timer event");
	sgxemu_set_time(r.e, 999999);
	CHECK_EQ(r.irq, 0, "before the period");
	sgxemu_set_time(r.e, 1000000);
	st = sgxemu_read(r.e, SGX_CR_EVENT_STATUS);
	CHECK(st & SGX_CR_EVENT_STATUS_TIMER_FLAG, "timer bit");
	CHECK_EQ(r.irq, 1, "timer interrupt");
	/* TIMER counts the clock / 16 */
	CHECK_EQ(sgxemu_read(r.e, SGX_CR_TIMER), 300000u / 16, "TIMER after 1 ms");
	rig_close(&r);
}

static void test_omap_gate(void)
{
	struct rig r;

	rig_open(&r, "omap4470");
	/* one core: no clock gate on bank 0, no master */
	CHECK_EQ(sgxemu_read(r.e, SGX544_CR_CORE_ID), 0x01190000u, "OMAP4470 CORE_ID");
	CHECK_EQ(sgxemu_read(r.e, SGX544_CR_CORE_REVISION), 0x00010102u, "OMAP4470 rev");
	CHECK_EQ(sgxemu_read(r.e, SGX544_CR_MASTER_CORE_ID), 0u, "no master");
	sgxemu_write(r.e, SGX_CR_EVENT_HOST_ENABLE2, SGX544_CR_EVENT_STATUS2_DCU_INVAL_FLAG);
	sgxemu_write(r.e, SGX544_CR_DCU_INVAL, SGX544_CR_DCU_INVAL_START_FLAG);
	CHECK_EQ(r.irq, 0, "OCP wrapper holds the line");
	sgxemu_write(r.e, SGX_OCP_DEBUG_CONFIG, SGX_OCP_DEBUG_CONFIG_INT_BYPASS_FLAG);
	CHECK_EQ(r.irq, 1, "INT_BYPASS lets it through");
	rig_close(&r);
}

/* ---- the virtual parts: every per-core register by the core count ------------------------ */

#define T_VIRTUAL_NAME_BYTES	16
#define T_GATE_AUTO		2u	/* a 0x4004 field's automatic setting */
#define T_CODE_BASE_SPARE_WORD	14u	/* USE_CODE_BASE 14: a register no test runs code from */
#define T_CORE_MARK(c)		(0x0cc12340u + (uint32_t)(c))
#define T_LDR_R7_R5_LO		0x00e00005u	/* ldr r7, r5 */
#define T_LDR_REG_HI		0xfe200000u
#define T_WDF_HI		0xf9200000u
#define T_FA44_HI		0xfa440700u

static const struct sgxemu_profile *t_virtual(unsigned int n)
{
	char name[T_VIRTUAL_NAME_BYTES];

	snprintf(name, sizeof(name), "virtual-mp%u", n);
	return sgxemu_profile_find(name);
}

/* The clock writes a kernel running @run of the part's @cores makes (pvrsgx_device.c, mp_clocks_on). */
static void t_clocks_on_n(struct sgxemu *e, unsigned int cores, unsigned int run)
{
	uint32_t gate = 0;

	for (unsigned int c = 0; c < cores; c++)
		gate |= FIELD_PREP(SGX544_CR_MASTER_CLKGATECTL_4004_CORE_MASK(c), T_GATE_AUTO);
	sgxemu_write(e, SGX544_CR_MASTER_CORE, FIELD_PREP(SGX544_CR_MASTER_CORE_ENABLED_MASK, run - 1));
	sgxemu_write(e, SGX544_CR_MASTER_CLKGATECTL_4020, T_CLOCK_WRITE_4020);
	sgxemu_write(e, SGX544_CR_MASTER_CLKGATECTL_4004, gate);
}

/*
 * One to sixteen cores: the count in MASTER_CORE_ID (0 for sixteen), the window, 0x4008's
 * bits above the cores (the A31's 0xc at two, the MP3's 0x8 at three), every core's bank
 * answering once its 0x4004 field is on and hanging while it is 0, and MASTER_CORE's
 * enabled cores.
 */
static void test_virtual_parts(void)
{
	static const unsigned int counts[] = { 1, 2, 3, 4, 8, 16 };
	static const uint32_t want_4008[] = { 0xe, 0xc, 0x8, 0, 0, 0 };
	struct sgxemu_stats s;
	struct rig r;

	for (unsigned int i = 0; i < sizeof(counts) / sizeof(counts[0]); i++) {
		unsigned int n = counts[i];
		const struct sgxemu_profile *p = t_virtual(n);
		uint32_t last = SGX_WINDOW_BYTES(n - 1);	/* the last core's bank */

		CHECK(p != NULL, "virtual-mp%u", n);
		if (!p)
			continue;
		CHECK_EQ(sgxemu_profile_cores(p), n, "cores");
		CHECK_EQ(sgxemu_profile_window_bytes(p), (n + 2) * 0x4000u, "window");
		rig_open(&r, sgxemu_profile_name(p));
		CHECK_EQ(FIELD_GET(SGX544_CR_MASTER_CORE_ID_CORES_MASK, sgxemu_read(r.e, SGX544_CR_MASTER_CORE_ID)),
			 n % SGX_MAX_CORES, "the count field");
		CHECK_EQ(sgxemu_read(r.e, SGX544_CR_MASTER_CLKGATESTATUS_4008), want_4008[i], "0x4008");
		/* more cores than the part's enabled: not the clock write */
		if (n < SGX_MAX_CORES) {
			sgxemu_write(r.e, SGX544_CR_MASTER_CORE, n);
			sgxemu_read(r.e, SGX544_CR_CORE_ID);
			sgxemu_get_stats(r.e, &s);
			CHECK_EQ(s.bus_hangs, 1, "MASTER_CORE past the cores leaves them off");
		}
		t_clocks_on_n(r.e, n, n);
		CHECK_EQ(r.e->cores_on, n, "every core enabled");
		CHECK_EQ(sgxemu_read(r.e, last + SGX544_CR_CORE_ID), VIRTUAL_T_ID(n), "the last core's CORE_ID");
		sgxemu_write(r.e, last + SGX_CR_USE_CODE_BASE_0 + 4 * T_CODE_BASE_SPARE_WORD, T_CORE_MARK(n));
		CHECK_EQ(sgxemu_read(r.e, last + SGX_CR_USE_CODE_BASE_0 + 4 * T_CODE_BASE_SPARE_WORD),
			 T_CORE_MARK(n), "the last core's own bank");
		/* the last core's gate field off: its bank hangs the bus, core 0's still answers */
		sgxemu_write(r.e, SGX544_CR_MASTER_CLKGATECTL_4004,
			     sgxemu_read(r.e, SGX544_CR_MASTER_CLKGATECTL_4004) &
			     ~SGX544_CR_MASTER_CLKGATECTL_4004_CORE_MASK(n - 1));
		sgxemu_get_stats(r.e, &s);
		uint64_t hangs = s.bus_hangs;
		sgxemu_read(r.e, last + SGX544_CR_CORE_ID);
		sgxemu_get_stats(r.e, &s);
		CHECK_EQ(s.bus_hangs, hangs + 1, "a gated core's bank hangs");
		if (n > 1) {
			sgxemu_read(r.e, T_CORE0_BANK + SGX544_CR_CORE_ID);
			sgxemu_get_stats(r.e, &s);
			CHECK_EQ(s.bus_hangs, hangs + 1, "core 0's answers");
		}
		/* three of the part's enabled (the kernel's default past three) */
		if (n > 3) {
			t_clocks_on_n(r.e, n, 3);
			CHECK_EQ(r.e->cores_on, 3, "three enabled");
		}
		rig_close(&r);
	}
	/* the region-array words: cores 1-3 from 0x0510, then past the stride at 0x051c */
	CHECK_EQ(SGX544_CR_RGN_WALK_CORE(1), 0x0510u, "core 1's word");
	CHECK_EQ(SGX544_CR_RGN_WALK_CORE(2), 0x0514u, "core 2's word");
	CHECK_EQ(SGX544_CR_RGN_WALK_CORE(3), 0x0518u, "core 3's word");
	CHECK_EQ(SGX544_CR_RGN_WALK_CORE(4), 0x0520u, "core 4's word");
	CHECK_EQ(SGX544_CR_RGN_WALK_CORE(15), 0x054cu, "core 15's word");
	/* the A31's and the MP3's profiles keep their 0x4008 */
	rig_open(&r, "a31-mp2");
	CHECK_EQ(sgxemu_read(r.e, SGX544_CR_MASTER_CLKGATESTATUS_4008), 0xcu, "A31 0x4008");
	rig_close(&r);
	rig_open(&r, "exynos5410-mp3");
	CHECK_EQ(sgxemu_read(r.e, SGX544_CR_MASTER_CLKGATESTATUS_4008), 0x8u, "MP3 0x4008");
	rig_close(&r);
}

/* ---- the MMU ------------------------------------------------------------- */

static void test_mmu(void)
{
	struct rig r;
	struct sgxemu_stats s;

	rig_open(&r, "a31-mp2");
	clocks_on(r.e);
	/* nothing mapped and the MMU on: a fault latches in the core */
	sgxemu_write(r.e, SGX_CR_BIF_CTRL, 0);
	sgxemu_write(r.e, SGX_CR_EVENT_PDS_BASE, 0x00500000);
	sgxemu_write(r.e, 0x8000 + SGX544_CR_EVENT_KICK2, SGX_CR_EVENT_KICK2_NOW_FLAG);
	sgxemu_get_stats(r.e, &s);
	CHECK_EQ(s.mmu_faults, 1, "unmapped PDS fetch faults");
	CHECK_EQ(sgxemu_read(r.e, 0x8000 + SGX_CR_BIF_INT_STAT) & SGX_CR_BIF_INT_STAT_FAULT_REQ_MASK,
		 BIT(SGX544_BIF_REQ_PDS_SHIFT), "requestor PDS");
	CHECK_EQ(sgxemu_read(r.e, 0x8000 + SGX_CR_BIF_FAULT), 0x00500000u, "fault address");
	CHECK(sgxemu_read(r.e, 0x8000 + SGX_CR_BIF_INT_STAT) & SGX_CR_BIF_INT_STAT_FLUSH_COMPLETE_FLAG,
	      "flush complete at idle");
	rig_close(&r);
}

/* ---- the EDM ------------------------------------------------------------- */

static void put_prog(struct testmem *m, uint32_t va, const uint32_t *w, unsigned int n)
{
	for (unsigned int i = 0; i < n; i++)
		testmem_w32(m, va + 4 * i, w[i]);
}

/* An event PDS program: DS0[0] = DOUTU word 0 for @entry_bytes in base 15, then MOVS DOUTU, HALT. */
static void put_launch_pds_w1(struct testmem *m, uint32_t va, uint32_t entry_bytes, uint32_t w1)
{
	const uint32_t w[] = {
		T_CODE_BASE_KERNEL | (entry_bytes / T_INSN_BYTES) << 4, w1, 0, 0,
		T_PDS_MOVS_DOUTU_RAW, T_PDS_HALT_RAW,
	};
	put_prog(m, va, w, sizeof(w) / sizeof(w[0]));
}

static void put_launch_pds(struct testmem *m, uint32_t va, uint32_t entry_bytes)
{
	put_launch_pds_w1(m, va, entry_bytes, T_DOUTU1_RAW);
}

static void edm_setup(struct rig *r, const uint32_t *code, unsigned int nwords)
{
	clocks_on(r->e);
	testmem_map_identity(r->mem);
	sgxemu_write(r->e, SGX_CR_BIF_CTRL, 0);
	sgxemu_write(r->e, SGX_CR_BIF_DIR_LIST_BASE0, TESTMEM_PD_PA);
	sgxemu_write(r->e, SGX_CR_USE_CODE_BASE_0 + 4 * T_CODE_BASE_KERNEL,
		     T_CODE_VA / 64 | T_USE_CODE_BASE_DM3);
	sgxemu_write(r->e, SGX_CR_EVENT_PDS_BASE, T_EVENT_PDS_VA);
	/* the kernel's EVENT_PDS_DATA0: the code at word 4 */
	sgxemu_write(r->e, T_CORE0_BANK + SGX_CR_EVENT_PDS_DATA0, T_EVENT_DATA0_KERNEL);
	put_launch_pds(r->mem, T_EVENT_PDS_VA, 0);
	put_prog(r->mem, T_CODE_VA, code, nwords);
}

static void kick(struct rig *r)
{
	sgxemu_write(r->e, 0x8000 + SGX544_CR_EVENT_KICK2, SGX_CR_EVENT_KICK2_NOW_FLAG);
	sgxemu_run(r->e, T_RUN_INSNS);
}

static void test_edm_store_rules(void)
{
	/* p1: limm r1, #0x30000; limm r2, #17; st.a.d r1, #1, r2 [moe]; st.a.d r1, #1, r2;
	 *     ldr r14, #8; wdf; st.a.d r1, #3, r14 [moe]; fa440700; nop [end] */
	static const uint32_t p1[] = {
		0x00230000, 0xfc200000, 0x00400011, 0xfc200000, 0x80004082, 0xf0220000,
		0x80004082, 0xf0020000, 0x21c00008, 0xfe210000, 0x00000000, 0xf9200000,
		0x8000418e, 0xf0220000, 0x00000000, 0xfa440700, 0x00000000, 0xf8040140,
	};
	struct rig r;
	struct sgxemu_stats s;

	rig_open(&r, "a31-mp2");
	edm_setup(&r, p1, sizeof(p1) / 4);
	kick(&r);
	sgxemu_get_stats(r.e, &s);
	CHECK_EQ(s.event_tasks, 1, "one event task");
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA + 4), 17u, "moe: base + 4i");
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA + 8), 17u, "no moe: base + 4(i + 1)");
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA + 12), 0x01191201u, "ldr CORE_ID");
	CHECK(!sgxemu_busy(r.e), "idle after");
	/* fa440700 ran: the next kick runs the task again, and 0x0b10 counted it */
	testmem_w32(r.mem, T_PROBE_VA + 4, 0);
	kick(&r);
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA + 4), 17u, "second kick ran");
	CHECK_EQ(sgxemu_read(r.e, 0x8000 + SGX544_CR_EDM_BUSY_A) & SGX544_CR_EDM_BUSY_A_ENDS_MASK, 2u,
		 "0x0b10 counts the fa440700 ends");
	CHECK_EQ(sgxemu_last_error(r.e)[0], 0, "no error");
	rig_close(&r);
}

static void test_edm_local(void)
{
	/* p1: limm r1, #0x30000; limm r3, #(16 << 16 | 8); limm r2, #34; st.l.d r1, r3, r2 [moe];
	 *     ld.l.d r4, r1, r3 [moe]; wdf; st.a.d r1, #0, r4 [moe]; fa440700; nop [end] (our
	 *     assembler's words): an `l` access is base + slot x S + the byte offset, an event
	 *     task's slot 0 (usse2.c LD_AM_VAL_L) */
	static const uint32_t p1[] = {
		0x00230000, 0xfc200000, 0x00700008, 0xfc200000, 0x00400022, 0xfc200000,
		0x00004182, 0xf0200400, 0x20804180, 0xe8210400, 0x00000000, 0xf9200000,
		0x80004004, 0xf0220000, 0x00000000, 0xfa440700, 0x00000000, 0xf8040140,
	};
	struct rig r;

	rig_open(&r, "a31-mp2");
	edm_setup(&r, p1, sizeof(p1) / 4);
	kick(&r);
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA + 8), 34u, "st.l.d: base + the offset's low half in bytes");
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA), 34u, "ld.l.d reads it back");
	CHECK_EQ(sgxemu_last_error(r.e)[0], 0, "no error");
	rig_close(&r);
}

static void test_edm_ten_ops(void)
{
	uint32_t p2[2 * 15];
	unsigned int n = 0;
	struct rig r;
	struct sgxemu_stats s;
	int landed = 0;

	/* limm r1, #0x30000; limm r2, #51; st.a.d r1, #0..#10, r2 [moe]; fa440700; nop [end] */
	p2[n++] = 0x00230000; p2[n++] = 0xfc200000;
	p2[n++] = 0x00400033; p2[n++] = 0xfc200000;
	for (int i = 0; i <= 10; i++) {
		p2[n++] = T_ST_MOE_LO(i);
		p2[n++] = T_ST_MOE_HI;
	}
	p2[n++] = 0x00000000; p2[n++] = 0xfa440700;
	p2[n++] = 0x00000000; p2[n++] = 0xf8040140;
	rig_open(&r, "a31-mp2");
	edm_setup(&r, p2, n);
	kick(&r);
	for (int i = 0; i <= 10; i++)
		landed += testmem_r32(r.mem, T_PROBE_VA + 4 * i) == 51;
	CHECK_EQ(landed, 10, "ten of eleven stores land");
	sgxemu_get_stats(r.e, &s);
	CHECK_EQ(s.stalled_tasks, 1, "the task stalls");
	rig_close(&r);
}

static void test_edm_no_fa44(void)
{
	/* p3: limm r1, #0x30000; limm r2, #34; st.a.d r1, #0, r2 [moe]; nop [end] */
	static const uint32_t p3[] = {
		0x00230000, 0xfc200000, 0x00400022, 0xfc200000, 0x80004002, 0xf0220000,
		0x00000000, 0xf8040140,
	};
	struct rig r;

	rig_open(&r, "a31-mp2");
	edm_setup(&r, p3, sizeof(p3) / 4);
	kick(&r);
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA), 34u, "first task ran");
	testmem_w32(r.mem, T_PROBE_VA, 0);
	kick(&r);
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA), 0u, "no second event task without fa440700");
	/* a reset brings it back */
	sgxemu_write(r.e, SGX544_CR_MASTER_SOFT_RESET, T_RESET_PULSE_RAW);
	sgxemu_write(r.e, SGX544_CR_MASTER_SOFT_RESET, 0);
	edm_setup(&r, p3, sizeof(p3) / 4);
	kick(&r);
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA), 34u, "runs after a reset");
	rig_close(&r);
}

static void test_edm_emit(int with_fa44)
{
	/* p4 at 0: limm r0, #0x00800900; limm r2, #0x2010; limm r4, #0;
	 *          emit.t2 r0, r1, r2 [f12 f13 imm=2115]; fa440700; nop [end] */
	static const uint32_t p4[] = {
		0x00000900, 0xfc200040, 0x00402010, 0xfc200000, 0x00800000, 0xfc200000,
		0x00c00082, 0xfb20b108, 0x00000000, 0xfa440700, 0x00000000, 0xf8040140,
	};
	/* p5 at 0x200, the worker: twelve stores of 68 (no limit), a test, a call and its return:
	 *   ...; test.isubu16.ne p0, r3, r2, #68; (p0) br #2; st.a.d r1, #12, r2 [moe];
	 *   br #2 [link]; br #3; imae r5, r2, #1, #1 [t2=u32]; lapc; st.a.d r1, #13, r5 [moe];
	 *   fa440700; nop [end] */
	uint32_t p5[2 * 24];
	unsigned int n = 0;
	static const uint32_t tail[] = {
		0x20768144, 0x48010280, 0x00000002, 0xf9000040, 0x80004602, 0xf0220000,
		0x00000002, 0xf8000240, 0x00000003, 0xf8000040, 0xa0a08081, 0xa8030080,
		0x00000000, 0xf8000080, 0x80004685, 0xf0220000, 0x00000000, 0xfa440700,
		0x00000000, 0xf8040140,
	};
	uint32_t code[(T_WORKER_OFF_BYTES + sizeof(p5)) / 4] = { 0 };
	struct rig r;
	int landed = 0;

	p5[n++] = 0x00230000; p5[n++] = 0xfc200000;
	p5[n++] = 0x00400044; p5[n++] = 0xfc200000;
	for (int i = 0; i < 12; i++) {
		p5[n++] = T_ST_MOE_LO(i);
		p5[n++] = T_ST_MOE_HI;
	}
	for (unsigned int i = 0; i < sizeof(tail) / 4; i++)
		p5[n++] = tail[i];
	memcpy(code, p4, sizeof(p4));
	if (!with_fa44) {
		code[8] = 0x00000000;	/* the fa440700 becomes a plain nop */
		code[9] = 0xf8000140;
	}
	memcpy(code + T_WORKER_OFF_BYTES / 4, p5, n * 4);
	rig_open(&r, "a31-mp2");
	edm_setup(&r, code, T_WORKER_OFF_BYTES / 4 + n);
	put_launch_pds_w1(r.mem, T_EMIT_PDS_VA, T_WORKER_OFF_BYTES, T_DOUTU1_UNLIMITED_RAW);
	kick(&r);
	for (int i = 0; i <= 12; i++)
		landed += testmem_r32(r.mem, T_PROBE_VA + 4 * i) == 68;
	if (with_fa44) {
		CHECK_EQ(landed, 13, "the worker isn't limited");
		CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA + 4 * 13), 69u, "call and return");
		CHECK_EQ(sgxemu_last_error(r.e)[0], 0, "no error");
	} else {
		CHECK_EQ(landed, 0, "without fa440700 the worker never runs");
	}
	rig_close(&r);
}


/*
 * A load with h1 (USSE1's cache bit) runs as the plain load; smlsi's increments steer a
 * moe repeat; a repeat without moe steps the base and the address (usse2-isa.md "Loads and
 * stores from a pixel task", sgx544-a31.md "The load's h1"). Ten memory operations.
 */
#define T_H1_SRC_DWORD		9u
#define T_H1_SRC_RAW		0x4d4d0001u

static void test_edm_moe_and_h1(void)
{
	static const uint32_t p[] = {
		0x00230000, 0xfc200000,	/* limm r1, #0x30000 */
		0x00400011, 0xfc200000,	/* limm r2, #0x11 */
		0x00600022, 0xfc200000,	/* limm r3, #0x22 */
		0x00800033, 0xfc200000,	/* limm r4, #0x33 */
		0x01430000, 0xfc200000,	/* limm r10, #0x30000 */
		0x01630100, 0xfc200000,	/* limm r11, #0x30100 */
		0xa0c04480, 0xe8230002,	/* ld.a.d r6, r1, #9 [moe f2_2] (h1) */
		0x00000000, 0xf9200000,	/* wdf */
		0x80004006, 0xf0220000,	/* st.a.d r1, #0, r6 [moe] */
		0x00000001, 0xfa100000,	/* smlsi #0, #0, #0, #1: the base held, the data steps */
		0x80004202, 0xf0222000,	/* st.a.d r1, #4, r2 [moe rpt=3] */
		0x01000000, 0xfa100000,	/* smlsi #1, #0, #0, #0: the destination steps */
		0xa1004200, 0xe8231000,	/* ld.a.d r8, r1, #4 [moe rpt=2] */
		0x00000000, 0xf9200000,	/* wdf */
		0x80004309, 0xf0220000,	/* st.a.d r1, #6, r9 [moe] */
		0x80028002, 0xf0021000,	/* st.a.d r10, #0, r2 [rpt=2] (no moe) */
		0x00000000, 0xfa440700, 0x00000000, 0xf8040140,
	};
	char text[96];
	struct rig r;

	sgxemu_usse2_format(p[12], p[13], text, sizeof(text));
	CHECK(strstr(text, "f2_2") != NULL, "h1 shown as f2_2: %s", text);
	sgxemu_usse2_format(p[18], p[19], text, sizeof(text));
	CHECK(!strcmp(text, "smlsi #0, #0, #0, #1"), "smlsi text: %s", text);
	rig_open(&r, "a31-mp2");
	edm_setup(&r, p, sizeof(p) / 4);
	testmem_w32(r.mem, T_PROBE_VA + 4 * T_H1_SRC_DWORD, T_H1_SRC_RAW);
	kick(&r);
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA), T_H1_SRC_RAW, "the h1 load reads as the plain one");
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA + 16), 0x33u, "base held: the last of three data");
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA + 20), 0u, "the immediate offset doesn't step");
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA + 24), 0x33u, "the destination stepped to r9");
	/* round 5 (the S4): without moe the base and data step by smlsi's src0 and src2, 0 here */
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA + 4), 0x11u, "no moe: r10 + 4(0 + 1)");
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA + 8), 0x11u, "no moe: r10 + 4(0 + 1 + 1), r2 again");
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA + 0x108), 0u, "no moe: r11 not the second base");
	CHECK_EQ(sgxemu_last_error(r.e)[0], 0, "no error");
	rig_close(&r);
}

/* ldr's register-index form (kind 0) and an odd destination (sgx544-a31.md) */
static void test_edm_ldr_forms(void)
{
	static const uint32_t p[] = {
		0x00230000, 0xfc200000,	/* limm r1, #0x30000 */
		0x00a00008, 0xfc200000,	/* limm r5, #8 */
		0x00a00007, 0xfc200002,	/* limm pa5, #7 */
		0x00e00005, 0xfe200000,	/* ldr r7, r5: CORE_ID */
		0x20600005, 0xfe200000,	/* ldr r3, pa5 */
		0x21200008, 0xfe210000,	/* ldr r9, #8: an odd destination */
		0x00000000, 0xf9200000,	/* wdf */
		0x80004007, 0xf0220000,	/* st.a.d r1, #0, r7 [moe] */
		0x80004083, 0xf0220000,	/* st.a.d r1, #1, r3 [moe] */
		0x80004109, 0xf0220000,	/* st.a.d r1, #2, r9 [moe] */
		0x00000000, 0xfa440700, 0x00000000, 0xf8040140,
	};
	char text[96];
	struct rig r;

	sgxemu_usse2_format(p[6], p[7], text, sizeof(text));
	CHECK(!strcmp(text, "ldr r7, r5"), "ldr register-index text: %s", text);
	rig_open(&r, "a31-mp2");
	edm_setup(&r, p, sizeof(p) / 4);
	kick(&r);
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA), 0x01191201u, "ldr r7, r5 (8): CORE_ID");
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA + 4), sgxemu_read(r.e, 4 * 7), "ldr r3, pa5 (7)");
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA + 8), 0x01191201u, "ldr r9, #8");
	CHECK_EQ(sgxemu_last_error(r.e)[0], 0, "no error");
	rig_close(&r);
}

/*
 * An emit's control word gives its program's data rows (b23 up), so dense data rows are
 * data; the DOUTU's pair comes from src1's row (b11 clear) or src2's (b11 set); its second
 * word's b0 lifts the ten-operation limit (sgx544-a31.md "The emit's control word").
 */
#define T_EMIT_CTRL_2ROWS	0x01001000u
#define T_EMIT_STORES		12
#define T_PDS_MOVS_DOUTU_SRC2_ROW1_RAW	0x07001985u	/* the pair from src2's row 1: words 6, 7 */
#define T_DENSE_RAW		0x5eedf00du

static void test_edm_emit_rows(uint32_t movs, unsigned int at, uint32_t w1, int want)
{
	/* the event task: test_edm_emit's p4 with limm r0, #0x01001000 (T_EMIT_CTRL_2ROWS) */
	static const uint32_t p4[] = {
		0x00001000, 0xfc200080, 0x00402010, 0xfc200000, 0x00800000, 0xfc200000,
		0x00c00082, 0xfb20b108, 0x00000000, 0xfa440700, 0x00000000, 0xf8040140,
	};
	uint32_t code[(T_WORKER_OFF_BYTES + 8 * (T_EMIT_STORES + 4)) / 4] = { 0 };
	uint32_t pds[2 * 4 + 2];
	unsigned int n = T_WORKER_OFF_BYTES / 4;
	struct rig r;
	int landed = 0;

	memcpy(code, p4, sizeof(p4));
	code[n++] = 0x00230000; code[n++] = 0xfc200000;	/* limm r1, #0x30000 */
	code[n++] = 0x00400044; code[n++] = 0xfc200000;	/* limm r2, #0x44 */
	for (int i = 0; i < T_EMIT_STORES; i++) {
		code[n++] = T_ST_MOE_LO(i);
		code[n++] = T_ST_MOE_HI;
	}
	code[n++] = 0x00000000; code[n++] = 0xfa440700;
	code[n++] = 0x00000000; code[n++] = 0xf8040140;
	for (unsigned int i = 0; i < 8; i++)
		pds[i] = T_DENSE_RAW;
	pds[at] = T_CODE_BASE_KERNEL | (T_WORKER_OFF_BYTES / T_INSN_BYTES) << 4;
	pds[at + 1] = w1;
	pds[8] = movs;
	pds[9] = T_PDS_HALT_RAW;
	rig_open(&r, "a31-mp2");
	edm_setup(&r, code, n);
	put_prog(r.mem, T_EMIT_PDS_VA, pds, sizeof(pds) / 4);
	kick(&r);
	for (int i = 0; i < T_EMIT_STORES; i++)
		landed += testmem_r32(r.mem, T_PROBE_VA + 4 * i) == 0x44;
	CHECK(landed == want, "movs 0x%08x, pair at %u, w1 0x%x: %d stores, want %d", movs, at, w1,
	      landed, want);
	rig_close(&r);
}



/* ---- round 2: event programs, the core register store's forms, setl/savl and more ---------
 *
 * Each repeats a tablet result (sgx544-a31.md, "Event programs with several data rows" and the
 * sections after it). The programs whose words are given as { word index, word } pairs are our
 * probes, built for this layout (AREA 0x10000, PROBE 0x30000); zero words are left out.
 */

#define T_WORKERS		24
#define T_WORKER_STRIDE		0x40u
#define T_PDS_HALT		T_PDS_HALT_RAW
#define T_EVENT_ENABLE_TIMER	0x20000000u	/* EVENT_PDS_ENABLE's timer bit (b29) */
#define T_EVENT_TIMER_RAW	0x01100000u	/* run, period 0x100000 */
#define T_EVENT_PDS_DATA1_RAW	0x00012001u	/* the kernel's EVENT_PDS_DATA1 */
#define T_IN0_KICK2_RAW		0x00010000u
#define T_IN0_TIMER_RAW		0x00000002u
#define T_CORE_ID_RAW		0x01191201u

static void put_sparse(struct testmem *m, uint32_t va, const uint32_t (*w)[2], unsigned int n)
{
	for (unsigned int i = 0; i < n; i++)
		testmem_w32(m, va + 4 * w[i][0], w[i][1]);
}

#define PUT_SPARSE(m, va, arr) put_sparse(m, va, arr, sizeof(arr) / sizeof(arr[0]))

/* worker k's DOUTU word 0: code base 15, byte 0x200 + 0x40 k */
static uint32_t t_worker(unsigned int k)
{
	return T_CODE_BASE_KERNEL | (T_WORKER_OFF_BYTES + T_WORKER_STRIDE * k) / T_INSN_BYTES << 4;
}

/*
 * Code 0: fa440700 and the end; worker k at 0x200 + 0x40 k: limm r1, #0x30000;
 * limm r2, #(k + 1); st.a.d r1, #0, r2 [moe]; wdf; fa440700; nop [end].
 */
static void put_workers(struct testmem *m)
{
	static const uint32_t end[] = { 0x00000000, 0xfa440700, 0x00000000, 0xf8040140 };

	put_prog(m, T_CODE_VA, end, sizeof(end) / 4);
	for (unsigned int k = 0; k < T_WORKERS; k++) {
		const uint32_t w[] = {
			0x00230000, 0xfc200000, 0x00400000 | (k + 1), 0xfc200000,
			T_ST_MOE_LO(0), T_ST_MOE_HI, 0x00000000, 0xf9200000,
			0x00000000, 0xfa440700, 0x00000000, 0xf8040140,
		};
		put_prog(m, T_CODE_VA + T_WORKER_OFF_BYTES + T_WORKER_STRIDE * k, w, sizeof(w) / 4);
	}
}

static void rig_edm(struct rig *r, uint32_t data0)
{
	clocks_on(r->e);
	testmem_map_identity(r->mem);
	sgxemu_write(r->e, SGX_CR_BIF_CTRL, 0);
	sgxemu_write(r->e, SGX_CR_BIF_DIR_LIST_BASE0, TESTMEM_PD_PA);
	sgxemu_write(r->e, SGX_CR_USE_CODE_BASE_0 + 4 * T_CODE_BASE_KERNEL,
		     T_CODE_VA / 64 | T_USE_CODE_BASE_DM3);
	sgxemu_write(r->e, SGX_CR_EVENT_PDS_BASE, T_EVENT_PDS_VA);
	sgxemu_write(r->e, T_CORE0_BANK + SGX_CR_EVENT_PDS_DATA0, data0);
	sgxemu_write(r->e, T_CORE0_BANK + SGX_CR_EVENT_PDS_DATA1, T_EVENT_PDS_DATA1_RAW);
}

/* An event program of @n words with EVENT_PDS_DATA0 @data0: the worker it starts (k + 1), or 0. */
static uint32_t event_worker(const uint32_t *pds, unsigned int n, uint32_t data0)
{
	struct rig r;
	uint32_t got;

	rig_open(&r, "a31-mp2");
	rig_edm(&r, data0);
	put_workers(r.mem);
	put_prog(r.mem, T_EVENT_PDS_VA, pds, n);
	kick(&r);
	got = testmem_r32(r.mem, T_PROBE_VA);
	CHECK_EQ(sgxemu_last_error(r.e)[0], 0, "no error");
	rig_close(&r);
	return got;
}

/* The code starts at word 4 x DATA0; 2-dword rows; the DOUTU's pair by b11 (as an emit's). */
static void test_event_rows(void)
{
	/* rows 0-1 W0-W7 with a HALT at word 4; row 2 MOVS(src1 row 0), row 3 MOVS(b11, src2
	 * row 1), row 4 MOVS(b11, src2 row 0), each with a HALT */
	uint32_t p[20] = { 0 }, six[T_WORKERS + 2];
	static const struct { uint32_t movs; unsigned int worker; } rows6[] = {
		{ 0x07140185, 20 }, { 0x07140985, 2 }, { 0x07145985, 22 }, { 0x07145185, 20 },
		{ 0x07003985, 14 }, { 0x070c0185, 12 }, { 0x07001185, 0 },
	};
	static const unsigned int want[] = { 0, 0, 0 + 1, 6 + 1, 2 + 1 };

	for (unsigned int k = 0; k < 8; k++)
		p[k] = t_worker(k);
	p[4] = T_PDS_HALT;
	p[8] = 0x07000185; p[9] = T_PDS_HALT;
	p[12] = 0x07001985; p[13] = T_PDS_HALT;
	p[16] = 0x07000985; p[17] = T_PDS_HALT;
	for (uint32_t d = 0; d < sizeof(want) / sizeof(want[0]); d++)
		CHECK_EQ(event_worker(p, 20, d), want[d], "DATA0 against the worker");
	for (unsigned int k = 0; k < T_WORKERS; k++)
		six[k] = t_worker(k);
	six[T_WORKERS + 1] = T_PDS_HALT;
	for (unsigned int i = 0; i < sizeof(rows6) / sizeof(rows6[0]); i++) {
		six[T_WORKERS] = rows6[i].movs;
		CHECK(event_worker(six, T_WORKERS + 2, 6) == rows6[i].worker + 1,
		      "six rows, MOVS 0x%08x: worker %u", rows6[i].movs, rows6[i].worker);
	}
}

/*
 * DOUTA's selects (value b10-11, control b8-9) and the inputs (rows 0x20 up): in0, in1 and
 * in4 into pa0, pa1 and pa4, then the task at code 0 stores them. @timer: the event timer
 * starts the program, not EVENT_KICK2.
 */
static const uint32_t t_evin_pds[] = {
	0x0000000f, 0x04000000, 0x00000000, 0x00000100,	/* row 0: DOUTU pair; 0, pa1's control */
	0x00000000, 0x00000000, 0x00000200, 0x00000300,	/* row 1 */
	0x00000000, 0x00000000, 0x00000400, 0x00000500,	/* row 2: pa4's control */
	0x07800206, 0x07800706, 0x07882206, 0x07000185, T_PDS_HALT,
};
/* limm r1, #0x30000; st.a.d r1, #0, pa0 [moe]; #1, pa1; #2, pa4; wdf; fa440700; end */
static const uint32_t t_evin_code[] = {
	0x00230000, 0xfc200000, 0xa0004000, 0xf0220000, 0xa0004081, 0xf0220000,
	0xa0004104, 0xf0220000, 0x00000000, 0xf9200000, 0x00000000, 0xfa440700,
	0x00000000, 0xf8040140,
};

static void rig_evin(struct rig *r)
{
	rig_open(r, "a31-mp2");
	rig_edm(r, 3);
	put_prog(r->mem, T_CODE_VA, t_evin_code, sizeof(t_evin_code) / 4);
	put_prog(r->mem, T_EVENT_PDS_VA, t_evin_pds, sizeof(t_evin_pds) / 4);
}

static void test_event_inputs(bool timer)
{
	struct rig r;

	rig_evin(&r);
	if (timer) {
		sgxemu_write(r.e, T_CORE0_BANK + SGX_CR_EVENT_PDS_ENABLE, T_EVENT_ENABLE_TIMER);
		sgxemu_write(r.e, T_CORE0_BANK + SGX_CR_EVENT_TIMER, T_EVENT_TIMER_RAW);
		sgxemu_set_time(r.e, sgxemu_next_event_ns(r.e));
		sgxemu_run(r.e, T_RUN_INSNS);
	} else {
		kick(&r);
	}
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA), timer ? T_IN0_TIMER_RAW : T_IN0_KICK2_RAW, "in0");
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA + 4), 0u, "in1");
	/* model: the timer's count is not run down; the hardware read 0x010ffe21 */
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA + 8), timer ? T_EVENT_TIMER_RAW : 0u, "in4");
	CHECK_EQ(sgxemu_last_error(r.e)[0], 0, "no error");
	rig_close(&r);
}

/*
 * Round 5 (C 2026-12-26 on the S4 and the A31): an event the master's enable (0x4a58)
 * starts has its own in0 flag, b0's (the DPM commit) in0 b2; the same event through core
 * 0's own enable gives in0 0.
 */
#define T_IN0_DPM_COMMIT	0x00000004u
#define T_MASTER_BANK		0x4000u

static void test_event_input_master(bool master)
{
	struct rig r;

	rig_evin(&r);
	sgxemu_write(r.e, T_MASTER_BANK + SGX_CR_EVENT_PDS_ENABLE,
		     master ? SGX_CR_EVENT_STATUS_DPM_COMMIT_FLAG : 0);
	sgxemu_write(r.e, T_CORE0_BANK + SGX_CR_EVENT_PDS_ENABLE,
		     master ? 0 : SGX_CR_EVENT_STATUS_DPM_COMMIT_FLAG);
	sgxemu_write(r.e, T_CORE0_BANK + SGX544_CR_DPM_COMMIT, SGX544_CR_DPM_COMMIT_RUN_FLAG);
	sgxemu_run(r.e, T_RUN_INSNS);
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA), master ? T_IN0_DPM_COMMIT : 0u, "event in0");
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA + 4), 0u, "event in1");
	CHECK_EQ(sgxemu_last_error(r.e)[0], 0, "no error");
	rig_close(&r);
}

/* TST on an input sets p0 when it is 0; BRA cc 0 takes p0, b23 inverts, the target from code 0 */
static void test_event_tst(void)
{
	uint32_t p[] = {
		0, 1, 0, 1,			/* row 0: W1's pair (DS0), W2's (DS1) */
		0, 0, 0x07000185, T_PDS_HALT, 0x07000985, T_PDS_HALT,
	};
	static const struct { uint32_t tst, bra; unsigned int worker; } cases[] = {
		{ 0x87800000, 0x90000004, 1 },	/* in0 (0x10000) is not 0: no branch */
		{ 0x87820000, 0x90000004, 2 },	/* in1 is 0: the branch to word 4, W2 */
		{ 0x87800000, 0x90800004, 2 },	/* inverted */
	};

	p[0] = t_worker(1);
	p[2] = t_worker(2);
	for (unsigned int i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		p[4] = cases[i].tst;
		p[5] = cases[i].bra;
		CHECK(event_worker(p, sizeof(p) / 4, T_EVENT_DATA0_KERNEL) == cases[i].worker + 1,
		      "tst 0x%08x bra 0x%08x: worker %u", cases[i].tst, cases[i].bra, cases[i].worker);
	}
}

/* doutd.s.in: an emitted program's DOUTD of four words from row 0, then its DOUTU (b11) */
static const uint32_t t_doutd[][2] = {
	{ 0x000, 0x00000900 }, { 0x001, 0xfc200040 }, { 0x002, 0x00401040 },
	{ 0x003, 0xfc200000 }, { 0x004, 0x00800000 }, { 0x005, 0xfc200000 },
	{ 0x006, 0x00c00082 }, { 0x007, 0xfb20b108 }, { 0x008, 0x00000000 },
	{ 0x009, 0xfa440700 }, { 0x00a, 0x00000000 }, { 0x00b, 0xf8040140 },
	{ 0x080, 0x00030000 }, { 0x081, 0xfc200000 }, { 0x082, 0xb0000000 },
	{ 0x083, 0xf0220000 }, { 0x084, 0xb0000081 }, { 0x085, 0xf0220000 },
	{ 0x086, 0xb0000102 }, { 0x087, 0xf0220000 }, { 0x088, 0xb0000183 },
	{ 0x089, 0xf0220000 }, { 0x08a, 0xa0000200 }, { 0x08b, 0xf0220000 },
	{ 0x08c, 0xa0000281 }, { 0x08d, 0xf0220000 }, { 0x08e, 0xa0000302 },
	{ 0x08f, 0xf0220000 }, { 0x090, 0xa0000383 }, { 0x091, 0xf0220000 },
	{ 0x092, 0xb0000404 }, { 0x093, 0xf0220000 }, { 0x094, 0xb0000485 },
	{ 0x095, 0xf0220000 }, { 0x096, 0xb0000506 }, { 0x097, 0xf0220000 },
	{ 0x098, 0xb0000587 }, { 0x099, 0xf0220000 }, { 0x09a, 0x00000000 },
	{ 0x09b, 0xf9200000 }, { 0x09c, 0x00000000 }, { 0x09d, 0xfa440700 },
	{ 0x09e, 0x00000000 }, { 0x09f, 0xf8040140 }, { 0x100, 0x00010480 },
	{ 0x101, 0x00000003 }, { 0x102, 0x0000040f }, { 0x103, 0x00000001 },
	{ 0x104, 0x07000183 }, { 0x105, 0x07000985 }, { 0x106, 0xaf000000 },
	{ 0x107, 0x00000000 }, { 0x120, 0x5d000010 }, { 0x121, 0x5d000011 },
	{ 0x122, 0x5d000012 }, { 0x123, 0x5d000013 },
};
#define T_DOUTD_CTL_WORD	0x101	/* the DOUTD's control word */
#define T_DOUTD_CTL_REG4_RAW	0x00000403u
#define T_DOUTD_BLOCK_RAW(i)	(0x5d000010u + (i))
#define T_DOUTD_PA_DWORD	4	/* the worker stores sa0-3, pa0-3, sa4-7 */

static void test_emit_doutd(uint32_t ctl)
{
	struct rig r;

	rig_open(&r, "a31-mp2");
	rig_edm(&r, T_EVENT_DATA0_KERNEL);
	put_launch_pds(r.mem, T_EVENT_PDS_VA, 0);
	PUT_SPARSE(r.mem, T_CODE_VA, t_doutd);
	if (ctl)
		testmem_w32(r.mem, T_CODE_VA + 4 * T_DOUTD_CTL_WORD, ctl);
	kick(&r);
	for (unsigned int i = 0; i < 4; i++) {
		CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA + 4 * (T_DOUTD_PA_DWORD + i)),
			 ctl ? 0u : T_DOUTD_BLOCK_RAW(i), "the DOUTD's words in pa0-3");
		CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA + 4 * i), 0u, "none in sa0-3");
	}
	CHECK_EQ(sgxemu_last_error(r.e)[0], 0, "no error");
	rig_close(&r);
}

/* str3.s.in: the four forms of str, each read back by ldr */
static const uint32_t t_str3[][2] = {
	{ 0x000, 0x00030000 }, { 0x001, 0xfc200000 }, { 0x002, 0x00310010 },
	{ 0x003, 0xfc204080 }, { 0x004, 0x005b0030 }, { 0x005, 0xfc2021d0 },
	{ 0x006, 0x00620020 }, { 0x007, 0xfc208110 }, { 0x008, 0x00a0029a },
	{ 0x009, 0xfc200000 }, { 0x00a, 0x2001409a }, { 0x00b, 0xfe290000 },
	{ 0x00c, 0x00000000 }, { 0x00d, 0xf9200000 }, { 0x00e, 0x2101401a },
	{ 0x00f, 0xfe210000 }, { 0x010, 0x00000000 }, { 0x011, 0xf9200000 },
	{ 0x012, 0x80000008 }, { 0x013, 0xf0220000 }, { 0x014, 0x00000185 },
	{ 0x015, 0xfe280000 }, { 0x016, 0x00000000 }, { 0x017, 0xf9200000 },
	{ 0x018, 0x2101401a }, { 0x019, 0xfe210000 }, { 0x01a, 0x00000000 },
	{ 0x01b, 0xf9200000 }, { 0x01c, 0x80000088 }, { 0x01d, 0xf0220000 },
	{ 0x01e, 0xa001781a }, { 0x01f, 0xfe2b0000 }, { 0x020, 0x00000000 },
	{ 0x021, 0xf9200000 }, { 0x022, 0x2101401a }, { 0x023, 0xfe210000 },
	{ 0x024, 0x00000000 }, { 0x025, 0xf9200000 }, { 0x026, 0x80000108 },
	{ 0x027, 0xf0220000 }, { 0x028, 0x800cf805 }, { 0x029, 0xfe2a0000 },
	{ 0x02a, 0x00000000 }, { 0x02b, 0xf9200000 }, { 0x02c, 0x2101401a },
	{ 0x02d, 0xfe210000 }, { 0x02e, 0x00000000 }, { 0x02f, 0xf9200000 },
	{ 0x030, 0x80000188 }, { 0x031, 0xf0220000 }, { 0x032, 0x00000000 },
	{ 0x033, 0xf9200000 }, { 0x034, 0x00000000 }, { 0x035, 0xfa440700 },
	{ 0x036, 0x00000000 }, { 0x037, 0xf8040140 },
};

/* savl2.s.in (savl into r5 after calls at 6 and 10) and setl.s.in (setl, then lapc) */
static const uint32_t t_savl[][2] = {
	{ 0x000, 0x00030000 }, { 0x001, 0xfc200000 }, { 0x002, 0x00c66666 },
	{ 0x003, 0xfc219130 }, { 0x004, 0x01200003 }, { 0x005, 0xfc200000 },
	{ 0x006, 0x01800000 }, { 0x007, 0xfc200000 }, { 0x008, 0x01c00006 },
	{ 0x009, 0xfc200000 }, { 0x00a, 0x00e00018 }, { 0x00b, 0xfc200000 },
	{ 0x00c, 0x0000000a }, { 0x00d, 0xf8000240 }, { 0x00e, 0x81830089 },
	{ 0x00f, 0xa8020000 }, { 0x010, 0x000c860e }, { 0x011, 0x48080181 },
	{ 0x012, 0x00000017 }, { 0x013, 0xf9000040 }, { 0x014, 0x00000380 },
	{ 0x015, 0xf80000c0 }, { 0x016, 0x00000000 }, { 0x017, 0xf8000080 },
	{ 0x020, 0x00a00000 }, { 0x021, 0xf8000100 }, { 0x022, 0x80000005 },
	{ 0x023, 0xf0220000 }, { 0x024, 0x80000086 }, { 0x025, 0xf0220000 },
	{ 0x026, 0x00000000 }, { 0x027, 0xf9200000 }, { 0x028, 0x00000000 },
	{ 0x029, 0xf8000080 }, { 0x030, 0x003e0024 }, { 0x031, 0xfc230060 },
	{ 0x032, 0x80000401 }, { 0x033, 0xf0220000 }, { 0x034, 0x00000000 },
	{ 0x035, 0xf9200000 }, { 0x036, 0x00000000 }, { 0x037, 0xfa440700 },
	{ 0x038, 0x00000000 }, { 0x039, 0xf8040140 }, { 0x040, 0x003e0032 },
	{ 0x041, 0xfc230060 }, { 0x042, 0x80000481 }, { 0x043, 0xf0220000 },
	{ 0x044, 0x00000000 }, { 0x045, 0xf9200000 }, { 0x046, 0x00000000 },
	{ 0x047, 0xfa440700 }, { 0x048, 0x00000000 }, { 0x049, 0xf8040140 },
};
static const uint32_t t_setl[][2] = {
	{ 0x000, 0x00030000 }, { 0x001, 0xfc200000 }, { 0x002, 0x01200004 },
	{ 0x003, 0xfc200000 }, { 0x004, 0x01400000 }, { 0x005, 0xfc200000 },
	{ 0x006, 0x01c00008 }, { 0x007, 0xfc200000 }, { 0x008, 0x0000000c },
	{ 0x009, 0xf8000240 }, { 0x00a, 0x81428089 }, { 0x00b, 0xa8020000 },
	{ 0x00c, 0x8000060a }, { 0x00d, 0xf0220000 }, { 0x00e, 0x000c850e },
	{ 0x00f, 0x48080181 }, { 0x010, 0x00000004 }, { 0x011, 0xf9000040 },
	{ 0x012, 0x00000280 }, { 0x013, 0xf80000c0 }, { 0x014, 0x00000000 },
	{ 0x015, 0xf8000080 }, { 0x016, 0x00000000 }, { 0x017, 0xf8000140 },
	{ 0x018, 0x00000000 }, { 0x019, 0xf9200000 }, { 0x01a, 0x00000000 },
	{ 0x01b, 0xfa440700 }, { 0x01c, 0x00000000 }, { 0x01d, 0xf8040140 },
	{ 0x01e, 0x00000000 }, { 0x01f, 0xf8000140 }, { 0x020, 0x00a00000 },
	{ 0x021, 0xf8000100 }, { 0x022, 0x80000205 }, { 0x023, 0xf0220000 },
	{ 0x024, 0x00000000 }, { 0x025, 0xf9200000 }, { 0x026, 0x00000000 },
	{ 0x027, 0xf8000080 },
};

/* drc.s.in: ldr on DRC 0 and DRC 1 (h0), then idf with h0 and wdf on DRC 1 */
static const uint32_t t_drc[][2] = {
	{ 0x000, 0x00030000 }, { 0x001, 0xfc200000 }, { 0x002, 0x21000008 },
	{ 0x003, 0xfe210000 }, { 0x004, 0x2141401c }, { 0x005, 0xfe210001 },
	{ 0x006, 0x00000000 }, { 0x007, 0xf9200000 }, { 0x008, 0x00000000 },
	{ 0x009, 0xf9200001 }, { 0x00a, 0x80000008 }, { 0x00b, 0xf0220000 },
	{ 0x00c, 0x8000008a }, { 0x00d, 0xf0220000 }, { 0x00e, 0x00200002 },
	{ 0x00f, 0xfc234060 }, { 0x010, 0x80000101 }, { 0x011, 0xf0220000 },
	{ 0x012, 0x00000000 }, { 0x013, 0xf8200001 }, { 0x014, 0x00000000 },
	{ 0x015, 0xf9200001 }, { 0x016, 0x00200003 }, { 0x017, 0xfc234060 },
	{ 0x018, 0x80000181 }, { 0x019, 0xf0220000 }, { 0x01a, 0x00000000 },
	{ 0x01b, 0xf9200000 }, { 0x01c, 0x00000000 }, { 0x01d, 0xfa440700 },
	{ 0x01e, 0x00000000 }, { 0x01f, 0xf8040140 },
};

/* greg.s.in with the emit: g16, g17, g21, g22 in the event task, then in an emitted worker */
static const uint32_t t_greg[][2] = {
	{ 0x000, 0x00030000 }, { 0x001, 0xfc200000 }, { 0x002, 0x60202800 },
	{ 0x003, 0x50030008 }, { 0x004, 0x60402880 }, { 0x005, 0x50030008 },
	{ 0x006, 0x60602a80 }, { 0x007, 0x50030008 }, { 0x008, 0x60802b00 },
	{ 0x009, 0x50030008 }, { 0x00a, 0x80000001 }, { 0x00b, 0xf0220000 },
	{ 0x00c, 0x80000082 }, { 0x00d, 0xf0220000 }, { 0x00e, 0x80000103 },
	{ 0x00f, 0xf0220000 }, { 0x010, 0x80000184 }, { 0x011, 0xf0220000 },
	{ 0x012, 0x00000000 }, { 0x013, 0xf9200000 }, { 0x014, 0x00000900 },
	{ 0x015, 0xfc200040 }, { 0x016, 0x00401040 }, { 0x017, 0xfc200000 },
	{ 0x018, 0x00800000 }, { 0x019, 0xfc200000 }, { 0x01a, 0x00c00082 },
	{ 0x01b, 0xfb20b108 }, { 0x01c, 0x00000000 }, { 0x01d, 0xfa440700 },
	{ 0x01e, 0x00000000 }, { 0x01f, 0xf8040140 }, { 0x080, 0x00030000 },
	{ 0x081, 0xfc200000 }, { 0x082, 0x60202800 }, { 0x083, 0x50030008 },
	{ 0x084, 0x60402880 }, { 0x085, 0x50030008 }, { 0x086, 0x60602a80 },
	{ 0x087, 0x50030008 }, { 0x088, 0x60802b00 }, { 0x089, 0x50030008 },
	{ 0x08a, 0x80000401 }, { 0x08b, 0xf0220000 }, { 0x08c, 0x80000482 },
	{ 0x08d, 0xf0220000 }, { 0x08e, 0x80000503 }, { 0x08f, 0xf0220000 },
	{ 0x090, 0x80000584 }, { 0x091, 0xf0220000 }, { 0x092, 0x00000000 },
	{ 0x093, 0xf9200000 }, { 0x094, 0x00000000 }, { 0x095, 0xfa440700 },
	{ 0x096, 0x00000000 }, { 0x097, 0xf8040140 }, { 0x100, 0x0000040f },
	{ 0x101, 0x00000001 }, { 0x102, 0x00000000 }, { 0x103, 0x00000000 },
	{ 0x104, 0x07000185 }, { 0x105, 0xaf000000 },
};

/* phas.s.in: stores, the suspend word, stores */
static const uint32_t t_suspend[][2] = {
	{ 0x000, 0x00030000 }, { 0x001, 0xfc200000 }, { 0x002, 0x21000051 },
	{ 0x003, 0xfe210000 }, { 0x004, 0x21414044 }, { 0x005, 0xfe210000 },
	{ 0x006, 0x00000000 }, { 0x007, 0xf9200000 }, { 0x008, 0x003e0001 },
	{ 0x009, 0xfc217120 }, { 0x00a, 0x80000001 }, { 0x00b, 0xf0220000 },
	{ 0x00c, 0x80000088 }, { 0x00d, 0xf0220000 }, { 0x00e, 0x8000010a },
	{ 0x00f, 0xf0220000 }, { 0x010, 0x00000000 }, { 0x011, 0xf9200000 },
	{ 0x012, 0x00000000 }, { 0x013, 0xfac80000 }, { 0x014, 0x21000051 },
	{ 0x015, 0xfe210000 }, { 0x016, 0x21414044 }, { 0x017, 0xfe210000 },
	{ 0x018, 0x00000000 }, { 0x019, 0xf9200000 }, { 0x01a, 0x003e0002 },
	{ 0x01b, 0xfc217120 }, { 0x01c, 0x80000181 }, { 0x01d, 0xf0220000 },
	{ 0x01e, 0x80000208 }, { 0x01f, 0xf0220000 }, { 0x020, 0x8000028a },
	{ 0x021, 0xf0220000 }, { 0x022, 0x00000000 }, { 0x023, 0xf9200000 },
	{ 0x024, 0x00000000 }, { 0x025, 0xfa440700 }, { 0x026, 0x00000000 },
	{ 0x027, 0xf8040140 },
};

static void run_sparse(struct rig *r, const uint32_t (*w)[2], unsigned int n)
{
	rig_open(r, "a31-mp2");
	rig_edm(r, T_EVENT_DATA0_KERNEL);
	put_launch_pds(r->mem, T_EVENT_PDS_VA, 0);
	put_sparse(r->mem, T_CODE_VA, w, n);
	kick(r);
}

#define T_SAVL_SAVED_DWORD	1	/* r6, which the calls must not touch */
#define T_SAVL_KEPT_RAW		0x66666666u
#define T_SAVL_MARK_DWORD	8
#define T_SAVL_MARK_RAW		0xc0de0024u
#define T_SUSPEND_MARK_RAW	0x5e5e0001u
#define T_SUSPEND_AFTER_DWORD	3

static void test_round2_usse(void)
{
	struct rig r;
	struct sgxemu_stats s;
	char text[96];

	run_sparse(&r, t_str3, sizeof(t_str3) / sizeof(t_str3[0]));
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA), 0x11110010u, "str #index, r1");
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA + 4), 0x22220020u, "str r5 (the index), r3");
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA + 8), 0x70u, "str #index, #0x70");
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA + 12), 0x70u, "str r5, #0x70");
	CHECK_EQ(sgxemu_last_error(r.e)[0], 0, "str: no error");
	rig_close(&r);
	sgxemu_usse2_format(0x00000185, 0xfe280000, text, sizeof(text));
	CHECK(!strcmp(text, "str r5, r3"), "str register-index text: %s", text);
	sgxemu_usse2_format(0xa001781a, 0xfe2b0000, text, sizeof(text));
	CHECK(!strcmp(text, "str #666, #112"), "str immediate text: %s", text);

	run_sparse(&r, t_savl, sizeof(t_savl) / sizeof(t_savl[0]));
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA), 7u, "savl: the return point, an instruction index");
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA + 4 * T_SAVL_SAVED_DWORD), T_SAVL_KEPT_RAW, "r6 kept");
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA + 4 * T_SAVL_MARK_DWORD), T_SAVL_MARK_RAW, "returned");
	rig_close(&r);
	sgxemu_usse2_format(0x00a00000, 0xf8000100, text, sizeof(text));
	CHECK(!strcmp(text, "savl r5"), "savl text: %s", text);
	sgxemu_usse2_format(0x00000280, 0xf80000c0, text, sizeof(text));
	CHECK(!strcmp(text, "setl r5"), "setl text: %s", text);

	run_sparse(&r, t_setl, sizeof(t_setl) / sizeof(t_setl[0]));
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA + 16), 5u, "setl, lapc: the call's value");
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA + 48), 8u, "setl, lapc: returned");
	rig_close(&r);

	run_sparse(&r, t_drc, sizeof(t_drc) / sizeof(t_drc[0]));
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA), T_CORE_ID_RAW, "ldr on DRC 0");
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA + 4), T_EVENT_PDS_DATA1_RAW, "ldr on DRC 1 (h0)");
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA + 12), 0xd0c00003u, "after idf with h0");
	CHECK_EQ(sgxemu_last_error(r.e)[0], 0, "drc: no error");
	rig_close(&r);
	sgxemu_usse2_format(0x2141401c, 0xfe210001, text, sizeof(text));
	CHECK(!strcmp(text, "ldr r10, #668 [drc1]"), "ldr DRC text: %s", text);

	run_sparse(&r, t_greg, sizeof(t_greg) / sizeof(t_greg[0]));
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA + 8), 0x1fu, "g21 in the event task");
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA + 40), 0x1eu, "g21 in the emitted worker");
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA) | testmem_r32(r.mem, T_PROBE_VA + 4) |
		 testmem_r32(r.mem, T_PROBE_VA + 12), 0u, "g16, g17, g22");
	rig_close(&r);

	run_sparse(&r, t_suspend, sizeof(t_suspend) / sizeof(t_suspend[0]));
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA), T_SUSPEND_MARK_RAW, "stores before the word");
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA + 4 * T_SUSPEND_AFTER_DWORD), 0u, "none after");
	sgxemu_get_stats(r.e, &s);
	CHECK_EQ(s.stalled_tasks, 0, "no stall");
	CHECK_EQ(sgxemu_read(r.e, T_CORE0_BANK + SGX544_CR_EDM_BUSY_A) & SGX544_CR_EDM_BUSY_A_ENDS_MASK,
		 0u, "0x0b10 does not count it");
	testmem_w32(r.mem, T_PROBE_VA, 0);
	kick(&r);
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA), T_SUSPEND_MARK_RAW, "the next kick runs a task");
	rig_close(&r);
	sgxemu_usse2_format(0x00000000, 0xfac80000, text, sizeof(text));
	CHECK(!strcmp(text, "suspend"), "suspend text: %s", text);
}

/* A store's h1 runs as the plain store; an immediate in the src2 slot (bank 2, h16) stores it */
static void test_st_h1(void)
{
	static const uint32_t p[] = {
		0x00230000, 0xfc200000,	/* limm r1, #0x30000 */
		0x00400033, 0xfc200000,	/* limm r2, #0x33 */
		0x80004002, 0xf0220002,	/* st.a.d r1, #0, r2 [moe f2_2] */
		0xa00042da, 0xf0230002,	/* st.a.d r1, #5, #0x5a [moe f2_2] */
		0x00000000, 0xf9200000, 0x00000000, 0xfa440700, 0x00000000, 0xf8040140,
	};
	struct rig r;

	rig_open(&r, "a31-mp2");
	edm_setup(&r, p, sizeof(p) / 4);
	kick(&r);
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA), 0x33u, "st with h1");
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA + 20), 0x5au, "st with h1 of an immediate");
	CHECK_EQ(sgxemu_last_error(r.e)[0], 0, "no error");
	rig_close(&r);
}

/* 0x0380: the region-header clear (the tablet's dumps at 2 x 2 macrotiles of 4 x 4 tiles) */
#define T_RGN_VA		(T_PROBE_VA + 0x1000)
#define T_RGN_FILL_RAW		0x5a5a5a5au
#define T_RGN_ENTRY_BYTES	12
#define T_MT_4_RAW		0x01004004u	/* 0x0208, 0x020c: a macrotile 4 tiles a side */
#define T_EVENT_STATUS2_CLEARED	0x20u
#define T_CR_MT_X		0x0208	/* the macrotile boundaries, x and y */
#define T_CR_MT_Y		0x020c
#define T_CR_MT_STRIDE		0x0214	/* a macrotile's entries apart */
#define T_RGN_FILL_BYTES	0x1000u
#define T_CORE_BANK_STRIDE	0x4000u

static void region_clear(uint32_t last_tile, uint32_t stride, const uint32_t (*want)[2], unsigned int n)
{
	struct rig r;

	rig_open(&r, "a31-mp2");
	rig_edm(&r, T_EVENT_DATA0_KERNEL);
	for (unsigned int i = 0; i < T_RGN_FILL_BYTES; i += 4)
		testmem_w32(r.mem, T_RGN_VA + i, T_RGN_FILL_RAW);
	sgxemu_write(r.e, T_CR_MT_X, T_MT_4_RAW);
	sgxemu_write(r.e, T_CR_MT_Y, T_MT_4_RAW);
	sgxemu_write(r.e, T_CR_MT_STRIDE, stride);
	sgxemu_write(r.e, SGX544_CR_TA_LAST_TILE, last_tile);
	sgxemu_write(r.e, SGX544_CR_TA_RGN, T_RGN_VA);
	sgxemu_write(r.e, SGX544_CR_TA_RGN_CLEAR, SGX544_TA_RGN_CLEAR_RUN_FLAG);
	for (unsigned int i = 0; i < n; i++)
		CHECK(testmem_r32(r.mem, T_RGN_VA + T_RGN_ENTRY_BYTES * want[i][0]) == want[i][1],
		      "last tile 0x%x, entry %u: 0x%08x, want 0x%08x", last_tile, want[i][0],
		      testmem_r32(r.mem, T_RGN_VA + T_RGN_ENTRY_BYTES * want[i][0]), want[i][1]);
	CHECK_EQ(testmem_r32(r.mem, T_RGN_VA + 4), T_RGN_FILL_RAW, "word 1 left as it was");
	CHECK_EQ(testmem_r32(r.mem, T_RGN_VA + 8), 0u, "word 2 zero");
	CHECK_EQ(sgxemu_read(r.e, SGX544_CR_TA_RGN_CLEAR), 0u, "0x0380 reads 0");
	for (unsigned int c = 0; c < T_A31_CORES; c++)
		CHECK_EQ(sgxemu_read(r.e, T_CORE0_BANK + T_CORE_BANK_STRIDE * c + SGX_CR_EVENT_STATUS2) &
			 T_EVENT_STATUS2_CLEARED, T_EVENT_STATUS2_CLEARED, "EVENT_STATUS2 b5");
	rig_close(&r);
}

static void test_region_clear(void)
{
	static const uint32_t all8[][2] = {
		{ 0, 0x04000400 }, { 1, 0x00020400 }, { 15, 0x10060406 }, { 16, 0x04001408 },
		{ 31, 0x1006140e }, { 32, 0x04082400 }, { 47, 0x100e2406 }, { 48, 0x04083408 },
		{ 63, 0x900e340e },
	};
	static const uint32_t two[][2] = {
		{ 0, 0x04000400 }, { 2, 0x00040200 }, { 5, 0x90020402 }, { 16, 0x00001208 },
		{ 32, 0x00082200 }, { 63, 0x000e320e },
	};
	static const uint32_t one[][2] = { { 0, 0x94000400 }, { 1, 0x00020200 } };
	static const uint32_t spread[][2] = { { 5, 0x90020402 }, { 256, 0x00001208 } };

	region_clear(0x7007, 0x10, all8, sizeof(all8) / sizeof(all8[0]));
	region_clear(0x1001, 0x10, two, sizeof(two) / sizeof(two[0]));
	region_clear(0x0000, 0x10, one, sizeof(one) / sizeof(one[0]));
	region_clear(0x1001, 0x100, spread, sizeof(spread) / sizeof(spread[0]));
}

/* ---- facts of 2026-12-11 and 2026-12-15 (sgx544-emulator.md "Settled on the hardware") -- */

/* 0x024c = 2, the state load's: EVENT_STATUS b21 (the tablet read 0x00200100 after the load) */
#define T_DPM_LOAD_RAW		4u	/* 0x0694, 0x0698: the load */
#define T_OTPM_LOAD_RAW		2u	/* 0x024c: the load's */
#define T_OTPM_FLUSH_RAW	4u	/* 0x024c: the store's */
#define T_EVENT_B21		0x00200000u
#define T_EVENT_3D_LOADED	0x00000100u

static void test_otpm_load_event(void)
{
	struct rig r;

	rig_open(&r, "a31-mp2");
	clocks_on(r.e);
	sgxemu_write(r.e, T_CORE0_BANK + SGX_CR_OTPM, T_OTPM_FLUSH_RAW);
	CHECK_EQ(sgxemu_read(r.e, T_CORE0_BANK + SGX_CR_EVENT_STATUS) & T_EVENT_B21, 0u,
		 "0x024c = 4 raises no b21");
	sgxemu_write(r.e, T_CORE0_BANK + SGX_CR_DPM_TA_STATE_CTL, T_DPM_LOAD_RAW);
	sgxemu_write(r.e, T_CORE0_BANK + SGX_CR_DPM_3D_STATE_CTL, T_DPM_LOAD_RAW);
	sgxemu_write(r.e, T_CORE0_BANK + SGX_CR_OTPM, T_OTPM_LOAD_RAW);
	CHECK_EQ(sgxemu_read(r.e, T_CORE0_BANK + SGX_CR_EVENT_STATUS) & (T_EVENT_B21 | T_EVENT_3D_LOADED),
		 T_EVENT_B21 | T_EVENT_3D_LOADED, "after the load, EVENT_STATUS b21 and b8");
	CHECK_EQ(sgxemu_last_error(r.e)[0], 0, "no error");
	rig_close(&r);
}

/*
 * The pixel control word's b13 and b14: address bit 31 of the primary's and the secondary's
 * fetch. The programs are only at 0x80800000 up (a page table of their own); the same
 * addresses without bit 31 are not mapped, so a dropped bit faults there.
 */
#define T_HI_PT_PA		0x3000u		/* the page table for 0x80800000 up */
#define T_HI_VA			0x80800000u
#define T_PDE_SPAN_BYTES	0x00400000u	/* what one page directory entry maps */
#define T_HI_PDE		(T_HI_VA / T_PDE_SPAN_BYTES)
#define T_HI_PAGE_PA		0x00050000u	/* what 0x80800000 maps */
#define T_PIX_PRIMARY_LOW	0x00800000u	/* the programs' addresses without bit 31 */
#define T_PIX_SECONDARY_LOW	0x00800100u
#define T_PIX_DATA_WORDS	4u
#define T_PDS_STATE_ADDR_UNIT_BYTES	16u
#define T_PDS_STATE_DATA_MASK	GENMASK(31, 27)	/* the data words over 4 */
#define T_PIX_STATE(addr)	((addr) / T_PDS_STATE_ADDR_UNIT_BYTES | \
				 FIELD_PREP(T_PDS_STATE_DATA_MASK, T_PIX_DATA_WORDS / 4u))
#define T_PCTL_PRIMARY_B31_SHIFT	13
#define T_PCTL_PRIMARY_B31_FLAG		BIT(T_PCTL_PRIMARY_B31_SHIFT)
#define T_PCTL_SECONDARY_B31_SHIFT	14
#define T_PCTL_SECONDARY_B31_FLAG	BIT(T_PCTL_SECONDARY_B31_SHIFT)
#define T_PE_PDS_VA		0x00050400u	/* the pixel event's program: a halt */
#define T_BG_BLOCK_VA		0x00051000u
#define T_BG_WORDS		24u
#define T_BG_SECONDARY_WORD	0u
#define T_BG_PCTL_WORD		1u
#define T_BG_PRIMARY_WORD	2u
#define T_BG_WIDTH_WORD		18u
#define T_BG_HEIGHT_WORD	20u
#define T_BG_SIZE_BIAS_PX	0x1000u
#define T_BG_WIDTH_MASK		GENMASK(31, 16)
#define T_BG_HEIGHT_MASK	GENMASK(23, 8)
#define T_BG_SIZE_32PX_W	FIELD_PREP(T_BG_WIDTH_MASK, T_BG_SIZE_BIAS_PX + 32u)
#define T_BG_SIZE_32PX_H	FIELD_PREP(T_BG_HEIGHT_MASK, T_BG_SIZE_BIAS_PX + 32u)
#define T_BG_OBJECT_TAG		0x02000000u

static void put_halt_program(struct testmem *m, uint32_t pa)
{
	for (unsigned int i = 0; i < T_PIX_DATA_WORDS; i++)
		testmem_w32(m, pa + 4 * i, 0);
	testmem_w32(m, pa + 4 * T_PIX_DATA_WORDS, T_PDS_HALT_RAW);
}

static void pctl_render(uint32_t pctl, const char *want_fault)
{
	struct rig r;
	const char *err;

	rig_open(&r, "a31-mp2");
	rig_edm(&r, T_EVENT_DATA0_KERNEL);
	testmem_w32(r.mem, TESTMEM_PD_PA + 4 * T_HI_PDE, T_HI_PT_PA | TESTMEM_PTE_VALID_FLAG);
	testmem_w32(r.mem, T_HI_PT_PA, T_HI_PAGE_PA | TESTMEM_PTE_VALID_FLAG);
	put_halt_program(r.mem, T_HI_PAGE_PA + (T_PIX_PRIMARY_LOW % TESTMEM_PAGE_BYTES));
	put_halt_program(r.mem, T_HI_PAGE_PA + (T_PIX_SECONDARY_LOW % TESTMEM_PAGE_BYTES));
	testmem_w32(r.mem, T_PE_PDS_VA, T_PDS_HALT_RAW);
	for (unsigned int i = 0; i < T_BG_WORDS; i++)
		testmem_w32(r.mem, T_BG_BLOCK_VA + 4 * i, 0);
	testmem_w32(r.mem, T_BG_BLOCK_VA + 4 * T_BG_SECONDARY_WORD, T_PIX_STATE(T_PIX_SECONDARY_LOW));
	testmem_w32(r.mem, T_BG_BLOCK_VA + 4 * T_BG_PCTL_WORD, pctl);
	testmem_w32(r.mem, T_BG_BLOCK_VA + 4 * T_BG_PRIMARY_WORD, T_PIX_STATE(T_PIX_PRIMARY_LOW));
	testmem_w32(r.mem, T_BG_BLOCK_VA + 4 * T_BG_WIDTH_WORD, T_BG_SIZE_32PX_W);
	testmem_w32(r.mem, T_BG_BLOCK_VA + 4 * T_BG_HEIGHT_WORD, T_BG_SIZE_32PX_H);
	sgxemu_write(r.e, SGX_CR_BIF_3D_REQ_BASE, 0);
	sgxemu_write(r.e, SGX544_CR_3D_RENDER_TYPE, SGX544_RENDER_TYPE_VAL_TRANSFER);
	sgxemu_write(r.e, SGX544_CR_3D_FIRST_TILE, 0);
	sgxemu_write(r.e, SGX544_CR_3D_LAST_TILE, 0);
	sgxemu_write(r.e, SGX544_CR_ISP_BGOBJ, SGX544_ISP_BGOBJ_ON_FLAG);
	sgxemu_write(r.e, SGX544_CR_ISP_BG_OBJECT, T_BG_OBJECT_TAG |
		     T_BG_BLOCK_VA / SGX544_BG_OBJECT_BLOCK_UNIT_BYTES);
	sgxemu_write(r.e, SGX544_CR_PIXEL_EVENT_PDS, T_PE_PDS_VA);
	sgxemu_write(r.e, SGX544_CR_PIXEL_EVENT_ROWS, 0);
	sgxemu_write(r.e, T_CORE0_BANK + SGX544_CR_3D_KICK, SGX544_CR_3D_KICK_START_FLAG);
	sgxemu_run(r.e, T_RUN_INSNS);
	err = sgxemu_last_error(r.e);
	if (want_fault)
		CHECK(strstr(err, want_fault) != NULL, "pctl 0x%08x: error \"%s\", want a fault at %s",
		      pctl, err, want_fault);
	else
		CHECK(err[0] == 0, "pctl 0x%08x: error \"%s\"", pctl, err);
	rig_close(&r);
}

static void test_pctl_addr_b31(void)
{
	pctl_render(T_PCTL_PRIMARY_B31_FLAG | T_PCTL_SECONDARY_B31_FLAG, NULL);
	pctl_render(T_PCTL_PRIMARY_B31_FLAG, "0x00800100");	/* the secondary's bit dropped */
	pctl_render(T_PCTL_SECONDARY_B31_FLAG, "0x00800000");	/* the primary's */
}

/*
 * The TA writes the stream offsets: after a kick with a terminate, each inside tile's word 1
 * is its stream's offset from the PB base, 0x1000, 0x1040, ... in array order (the tablet's
 * 2 x 2 tiles: entries 0, 1, 4 and 5), and each stream is ended. Word 1 starts as garbage.
 */
#define T_PB_VA			0x00100000u	/* BIF_TA_REQ_BASE */
#define T_VDM_VA		0x00052000u
#define T_TERM_PDS_VA		0x00052100u
#define T_VDM_TYPE_MASK		GENMASK(31, 28)
#define T_VDM_TYPE_VAL_TERMINATE	6u
#define T_VDM_PDS_UNIT_BYTES	16u
#define T_VDM_TERMINATE_W0	(FIELD_PREP(T_VDM_TYPE_MASK, T_VDM_TYPE_VAL_TERMINATE) | \
				 T_TERM_PDS_VA / T_VDM_PDS_UNIT_BYTES)
#define T_VDM_END		0xc0000000u
#define T_STREAM_END		0xc0000000u
#define T_STREAM_FIRST		0x1000u
#define T_STREAM_BLOCK		0x40u
#define T_LAST_TILE_2X2		0x1001u
#define T_MT_STRIDE_16		0x10u
#define T_RGN_W1_BYTE		4u
#define T_OUTSIDE_ENTRY		2u

static void test_ta_stream_offsets(void)
{
	static const unsigned int inside[] = { 0, 1, 4, 5 };
	struct rig r;

	rig_open(&r, "a31-mp2");
	rig_edm(&r, T_EVENT_DATA0_KERNEL);
	for (unsigned int i = 0; i < T_RGN_FILL_BYTES; i += 4)
		testmem_w32(r.mem, T_RGN_VA + i, T_RGN_FILL_RAW);
	sgxemu_write(r.e, T_CR_MT_X, T_MT_4_RAW);
	sgxemu_write(r.e, T_CR_MT_Y, T_MT_4_RAW);
	sgxemu_write(r.e, T_CR_MT_STRIDE, T_MT_STRIDE_16);
	sgxemu_write(r.e, SGX544_CR_TA_LAST_TILE, T_LAST_TILE_2X2);
	sgxemu_write(r.e, SGX544_CR_TA_RGN, T_RGN_VA);
	sgxemu_write(r.e, SGX544_CR_TA_RGN_CLEAR, SGX544_TA_RGN_CLEAR_RUN_FLAG);
	sgxemu_write(r.e, SGX_CR_BIF_TA_REQ_BASE, T_PB_VA);
	testmem_w32(r.mem, T_TERM_PDS_VA, T_PDS_HALT_RAW);
	testmem_w32(r.mem, T_VDM_VA, T_VDM_TERMINATE_W0);
	testmem_w32(r.mem, T_VDM_VA + 4, 0);
	testmem_w32(r.mem, T_VDM_VA + 8, T_VDM_END);
	sgxemu_write(r.e, SGX544_CR_TA_VDM, T_VDM_VA);
	sgxemu_write(r.e, SGX544_CR_TA_KICK, SGX544_TA_KICK_RUN_FLAG);
	sgxemu_run(r.e, T_RUN_INSNS);
	CHECK(sgxemu_last_error(r.e)[0] == 0, "TA kick: error \"%s\"", sgxemu_last_error(r.e));
	for (unsigned int k = 0; k < sizeof(inside) / sizeof(inside[0]); k++) {
		uint32_t off = T_STREAM_FIRST + T_STREAM_BLOCK * k;

		CHECK(testmem_r32(r.mem, T_RGN_VA + T_RGN_ENTRY_BYTES * inside[k] + T_RGN_W1_BYTE) == off,
		      "entry %u's word 1: 0x%08x, want 0x%08x", inside[k],
		      testmem_r32(r.mem, T_RGN_VA + T_RGN_ENTRY_BYTES * inside[k] + T_RGN_W1_BYTE), off);
		CHECK_EQ(testmem_r32(r.mem, T_PB_VA + off), T_STREAM_END, "the stream is ended");
	}
	CHECK_EQ(testmem_r32(r.mem, T_RGN_VA + T_RGN_ENTRY_BYTES * T_OUTSIDE_ENTRY + T_RGN_W1_BYTE),
		 T_RGN_FILL_RAW,
		 "an outside entry's word 1 left as it was");
	rig_close(&r);
}

/* ---- the texture unit ---------------------------------------------------- */

#define T_TEX_VA		0x00040000u
#define T_TEX_FMT_8888		0x0cu	/* T1 b24-28 */
#define T_TEX_LAYOUT_SHIFT	29
#define T_TEX_LAYOUT_LINEAR	3u
#define T_TEX_LAYOUT_CUBE	2u
#define T_TEX_CUBE_FACES	6
#define T_TEX_T0_ETC1		(1u << 31)
#define T_TEX_WIDTH_SHIFT	12
#define T_TEX_FMT_SHIFT		24
#define T_TEX_T0_WRAP_CLAMP	(2u << 3 | 2u << 6)
#define T_TEX_T0_NO_MIPS	(0x3ffu << 17)
#define T_TEX_T0_MIPS		(0x3fcu << 17)
#define T_TEX_T0_LAST_LEVEL_1	(0x3f1u << 17)
#define T_TEX_T0_BIAS_MINUS_1	((55u << 4 | 0xcu) << 17)
#define T_TEX_T0_LINEAR		(1u << 10 | 1u << 12)
#define T_TEX_T3_B13		(1u << 13)
#define T_TEX_TEXEL(x, y, l)	(0xff000000u | (uint32_t)(l) << 16 | (uint32_t)(y) << 8 | (uint32_t)(x))

static uint32_t tex_t1(unsigned int w, unsigned int h, unsigned int layout)
{
	return (h - 1) | (w - 1) << T_TEX_WIDTH_SHIFT | T_TEX_FMT_8888 << T_TEX_FMT_SHIFT |
	       layout << T_TEX_LAYOUT_SHIFT;
}

/* (x, y)'s index in a twiddled square of side n: y's bit lowest at each step */
static uint32_t tex_twiddle(unsigned int x, unsigned int y, unsigned int n)
{
	uint32_t i = 0;

	for (unsigned int b = 0; (1u << b) < n; b++)
		i |= ((y >> b) & 1) << (2 * b) | ((x >> b) & 1) << (2 * b + 1);
	return i;
}

static uint32_t tex_sample(struct rig *r, const uint32_t t[4], const struct sgxemu_tex_coord *tc)
{
	float c[SGXEMU_TEX_CHANNELS] = { 0 };

	CHECK(sgxemu_tex544_sample(r->e, 0, t, tc, c) == 0, "the sample ran");
	return sgxemu_tex544_pack_u8(c);
}

static void test_tex(void)
{
	struct rig r;
	struct sgxemu_tex_coord tc = { 0 };
	uint32_t t[4];

	rig_open(&r, "a31-mp2");
	clocks_on(r.e);
	testmem_map_identity(r.mem);
	sgxemu_write(r.e, SGX_CR_BIF_CTRL, 0);
	sgxemu_write(r.e, SGX_CR_BIF_DIR_LIST_BASE0, TESTMEM_PD_PA);
	sgxemu_write(r.e, SGX544_CR_0BB4, 0);
	/* a 4 x 4 twiddled 8888 mipmap: level 0, then level 1 (2 x 2), then level 2 */
	for (unsigned int y = 0; y < 4; y++)
		for (unsigned int x = 0; x < 4; x++)
			testmem_w32(r.mem, T_TEX_VA + 4 * tex_twiddle(x, y, 4), T_TEX_TEXEL(x, y, 0));
	for (unsigned int y = 0; y < 2; y++)
		for (unsigned int x = 0; x < 2; x++)
			testmem_w32(r.mem, T_TEX_VA + 4 * (16 + tex_twiddle(x, y, 2)), T_TEX_TEXEL(x, y, 1));
	testmem_w32(r.mem, T_TEX_VA + 4 * 20, T_TEX_TEXEL(0, 0, 2));
	t[0] = T_TEX_T0_NO_MIPS;
	t[1] = tex_t1(4, 4, 0);
	t[2] = T_TEX_VA;
	t[3] = T_TEX_T3_B13;
	tc.u = 0.375f;	/* texel 1 */
	tc.v = 0.625f;	/* texel 2 */
	CHECK_EQ(tex_sample(&r, t, &tc), T_TEX_TEXEL(1, 2, 0), "twiddled nearest (1, 2)");
	tc.u = 1.375f;	/* repeat: texel 1 again */
	CHECK_EQ(tex_sample(&r, t, &tc), T_TEX_TEXEL(1, 2, 0), "repeat wraps");
	t[0] |= T_TEX_T0_WRAP_CLAMP;
	CHECK_EQ(tex_sample(&r, t, &tc), T_TEX_TEXEL(3, 2, 0), "clamp holds the edge");
	/* bilinear halfway between texels 1 and 2 of row 2: x bytes 1 and 2 average to 1.5, rounded */
	t[0] = T_TEX_T0_NO_MIPS | T_TEX_T0_LINEAR;
	tc.u = 0.5f;
	CHECK_EQ(tex_sample(&r, t, &tc), T_TEX_TEXEL(2, 2, 0), "bilinear between (1, 2) and (2, 2)");
	/* minified by 2 with mips: level 1, nearest */
	t[0] = T_TEX_T0_MIPS;
	tc.u = 0.375f;
	tc.derivs = true;
	tc.dudx = 0.5f;
	tc.dvdy = 0.5f;
	CHECK_EQ(tex_sample(&r, t, &tc), T_TEX_TEXEL(0, 1, 1), "level 1 of a mipmap minified by 2");
	tc.derivs = false;
	tc.lod_known = true;
	tc.lod = 2.0f;
	CHECK_EQ(tex_sample(&r, t, &tc), T_TEX_TEXEL(0, 0, 2), "an explicit lod of 2");
	t[0] = T_TEX_T0_LAST_LEVEL_1;
	CHECK_EQ(tex_sample(&r, t, &tc), T_TEX_TEXEL(0, 1, 1), "a lod of 2 with a last level of 1");
	t[0] = T_TEX_T0_BIAS_MINUS_1;
	CHECK_EQ(tex_sample(&r, t, &tc), T_TEX_TEXEL(0, 1, 1), "a lod of 2 with a bias of -1");
	/* a linear 5 x 2: rows 8 texels apart */
	testmem_w32(r.mem, T_TEX_VA + 0x400 + 4 * (8 + 4), T_TEX_TEXEL(4, 1, 0));
	t[0] = T_TEX_T0_NO_MIPS;
	t[1] = tex_t1(5, 2, T_TEX_LAYOUT_LINEAR);
	t[2] = T_TEX_VA + 0x400;
	memset(&tc, 0, sizeof(tc));
	tc.u = 0.9f;
	tc.v = 0.75f;
	CHECK_EQ(tex_sample(&r, t, &tc), T_TEX_TEXEL(4, 1, 0), "linear layout's pitch is 8");

	/* a 1 x 1 cube map, its faces back to back in GL's order: face f holds f */
	for (unsigned int f = 0; f < T_TEX_CUBE_FACES; f++)
		testmem_w32(r.mem, T_TEX_VA + 0x800 + 4 * f, T_TEX_TEXEL(f, 0, 0));
	t[0] = T_TEX_T0_NO_MIPS;
	t[1] = tex_t1(1, 1, T_TEX_LAYOUT_CUBE);
	t[2] = T_TEX_VA + 0x800;
	{
		static const float dir[T_TEX_CUBE_FACES][3] = {
			{ 1, 0.2f, 0.1f }, { -1, 0.2f, 0.1f }, { 0.2f, 1, 0.1f },
			{ 0.2f, -1, 0.1f }, { 0.2f, 0.1f, 1 }, { 0.2f, 0.1f, -1 },
		};

		for (unsigned int f = 0; f < T_TEX_CUBE_FACES; f++) {
			memset(&tc, 0, sizeof(tc));
			tc.cube = true;
			tc.u = dir[f][0];
			tc.v = dir[f][1];
			tc.r = dir[f][2];
			CHECK_EQ(tex_sample(&r, t, &tc), T_TEX_TEXEL(f, 0, 0), "a cube read's face");
		}
		/* a 16 x 16 cube with no mipmaps: faces 0x400 apart, no 0x800 grid (TEX.md 8) */
		for (unsigned int f = 0; f < T_TEX_CUBE_FACES; f++)
			for (unsigned int i = 0; i < 16 * 16; i++)
				testmem_w32(r.mem, T_TEX_VA + 0x2000 + 0x400 * f + 4 * i,
					    T_TEX_TEXEL(f, 1, 0));
		t[1] = tex_t1(16, 16, T_TEX_LAYOUT_CUBE);
		t[2] = T_TEX_VA + 0x2000;
		for (unsigned int f = 0; f < T_TEX_CUBE_FACES; f++) {
			memset(&tc, 0, sizeof(tc));
			tc.cube = true;
			tc.u = dir[f][0];
			tc.v = dir[f][1];
			tc.r = dir[f][2];
			CHECK_EQ(tex_sample(&r, t, &tc), T_TEX_TEXEL(f, 1, 0),
				 "a 16 x 16 cube's face, no mipmaps");
		}
	}

	/*
	 * a 4 x 4 ETC1 texture, one block, as our driver stores it (each half's bytes reversed):
	 * individual mode, base colors (0x8, 0x4, 0x2) both halves, table 0, every index 0
	 * (+2): every texel (0x8a, 0x46, 0x24), channel 0 first
	 */
	{
		static const uint8_t blk[8] = { 0x00, 0x22, 0x44, 0x88, 0, 0, 0, 0 };

		memcpy(r.mem->b + T_TEX_VA + 0x1000, blk, sizeof(blk));
	}
	t[0] = T_TEX_T0_NO_MIPS | T_TEX_T0_ETC1;
	t[1] = tex_t1(4, 4, 0);
	t[2] = T_TEX_VA + 0x1000;
	memset(&tc, 0, sizeof(tc));
	tc.u = 0.6f;
	tc.v = 0.3f;
	CHECK_EQ(tex_sample(&r, t, &tc), 0xff24468au, "an ETC1 texel");
	rig_close(&r);
}

/* ---- the F32, F32F32, UNORM16 and UNORM16X2 formats ---------------------- */

#define T_TEX_FMT_F32		0x12u	/* T1 b24-28 */
#define T_TEX_FMT_F32F32	0x1eu
#define T_TEX_FMT_UNORM16	0x09u
#define T_TEX_FMT_UNORM16X2	0x0fu
#define T_TEX_WIDE_VA		(T_TEX_VA + 0x4000)
#define T_F32_NAN_BITS		0x7fc12345u	/* a quiet NaN with payload: kept as written */
#define T_F32_DENORMAL_BITS	0x00000001u
#define T_UNORM16_MAX		0xffffu
#define T_UNORM16_HALF		0x8000u

static uint32_t tex_t1_fmt(unsigned int w, unsigned int h, unsigned int fmt)
{
	return (h - 1) | (w - 1) << T_TEX_WIDTH_SHIFT | fmt << T_TEX_FMT_SHIFT |
	       T_TEX_LAYOUT_LINEAR << T_TEX_LAYOUT_SHIFT;
}

static uint32_t f32_bits(float f)
{
	uint32_t u;

	memcpy(&u, &f, sizeof(u));
	return u;
}

#define T_TEX_FMT_SNORM16X2	0x10
#define T_TEX_FMT_UNORM10X3_2	0x0e
#define T_TEX_FMT_RGB9E5	0x19
#define T_TEX_FMT_R11G11B10F	0x1a
#define T_TEX_T3_SELECT_1	0x10000000u
#define T_SNORM16_ONES		0x80017fffu	/* 1, -1 */
#define T_UNORM10_RED		0x000003ffu
/* 2^-9 x 256 and x 128 at the exponent 16: 1 and 0.5 */
#define T_RGB9E5_1_HALF_0	(16u << 27 | 128u << 9 | 256u)
#define T_R11G11B10F_1_2_HALF	(0x1c0u << 22 | 0x400u << 11 | 0x3c0u)

static void test_tex_wide_formats(void)
{
	struct rig r;
	struct sgxemu_tex_coord tc = { 0 };
	float c[SGXEMU_TEX_CHANNELS];
	uint32_t t[4];

	rig_open(&r, "a31-mp2");
	clocks_on(r.e);
	testmem_map_identity(r.mem);
	sgxemu_write(r.e, SGX_CR_BIF_CTRL, 0);
	sgxemu_write(r.e, SGX_CR_BIF_DIR_LIST_BASE0, TESTMEM_PD_PA);
	sgxemu_write(r.e, SGX544_CR_0BB4, 0);
	t[0] = T_TEX_T0_NO_MIPS;
	t[2] = T_TEX_WIDE_VA;
	t[3] = T_TEX_T3_B13;

	/* F32: a 2 x 1 linear texture; a NaN's bits come back, and a linear request is nearest */
	testmem_w32(r.mem, T_TEX_WIDE_VA, T_F32_NAN_BITS);
	testmem_w32(r.mem, T_TEX_WIDE_VA + 4, T_F32_DENORMAL_BITS);
	t[1] = tex_t1_fmt(2, 1, T_TEX_FMT_F32);
	tc.u = 0.25f;
	tc.v = 0.5f;
	CHECK(sgxemu_tex544_sample(r.e, 0, t, &tc, c) == 0, "an F32 sample ran");
	CHECK_EQ(f32_bits(c[0]), T_F32_NAN_BITS, "F32 keeps a NaN's bits");
	CHECK_EQ(f32_bits(c[3]), f32_bits(1.0f), "F32's alpha reads 1");
	t[0] = T_TEX_T0_NO_MIPS | T_TEX_T0_LINEAR;
	tc.u = 0.75f;
	CHECK(sgxemu_tex544_sample(r.e, 0, t, &tc, c) == 0, "an F32 linear sample ran");
	CHECK_EQ(f32_bits(c[0]), T_F32_DENORMAL_BITS, "F32 linear is nearest: a denormal kept");

	/* F32F32: two words a texel, both channels kept */
	t[0] = T_TEX_T0_NO_MIPS;
	t[1] = tex_t1_fmt(1, 1, T_TEX_FMT_F32F32);
	tc.u = 0.5f;
	CHECK(sgxemu_tex544_sample(r.e, 0, t, &tc, c) == 0, "an F32F32 sample ran");
	CHECK_EQ(f32_bits(c[0]), T_F32_NAN_BITS, "F32F32's first word");
	CHECK_EQ(f32_bits(c[1]), T_F32_DENORMAL_BITS, "F32F32's second word");
	CHECK_EQ(f32_bits(c[2]), f32_bits(0.0f), "F32F32's third channel reads 0");

	/* UNORM16 and UNORM16X2: n / 65535, little-endian halves */
	testmem_w32(r.mem, T_TEX_WIDE_VA, T_UNORM16_MAX | T_UNORM16_HALF << 16);
	t[1] = tex_t1_fmt(1, 1, T_TEX_FMT_UNORM16);
	CHECK(sgxemu_tex544_sample(r.e, 0, t, &tc, c) == 0, "a UNORM16 sample ran");
	CHECK_EQ(f32_bits(c[0]), f32_bits(1.0f), "UNORM16 0xffff reads 1");
	CHECK_EQ(f32_bits(c[1]), f32_bits(0.0f), "UNORM16's second channel reads 0");
	t[1] = tex_t1_fmt(1, 1, T_TEX_FMT_UNORM16X2);
	CHECK(sgxemu_tex544_sample(r.e, 0, t, &tc, c) == 0, "a UNORM16X2 sample ran");
	CHECK_EQ(f32_bits(c[1]), f32_bits((float)T_UNORM16_HALF / (float)T_UNORM16_MAX),
		 "UNORM16X2's second half");

	/* the sweep's others: SNORM16X2, UNORM10X3_2 (and its channels 0 and 2 traded by T3's select 1),
	 * RGB9E5 and R11G11B10F */
	testmem_w32(r.mem, T_TEX_WIDE_VA, T_SNORM16_ONES);
	t[1] = tex_t1_fmt(1, 1, T_TEX_FMT_SNORM16X2);
	CHECK(sgxemu_tex544_sample(r.e, 0, t, &tc, c) == 0, "a SNORM16X2 sample ran");
	CHECK_EQ(f32_bits(c[0]), f32_bits(1.0f), "SNORM16X2 0x7fff reads 1");
	CHECK_EQ(f32_bits(c[1]), f32_bits(-1.0f), "SNORM16X2 0x8001 reads -1");
	testmem_w32(r.mem, T_TEX_WIDE_VA, T_UNORM10_RED);
	t[1] = tex_t1_fmt(1, 1, T_TEX_FMT_UNORM10X3_2);
	CHECK(sgxemu_tex544_sample(r.e, 0, t, &tc, c) == 0, "a UNORM10X3_2 sample ran");
	CHECK_EQ(f32_bits(c[0]), f32_bits(1.0f), "UNORM10X3_2's channel 0 is its low field");
	CHECK_EQ(f32_bits(c[2]), f32_bits(0.0f), "UNORM10X3_2's channel 2 is its high one");
	t[3] = T_TEX_T3_B13 | T_TEX_T3_SELECT_1;
	CHECK(sgxemu_tex544_sample(r.e, 0, t, &tc, c) == 0, "a UNORM10X3_2 sample ran, select 1");
	CHECK_EQ(f32_bits(c[2]), f32_bits(1.0f), "select 1 trades channels 0 and 2");
	t[3] = T_TEX_T3_B13;
	testmem_w32(r.mem, T_TEX_WIDE_VA, T_RGB9E5_1_HALF_0);
	t[1] = tex_t1_fmt(1, 1, T_TEX_FMT_RGB9E5);
	CHECK(sgxemu_tex544_sample(r.e, 0, t, &tc, c) == 0, "an RGB9E5 sample ran");
	CHECK_EQ(f32_bits(c[0]), f32_bits(1.0f), "RGB9E5 red");
	CHECK_EQ(f32_bits(c[1]), f32_bits(0.5f), "RGB9E5 green");
	testmem_w32(r.mem, T_TEX_WIDE_VA, T_R11G11B10F_1_2_HALF);
	t[1] = tex_t1_fmt(1, 1, T_TEX_FMT_R11G11B10F);
	CHECK(sgxemu_tex544_sample(r.e, 0, t, &tc, c) == 0, "an R11G11B10F sample ran");
	CHECK_EQ(f32_bits(c[0]), f32_bits(1.0f), "R11G11B10F red");
	CHECK_EQ(f32_bits(c[1]), f32_bits(2.0f), "R11G11B10F green");
	CHECK_EQ(f32_bits(c[2]), f32_bits(0.5f), "R11G11B10F blue");
	rig_close(&r);
}

/* ---- a discarding pixel program's two phases and its kill --------------- */

#define T_PHAS0_LO(target)	((uint32_t)(target))	/* phas.i #target, #1 [wait=1] */
#define T_PHAS0_HI		0xfa440101u
#define T_TEST_FSUB_GE_LO	0x00038001u	/* test.fsub.ge p1, r0, r2 [skipinv h12_15=8] */
#define T_TEST_FSUB_GE_HI	0x48888905u
#define T_ATST8_P1_END_LO	0xf0000184u	/* (p1) atst8 pa0, pa0, sa3, sa4 [end] */
#define T_ATST8_P1_END_HI	0xf9340406u
#define T_PHAS_END_HI		0xfa4c0700u	/* phas.i #0, #0 [end wait=7] */
#define T_PHASE1_WORD		3u
#define T_F32_ONE		0x3f800000u
#define T_F32_MINUS_ONE		0xbf800000u
#define T_DISCARD_BUDGET	16u

static void test_discard(void)
{
	static const uint32_t prog[] = {
		T_PHAS0_LO(T_PHASE1_WORD), T_PHAS0_HI,
		T_TEST_FSUB_GE_LO, T_TEST_FSUB_GE_HI,
		T_ATST8_P1_END_LO, T_ATST8_P1_END_HI,
		0, T_PHAS_END_HI,
	};
	static const struct { uint32_t r2; bool killed; } runs[] = {
		/* keep where 0 - r2 >= 0 */
		{ T_F32_ONE, true },
		{ T_F32_MINUS_ONE, false },
		{ 0, false },
	};
	struct rig r;

	rig_open(&r, "a31-mp2");
	edm_setup(&r, prog, sizeof(prog) / sizeof(prog[0]));
	for (unsigned int i = 0; i < sizeof(runs) / sizeof(runs[0]); i++) {
		struct sgxemu_task t;
		bool ok;

		memset(&t, 0, sizeof(t));
		t.code_base = T_CODE_VA;
		t.pc = T_CODE_VA;
		t.r[2] = runs[i].r2;
		ok = sgxemu_usse_run(r.e, &t, T_DISCARD_BUDGET);
		CHECK(ok, "discard run %u: the task failed (%s)", i, r.e->err);
		CHECK(t.killed == runs[i].killed, "discard run %u: killed %d, want %d", i, t.killed,
		      runs[i].killed);
		CHECK(t.has_phase1 && t.phase1 == T_CODE_VA + T_PHASE1_WORD * T_INSN_BYTES,
		      "discard run %u: phase 1 at 0x%08x", i, t.phase1);
	}
	rig_close(&r);
}

/* ---- depthf: the pixel's depth from a pa register (A31, 2026-12-27) ------ */

#define T_DEPTHF_P1_END_LO	0xf0004184u	/* (p1) depthf pa1, sa3, sa4 [end] */
#define T_DEPTHF_P1_END_HI	0xfb340404u
#define T_DEPTHF_END_HI		0xfb340004u	/* depthf pa1, sa3, sa4 [end] */
#define T_DEPTHF_PA		1u
#define T_F32_HALF		0x3f000000u
#define T_F32_QUARTER		0x3e800000u
#define T_TEXT_BYTES		96u
/* limm with any 32-bit immediate (usse2.c decode_other: l0-20, h4-8, h12-17; bank h0-1) */
#define T_LIMMX_IMM_LO_MASK	GENMASK(20, 0)
#define T_LIMMX_IMM_MID_SHIFT	21
#define T_LIMMX_IMM_MID_MASK	GENMASK(4, 0)
#define T_LIMMX_HI_MID_SHIFT	4
#define T_LIMMX_IMM_TOP_SHIFT	26
#define T_LIMMX_IMM_TOP_MASK	GENMASK(5, 0)
#define T_LIMMX_HI_TOP_SHIFT	12
#define T_LIMMX_DST_SHIFT	21
#define T_LIMMX_BANK_VAL_R	0u
#define T_LIMMX_BANK_VAL_O	1u
#define T_LIMMX_BANK_VAL_PA	2u
#define T_LIMMX_LO(reg, imm)	((uint32_t)(reg) << T_LIMMX_DST_SHIFT | ((imm) & T_LIMMX_IMM_LO_MASK))
#define T_LIMMX_HI(bank, imm)	(0xfc200000u | (bank) |					\
				 (((imm) >> T_LIMMX_IMM_MID_SHIFT) & T_LIMMX_IMM_MID_MASK) << T_LIMMX_HI_MID_SHIFT | \
				 (((imm) >> T_LIMMX_IMM_TOP_SHIFT) & T_LIMMX_IMM_TOP_MASK) << T_LIMMX_HI_TOP_SHIFT)

/* The decode: sgx2-disasm's text for the two forms the A31 ran. */
static void test_depthf_text(void)
{
	static const struct { uint32_t lo, hi; const char *want; } w[] = {
		{ T_DEPTHF_P1_END_LO, T_DEPTHF_P1_END_HI, "(p1) depthf pa1, sa3, sa4 [end]" },
		{ T_DEPTHF_P1_END_LO, T_DEPTHF_END_HI, "depthf pa1, sa3, sa4 [end]" },
	};
	char line[T_TEXT_BYTES];

	for (unsigned int i = 0; i < sizeof(w) / sizeof(w[0]); i++) {
		sgxemu_usse2_format(w[i].lo, w[i].hi, line, sizeof(line));
		CHECK(!strcmp(line, w[i].want), "%08x %08x: \"%s\", want \"%s\"", w[i].lo, w[i].hi, line,
		      w[i].want);
	}
}

/* One pixel task: phas.i; test.fsub.ge p1, r0, r2; depthf; phase 1 the end. */
static void test_depthf_task(void)
{
	static struct sgxemu_tile tile;
	static const struct {
		uint32_t hi, r2;
		bool killed, depth;
	} runs[] = {
		{ T_DEPTHF_P1_END_HI, T_F32_MINUS_ONE, false, true },	/* p1 true */
		{ T_DEPTHF_END_HI, T_F32_ONE, false, true },		/* no predicate */
		/* p1 false: the pixel killed, no depth (hardware, A31 2026-12-27) */
		{ T_DEPTHF_P1_END_HI, T_F32_ONE, true, false },
	};
	struct rig r;

	for (unsigned int i = 0; i < sizeof(runs) / sizeof(runs[0]); i++) {
		const uint32_t prog[] = {
			T_PHAS0_LO(T_PHASE1_WORD), T_PHAS0_HI,
			T_TEST_FSUB_GE_LO, T_TEST_FSUB_GE_HI,
			T_DEPTHF_P1_END_LO, runs[i].hi,
			0, T_PHAS_END_HI,
		};
		struct sgxemu_pixel pix = { .tile = &tile, .px = 0, .py = 0 };
		struct sgxemu_task t;
		bool ok;

		rig_open(&r, "a31-mp2");
		edm_setup(&r, prog, sizeof(prog) / sizeof(prog[0]));
		memset(&t, 0, sizeof(t));
		t.code_base = T_CODE_VA;
		t.pc = T_CODE_VA;
		t.pix = &pix;
		t.r[2] = runs[i].r2;
		t.pa[T_DEPTHF_PA] = T_F32_QUARTER;
		ok = sgxemu_usse_run(r.e, &t, T_DISCARD_BUDGET) && !t.failed;
		CHECK(ok, "depthf run %u: stopped (%s)", i, r.e->err);
		CHECK(t.killed == runs[i].killed, "depthf run %u: killed %d, want %d", i, t.killed,
		      runs[i].killed);
		CHECK(t.depth_out == runs[i].depth, "depthf run %u: depth written %d, want %d", i,
		      t.depth_out, runs[i].depth);
		if (runs[i].depth)
			CHECK_EQ(t.depth_raw, T_F32_QUARTER, "depthf's depth");
		rig_close(&r);
	}
}

/*
 * A render of one host object over tile (0, 0) at depth 0.5, its pixel program a discarding
 * program with depthf pa1 = 0.25 in the kill's place (the A31's D1 probe), the tile's depth
 * stored by the ZLS and read back. Under pass type 5 and 4 the depth is 0.25; under 0 it is 0.5.
 */
#define T_DF_PIX_CODE_OFF	0x400u		/* the pixel program, in base 15's window */
#define T_DF_PDS_VA		0x00060000u	/* its primary PDS program */
#define T_DF_PE_VA		0x00060100u	/* the pixel event's: a halt */
#define T_DF_OBJ_VA		0x00061000u
#define T_DF_STREAM_VA		0x00062000u
#define T_DF_RGN_VA		0x00063000u
#define T_DF_DEPTH_VA		0x00064000u	/* the ZLS's depth store */
#define T_DF_PHASE1_WORD	5u
#define T_DF_OBJ_PDS_WORDS	3u
#define T_DF_OBJ_TSP_WORDS	6u
#define T_DF_OBJ_ISP_WORDS	5u		/* ISP A, B, C, the format and the sets word */
#define T_DF_OBJ_PRIMARY_WORD	2u
#define T_DF_OBJ_VERTICES	3u
#define T_DF_VTX_BIAS		0x4000u
#define T_DF_VTX_SUBPIXELS	16u
#define T_DF_VTX_X_SHIFT	16
#define T_DF_VTX_XY(x, y)	(((x) * T_DF_VTX_SUBPIXELS + T_DF_VTX_BIAS) << T_DF_VTX_X_SHIFT | \
				 ((y) * T_DF_VTX_SUBPIXELS + T_DF_VTX_BIAS))
#define T_DF_TRI_PX		64u		/* the triangle's legs: it covers the 32 x 32 tile */
#define T_DF_ISPA_DCMP_SHIFT	22
#define T_DF_ISPA_DCMP_VAL_ALWAYS 7u
#define T_DF_ISPA_PASS_SHIFT	25
#define T_DF_PASS_VAL_OPAQUE	0u
#define T_DF_PASS_VAL_PUNCH_THROUGH 4u
#define T_DF_PASS_VAL_DEPTH_FEEDBACK 5u
#define T_DF_STREAM_PTR_FLAG	BIT(26)
#define T_DF_STREAM_TERMINATE	0xc0000000u
#define T_DF_RGN_LAST_FLAGS	(BIT(28) | BIT(31))
#define T_DF_RGN_ENTRY_WORDS	3u
#define T_DF_PIXEL		(4u * 32u + 4u)	/* pixel (4, 4) of the tile */
#define T_DF_ZLS_TILE_BYTES	(32u * 32u * 4u)

static void depthf_render(unsigned int pass, uint32_t r2, uint32_t want, const char *want_err)
{
	const uint32_t pix_prog[] = {
		T_PHAS0_LO(T_DF_PIX_CODE_OFF / T_INSN_BYTES + T_DF_PHASE1_WORD), T_PHAS0_HI,
		T_LIMMX_LO(2, r2), T_LIMMX_HI(T_LIMMX_BANK_VAL_R, r2),
		T_LIMMX_LO(T_DEPTHF_PA, T_F32_QUARTER), T_LIMMX_HI(T_LIMMX_BANK_VAL_PA, T_F32_QUARTER),
		T_TEST_FSUB_GE_LO, T_TEST_FSUB_GE_HI,
		T_DEPTHF_P1_END_LO, T_DEPTHF_P1_END_HI,
		0, T_PHAS_END_HI,
	};
	const uint32_t xy[T_DF_OBJ_VERTICES] = {
		T_DF_VTX_XY(0u, 0u), T_DF_VTX_XY(T_DF_TRI_PX, 0u), T_DF_VTX_XY(0u, T_DF_TRI_PX),
	};
	uint32_t isp_va = T_DF_OBJ_VA + 4 * (T_DF_OBJ_PDS_WORDS + T_DF_OBJ_TSP_WORDS);
	uint32_t a = 0;
	struct rig r;
	const char *err;
	uint32_t got;

	rig_open(&r, "a31-mp2");
	rig_edm(&r, T_EVENT_DATA0_KERNEL);
	/* a pixel task's phase targets count from code base 0, its start from the DOUTU's (15) */
	sgxemu_write(r.e, T_CORE0_BANK + SGX_CR_USE_CODE_BASE_0, T_CODE_VA / 64 | T_USE_CODE_BASE_DM3);
	sgxemu_write(r.e, T_CORE0_BANK + SGX_CR_USE_CODE_BASE_0 + 4 * T_CODE_BASE_KERNEL,
		     T_CODE_VA / 64 | T_USE_CODE_BASE_DM3);
	put_prog(r.mem, T_CODE_VA + T_DF_PIX_CODE_OFF, pix_prog, sizeof(pix_prog) / sizeof(pix_prog[0]));
	put_launch_pds_w1(r.mem, T_DF_PDS_VA, T_DF_PIX_CODE_OFF, 0);
	testmem_w32(r.mem, T_DF_PE_VA, T_PDS_HALT_RAW);
	for (unsigned int i = 0; i < T_DF_OBJ_PDS_WORDS + T_DF_OBJ_TSP_WORDS; i++)
		testmem_w32(r.mem, T_DF_OBJ_VA + 4 * i, 0);
	testmem_w32(r.mem, T_DF_OBJ_VA + 4 * T_DF_OBJ_PRIMARY_WORD, T_PIX_STATE(T_DF_PDS_VA));
	testmem_w32(r.mem, isp_va + 4 * a++, pass << T_DF_ISPA_PASS_SHIFT |
					      T_DF_ISPA_DCMP_VAL_ALWAYS << T_DF_ISPA_DCMP_SHIFT);
	while (a < T_DF_OBJ_ISP_WORDS)
		testmem_w32(r.mem, isp_va + 4 * a++, 0);
	for (unsigned int k = 0; k < T_DF_OBJ_VERTICES; k++) {
		testmem_w32(r.mem, isp_va + 4 * a++, xy[k]);
		testmem_w32(r.mem, isp_va + 4 * a++, T_F32_HALF);
	}
	testmem_w32(r.mem, T_DF_STREAM_VA, T_DF_STREAM_PTR_FLAG | isp_va / 4);
	testmem_w32(r.mem, T_DF_STREAM_VA + 4, T_DF_STREAM_TERMINATE);
	testmem_w32(r.mem, T_DF_RGN_VA, T_DF_RGN_LAST_FLAGS);
	testmem_w32(r.mem, T_DF_RGN_VA + 4, T_DF_STREAM_VA);
	testmem_w32(r.mem, T_DF_RGN_VA + 8, 0);
	for (unsigned int i = 0; i < T_DF_ZLS_TILE_BYTES; i += 4)
		testmem_w32(r.mem, T_DF_DEPTH_VA + i, 0);
	sgxemu_write(r.e, SGX_CR_BIF_3D_REQ_BASE, 0);
	sgxemu_write(r.e, SGX_CR_BIF_ZLS_REQ_BASE, 0);
	sgxemu_write(r.e, SGX544_CR_3D_RENDER_TYPE, SGX544_RENDER_TYPE_VAL_REGIONS);
	sgxemu_write(r.e, SGX544_CR_ISP_RGN_BASE, T_DF_RGN_VA);
	sgxemu_write(r.e, SGX544_CR_ISP_BG_DEPTH, T_F32_ONE);
	sgxemu_write(r.e, SGX544_CR_ZLS_CTL, SGX544_ZLS_CTL_DEPTH_STORE_FLAG);
	sgxemu_write(r.e, SGX544_CR_ZLS_DEPTH_STORE, T_DF_DEPTH_VA);
	sgxemu_write(r.e, SGX544_CR_PIXEL_EVENT_PDS, T_DF_PE_VA);
	sgxemu_write(r.e, SGX544_CR_PIXEL_EVENT_ROWS, 0);
	sgxemu_write(r.e, T_CORE0_BANK + SGX544_CR_3D_KICK, SGX544_CR_3D_KICK_START_FLAG);
	sgxemu_run(r.e, T_RUN_INSNS);
	err = sgxemu_last_error(r.e);
	got = testmem_r32(r.mem, T_DF_DEPTH_VA + 4 * T_DF_PIXEL);
	CHECK_EQ(got, want, want_err ? "depthf render: the depth (a stopped task)" : "depthf render: the depth");
	if (want_err)
		CHECK(strstr(err, want_err) != NULL, "pass %u: error \"%s\", want \"%s\"", pass, err, want_err);
	else
		CHECK(err[0] == 0, "pass %u: error \"%s\"", pass, err);
	rig_close(&r);
}

/* the same on the interpreter, the code cache and the native code (SGXEMU_JIT 0, 1, 2) */
static void test_depthf_render(void)
{
	static const char *const modes[] = { "0", "1", "2" };

	for (unsigned int m = 0; m < sizeof(modes) / sizeof(modes[0]); m++) {
		setenv("SGXEMU_JIT", modes[m], 1);
		depthf_render(T_DF_PASS_VAL_DEPTH_FEEDBACK, 0, T_F32_QUARTER, NULL);
		depthf_render(T_DF_PASS_VAL_PUNCH_THROUGH, 0, T_F32_QUARTER, NULL);
		depthf_render(T_DF_PASS_VAL_OPAQUE, 0, T_F32_HALF, NULL);
		/* p1 false: the pixel killed, the tile keeps the background's depth (hardware: a
		 * discard's rows kept the clear's depth) */
		depthf_render(T_DF_PASS_VAL_DEPTH_FEEDBACK, T_F32_ONE, T_F32_ONE, NULL);
	}
	unsetenv("SGXEMU_JIT");
}

/*
 * The PDS's two-sample form (pds_two_samples, A31 2026-12-28): the first
 * DOUTT (0x07041034, F32) takes data words 4-7 as T0-T3, the second (0x070c2834: rows 3 and 2,
 * out0's select set, F32) data words 10-13, its pairs swapped against the first's.
 */
#define T_TWO_PDS_VA		0x00068000u
#define T_TWO_DATA_WORDS	16u
#define T_TWO_DATA_MARK		0x5a5a0000u
#define T_TWO_DOUTT_FIRST	0x07041034u
#define T_TWO_DOUTT_SECOND	0x070c2834u
#define T_TWO_FIRST_TEX_WORD	4u
#define T_TWO_SECOND_TEX_WORD	10u
#define T_TWO_RET_F32		3u

static void test_pds_two_samples(void)
{
	const uint32_t code[] = { T_TWO_DOUTT_FIRST, T_TWO_DOUTT_SECOND, T_PDS_HALT_RAW };
	struct sgxemu_pds_out out;
	struct rig r;

	rig_open(&r, "a31-mp2");
	rig_edm(&r, T_EVENT_DATA0_KERNEL);
	for (unsigned int i = 0; i < T_TWO_DATA_WORDS; i++)
		testmem_w32(r.mem, T_TWO_PDS_VA + 4 * i, T_TWO_DATA_MARK | i);
	put_prog(r.mem, T_TWO_PDS_VA + 4 * T_TWO_DATA_WORDS, code, sizeof(code) / sizeof(code[0]));
	CHECK_EQ(sgxemu_pds544_run(r.e, 0, T_TWO_PDS_VA, T_TWO_DATA_WORDS, NULL, 0, SGXEMU_PDS544_PRIMARY,
				   &out), 0, "two samples: the PDS program ran");
	CHECK_EQ(out.ndoutt, 2u, "two samples: two DOUTTs");
	for (unsigned int k = 0; k < SGXEMU_PDS_DOUTT_WORDS; k++) {
		CHECK_EQ(out.doutt[0][k], T_TWO_DATA_MARK | (T_TWO_FIRST_TEX_WORD + k), "two samples: the first's T");
		CHECK_EQ(out.doutt[1][k], T_TWO_DATA_MARK | (T_TWO_SECOND_TEX_WORD + k), "two samples: the second's T");
	}
	CHECK_EQ(out.doutt_ret[0], T_TWO_RET_F32, "two samples: the first returns F32");
	CHECK_EQ(out.doutt_ret[1], T_TWO_RET_F32, "two samples: the second returns F32");
	rig_close(&r);
}

/* ---- the SGX545's instructions on the SGX544 (the hunt, A31 2026-12-27) --- */

/* the hardware's words (mesa sgx2 usse2.txt, usse2-isa.md "The SGX545's instructions") */
#define T_LOCK_LO(n)		((uint32_t)(n) << 4)		/* lock #n */
#define T_RELEASE_LO(n)		((uint32_t)(n) << 4 | 1u)	/* release #n */
#define T_LOCK_HI		0xfd200000u
#define T_NOP_END_LO		0x00000000u			/* nop [end] */
#define T_NOP_END_HI		0xf8040140u
#define T_HUNT_BUDGET		64u
#define T_HUNT_BASE_REG		21u				/* r21: the ld/st base */
#define T_HUNT_DATA_REG		18u				/* r18: st's data */
#define T_HUNT_MEM0		0x84838281u
#define T_HUNT_MEM1		0x88878685u
#define T_HUNT_A		0x40302010u			/* r1 */
#define T_HUNT_B		0x08070605u			/* r2 */
#define T_HUNT_C		0x01020304u			/* r3 */
#define T_HUNT_LOCK_N		3u
#define T_HUNT_QUAD_TASKS	4u
#define T_HUNT_QUAD_SERIAL	7u
#define T_HUNT_CODE_OFF		0x1000u		/* past edm_setup's program */
#define T_HUNT_SLOT_BYTES	0x80u
#define T_HUNT_SLOTS		64u

struct hunt_run {
	bool ok;
	struct sgxemu_task t;
};

/*
 * one task of @prog (low word first, nop [end] added) on @r, its registers from @t; each at
 * its own address, since the model keeps a word's decode by its address
 */
static bool hunt_task(struct rig *r, struct sgxemu_task *t, const uint32_t *prog, unsigned int n)
{
	static unsigned int slot;
	uint32_t va = T_CODE_VA + T_HUNT_CODE_OFF + T_HUNT_SLOT_BYTES * (slot++ % T_HUNT_SLOTS);

	put_prog(r->mem, va, prog, n);
	testmem_w32(r->mem, va + 4 * n, T_NOP_END_LO);
	testmem_w32(r->mem, va + 4 * n + 4, T_NOP_END_HI);
	t->code_base = T_CODE_VA;
	t->pc = va;
	sgxemu_clear_error(r->e);
	return sgxemu_usse_run(r->e, t, T_HUNT_BUDGET) && !t->failed && !r->e->err[0];
}

static void hunt_open(struct rig *r)
{
	static const uint32_t none[] = { T_NOP_END_LO, T_NOP_END_HI };

	rig_open(r, "a31-mp2");
	edm_setup(r, none, sizeof(none) / sizeof(none[0]));
}

static void hunt_text(void)
{
	static const struct { uint32_t lo, hi; const char *want; } w[] = {
		{ 0x00000030u, 0xfd200000u, "lock #3" },
		{ 0x00000031u, 0xfd200000u, "release #3" },
		{ 0xa0254180u, 0xe8230020u, "ld.a.b r1, r21, #3 [moe]" },
		{ 0xa0254080u, 0xe8030010u, "ld.a.w r1, r21, #1" },
		{ 0xa0254400u, 0xe8230030u, "ld.a.q r1, r21, #8 [moe]" },
		{ 0x80054092u, 0xf0220020u, "st.a.b r21, #1, r18 [moe]" },
		{ 0x00000002u, 0xf8100000u, "smoa #0, #0, #0, #2" },
		{ 0x00000000u, 0xfb100020u, "smbo #2, #0, #0, #0" },
		{ 0x00000002u, 0xfc100000u, "imo #0, #0, #0, #2" },
		{ 0x00000002u, 0xf9100000u, "smr #0, #0, #0, #2" },
		{ 0x00c04103u, 0x98000000u, "ima8 r6, r1, r2, r3" },
		{ 0x00c00082u, 0xb0000000u, "adif r6, r1, r2" },
		{ 0x00c0c082u, 0xb0000040u, "adifsum r6, r3, r1, r2" },
		{ 0x20c00080u, 0x70011000u, "rlp r6, r1, p0 [rpt=2]" },
		{ 0x100c0080u, 0x20807148u,
		  "fdual.mul.rcp r0, r0 [ai=0 asw=5 bi=0 bsw=2 sd=1 smask=1 route=0]" },
		{ 0x100c0080u, 0x20c07148u, "unknown 0x100c0080, 0x20c07148" },
	};
	char line[T_TEXT_BYTES];

	for (unsigned int i = 0; i < sizeof(w) / sizeof(w[0]); i++) {
		sgxemu_usse2_format(w[i].lo, w[i].hi, line, sizeof(line));
		CHECK(!strncmp(line, w[i].want, strlen(w[i].want)), "%08x %08x: \"%s\", want \"%s\"",
		      w[i].lo, w[i].hi, line, w[i].want);
	}
}

/* The eight locks: a lock waits, is not recursive, outlives its task and the soft reset. */
static void test_hunt_locks(void)
{
	static const uint32_t pair[] = {
		T_LOCK_LO(T_HUNT_LOCK_N), T_LOCK_HI, T_RELEASE_LO(T_HUNT_LOCK_N), T_LOCK_HI,
		T_LOCK_LO(T_HUNT_LOCK_N), T_LOCK_HI, T_RELEASE_LO(T_HUNT_LOCK_N), T_LOCK_HI,
		T_RELEASE_LO(0), T_LOCK_HI,	/* a free lock's release goes on */
	};
	static const uint32_t twice[] = { T_LOCK_LO(7), T_LOCK_HI, T_LOCK_LO(7), T_LOCK_HI };
	static const uint32_t take[] = { T_LOCK_LO(T_HUNT_LOCK_N), T_LOCK_HI };
	static const uint32_t give[] = { T_RELEASE_LO(T_HUNT_LOCK_N), T_LOCK_HI };
	struct sgxemu_quad q;
	struct sgxemu_task t;
	struct rig r;

	hunt_text();
	hunt_open(&r);
	memset(&t, 0, sizeof(t));
	CHECK(hunt_task(&r, &t, pair, sizeof(pair) / 4), "lock, release, lock, release: %s", r.e->err);
	CHECK_EQ(r.e->locks_held, 0u, "every lock free after");
	memset(&t, 0, sizeof(t));
	CHECK(!hunt_task(&r, &t, twice, sizeof(twice) / 4), "lock #7 twice waits");
	CHECK(strstr(r.e->err, "lock") != NULL, "the lock's error: \"%s\"", r.e->err);
	sgxemu_power_on(r.e);
	edm_setup(&r, take, 0);
	/* a task ends holding lock 3: the next one waits, through the soft reset too */
	memset(&t, 0, sizeof(t));
	CHECK(hunt_task(&r, &t, take, sizeof(take) / 4), "the first lock #3: %s", r.e->err);
	memset(&t, 0, sizeof(t));
	CHECK(!hunt_task(&r, &t, take, sizeof(take) / 4), "a second task's lock #3 waits");
	CHECK(strstr(r.e->err, "lock") != NULL, "waits at the lock: \"%s\"", r.e->err);
	sgxemu_write(r.e, SGX544_CR_MASTER_SOFT_RESET, T_RESET_PULSE_RAW);
	sgxemu_write(r.e, SGX544_CR_MASTER_SOFT_RESET, 0);
	edm_setup(&r, take, 0);
	memset(&t, 0, sizeof(t));
	CHECK(!hunt_task(&r, &t, take, sizeof(take) / 4), "after the soft reset, still held");
	CHECK(strstr(r.e->err, "lock") != NULL, "waits at the lock: \"%s\"", r.e->err);
	/* any task's release frees it */
	memset(&t, 0, sizeof(t));
	CHECK(hunt_task(&r, &t, give, sizeof(give) / 4), "release #3: %s", r.e->err);
	memset(&t, 0, sizeof(t));
	CHECK(hunt_task(&r, &t, take, sizeof(take) / 4), "lock #3 after the release: %s", r.e->err);
	/* the power-up frees it */
	sgxemu_power_on(r.e);
	edm_setup(&r, take, 0);
	CHECK_EQ(r.e->locks_held, 0u, "the power-up frees every lock");
	/* a pixel quad's four instances share one lock; another quad's task waits */
	memset(&q, 0, sizeof(q));
	q.serial = T_HUNT_QUAD_SERIAL;
	for (unsigned int k = 0; k < T_HUNT_QUAD_TASKS; k++) {
		memset(&t, 0, sizeof(t));
		t.quad = &q;
		t.quad_idx = k;
		CHECK(hunt_task(&r, &t, take, sizeof(take) / 4), "quad instance %u's lock: %s", k,
		      r.e->err);
	}
	memset(&t, 0, sizeof(t));
	t.quad = &q;
	t.quad_idx = 0;
	CHECK(!hunt_task(&r, &t, take, sizeof(take) / 4), "an instance's second lock waits");
	CHECK(strstr(r.e->err, "lock") != NULL, "waits at the lock: \"%s\"", r.e->err);
	q.serial++;
	memset(&t, 0, sizeof(t));
	t.quad = &q;
	CHECK(!hunt_task(&r, &t, take, sizeof(take) / 4), "another quad's lock waits");
	CHECK(strstr(r.e->err, "lock") != NULL, "waits at the lock: \"%s\"", r.e->err);
	rig_close(&r);
}

/* byte and halfword ld/st: [moe] counts units of the size, without it one unit further */
static void test_hunt_subword(void)
{
	static const struct { uint32_t lo, hi, want; } lds[] = {
		{ 0xa0254180u, 0xe8230020u, 0x84u },	/* ld.a.b r1, r21, #3 [moe] */
		{ 0xa0254180u, 0xe8030020u, 0x85u },	/* ld.a.b r1, r21, #3 */
		{ 0xa0254080u, 0xe8230010u, 0x8483u },	/* ld.a.w r1, r21, #1 [moe] */
		{ 0xa0254080u, 0xe8030010u, 0x8685u },	/* ld.a.w r1, r21, #1 */
	};
	static const struct { uint32_t lo, hi, want0, want1; } sts[] = {
		{ 0x80054092u, 0xf0220020u, 0x84835581u, T_HUNT_MEM1 },	/* st.a.b r21, #1, r18 [moe] */
		{ 0x80054192u, 0xf0220010u, T_HUNT_MEM0, 0x55558685u },	/* st.a.w r21, #3, r18 [moe] */
	};
	struct sgxemu_task t;
	struct rig r;

	hunt_open(&r);
	for (unsigned int i = 0; i < sizeof(lds) / sizeof(lds[0]); i++) {
		const uint32_t prog[] = { lds[i].lo, lds[i].hi, 0, 0xf9200000u };	/* ld; wdf */

		testmem_w32(r.mem, T_PROBE_VA, T_HUNT_MEM0);
		testmem_w32(r.mem, T_PROBE_VA + 4, T_HUNT_MEM1);
		memset(&t, 0, sizeof(t));
		t.r[T_HUNT_BASE_REG] = T_PROBE_VA;
		t.r[1] = 0xdeadbeefu;
		CHECK(hunt_task(&r, &t, prog, sizeof(prog) / 4), "ld %u: %s", i, r.e->err);
		CHECK_EQ(t.r[1], lds[i].want, "a sub-word load, zero-extended");
	}
	for (unsigned int i = 0; i < sizeof(sts) / sizeof(sts[0]); i++) {
		const uint32_t prog[] = { sts[i].lo, sts[i].hi };

		testmem_w32(r.mem, T_PROBE_VA, T_HUNT_MEM0);
		testmem_w32(r.mem, T_PROBE_VA + 4, T_HUNT_MEM1);
		memset(&t, 0, sizeof(t));
		t.r[T_HUNT_BASE_REG] = T_PROBE_VA;
		t.r[T_HUNT_DATA_REG] = 0x55555555u;
		CHECK(hunt_task(&r, &t, prog, sizeof(prog) / 4), "st %u: %s", i, r.e->err);
		CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA), sts[i].want0, "a partial store: word 0");
		CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA + 4), sts[i].want1, "a partial store: word 1");
	}
	rig_close(&r);
}

/* ld.a.q: two dwords into d and d + 1, the offset in bytes, without [moe] eight bytes further */
#define T_PAIR_WORDS		6u
#define T_PAIR_PATTERN		0x11110000u
static void test_hunt_pair(void)
{
	static const struct { uint32_t lo, hi; unsigned int first; } lds[] = {
		{ 0xa0254400u, 0xe8230030u, 2 },	/* ld.a.q r1, r21, #8 [moe]: +8, +12 */
		{ 0xa0254400u, 0xe8030030u, 4 },	/* ld.a.q r1, r21, #8: +16, +20 */
		{ 0xa0254000u, 0xe8230030u, 0 },	/* ld.a.q r1, r21, #0 [moe]: +0, +4 */
	};
	struct sgxemu_task t;
	struct rig r;

	hunt_open(&r);
	for (unsigned int i = 0; i < sizeof(lds) / sizeof(lds[0]); i++) {
		const uint32_t prog[] = { lds[i].lo, lds[i].hi, 0, 0xf9200000u };	/* ld; wdf */

		for (unsigned int k = 0; k < T_PAIR_WORDS; k++)
			testmem_w32(r.mem, T_PROBE_VA + 4 * k, T_PAIR_PATTERN + k);
		memset(&t, 0, sizeof(t));
		t.r[T_HUNT_BASE_REG] = T_PROBE_VA;
		t.r[1] = t.r[2] = t.r[3] = 0xdeadbeefu;
		CHECK(hunt_task(&r, &t, prog, sizeof(prog) / 4), "ld.a.q %u: %s", i, r.e->err);
		CHECK_EQ(t.r[1], T_PAIR_PATTERN + lds[i].first, "a pair load: d");
		CHECK_EQ(t.r[2], T_PAIR_PATTERN + lds[i].first + 1, "a pair load: d + 1");
		CHECK_EQ(t.r[3], 0xdeadbeefu, "a pair load: d + 2 untouched");
	}
	rig_close(&r);
}

/* the MOE's operand offsets: smoa / smbo set them, imo adds, smr changed nothing */
static void test_hunt_moe(void)
{
	/* st.a.d r21, #0, r4 [moe] and ld.a.d r4, r21, #0 [moe] */
	const uint32_t st_lo = 0x80054004u, st_hi = 0xf0220000u;
	const uint32_t ld_lo = 0xa0854000u, ld_hi = 0xe8230000u;
	static const struct { uint32_t lo, hi; unsigned int times; bool load; unsigned int reg; } c[] = {
		{ 0x00000002u, 0xf8100000u, 1, false, 6 },	/* smoa v3 2: the data r6 */
		{ 0x00000002u, 0xfb100000u, 1, false, 6 },	/* smbo v3 2: the data r6 */
		{ 0x00000000u, 0xfb100020u, 1, true, 6 },	/* smbo v0 2: the load's r6 */
		{ 0x00000002u, 0xfc100000u, 2, false, 8 },	/* imo v3 2, twice: r8 */
		{ 0x00000002u, 0xf9100000u, 1, false, 4 },	/* smr: no effect */
	};
	struct sgxemu_task t;
	struct rig r;

	hunt_open(&r);
	for (unsigned int i = 0; i < sizeof(c) / sizeof(c[0]); i++) {
		uint32_t prog[12];
		unsigned int n = 0;

		for (unsigned int k = 0; k < c[i].times; k++) {
			prog[n++] = c[i].lo;
			prog[n++] = c[i].hi;
		}
		if (c[i].load) {
			prog[n++] = ld_lo;
			prog[n++] = ld_hi;
			prog[n++] = 0;
			prog[n++] = 0xf9200000u;	/* wdf */
		} else {
			prog[n++] = st_lo;
			prog[n++] = st_hi;
		}
		testmem_w32(r.mem, T_PROBE_VA, T_HUNT_MEM0);
		memset(&t, 0, sizeof(t));
		t.r[T_HUNT_BASE_REG] = T_PROBE_VA;
		for (unsigned int k = 4; k <= 8; k += 2)
			t.r[k] = 0x100u + k;
		CHECK(hunt_task(&r, &t, prog, n), "moe case %u: %s", i, r.e->err);
		if (c[i].load) {
			CHECK_EQ(t.r[c[i].reg], T_HUNT_MEM0, "the load's moved destination");
			CHECK_EQ(t.r[4], 0x104u, "r4 kept");
		} else {
			CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA), 0x100u + c[i].reg, "the store's data");
		}
	}
	/* imo's offset on a limm's destination: limm r4, #9 writes r6 */
	{
		const uint32_t prog[] = { 0x00000000u, 0xfc100020u, 0x00800009u, 0xfc200000u };

		memset(&t, 0, sizeof(t));
		CHECK(hunt_task(&r, &t, prog, sizeof(prog) / 4), "imo then limm: %s", r.e->err);
		CHECK_EQ(t.r[6], 9u, "limm r4 under imo #2 wrote r6");
		CHECK_EQ(t.r[4], 0u, "r4 not written");
	}
	rig_close(&r);
}

/* ima8, adif, adifsum and rlp on the hardware's inputs */
static void test_hunt_byteops(void)
{
	static const struct { uint32_t lo, hi; unsigned int reg; uint32_t want; } c[] = {
		{ 0x00c04103u, 0x98000000u, 6, 0x483e3224u },	/* ima8 r6, r1, r2, r3 */
		{ 0x00c00082u, 0xb0000000u, 6, 0x38291a0bu },	/* adif r6, r1, r2 */
		{ 0x00c0c082u, 0xb0000040u, 6, 906u },		/* adifsum r6, r3, r1, r2 */
		{ 0x20c00080u, 0x70011000u, 6, 0x80604020u },	/* rlp r6, r1, p0 [rpt=2] */
		{ 0x20c00080u, 0x70011000u, 7, 0x100e0c0au },
	};
	struct sgxemu_task t;
	struct rig r;

	hunt_open(&r);
	for (unsigned int i = 0; i < sizeof(c) / sizeof(c[0]); i++) {
		const uint32_t prog[] = { c[i].lo, c[i].hi };

		memset(&t, 0, sizeof(t));
		t.r[1] = T_HUNT_A;
		t.r[2] = T_HUNT_B;
		t.r[3] = T_HUNT_C;
		CHECK(hunt_task(&r, &t, prog, sizeof(prog) / 4), "byte op %u: %s", i, r.e->err);
		CHECK_EQ(t.r[c[i].reg], c[i].want, "the byte op's result");
	}
	rig_close(&r);
}

/* group 5 and op0x98 stop the task; other visibility ops are no-ops, [end] on one stops */
static void test_hunt_stops(void)
{
	static const struct { uint32_t lo, hi; bool ok; } c[] = {
		{ 0x00000000u, 0xf8500000u, false },	/* special group 5 */
		{ 0x00000000u, 0xf8080200u, false },	/* op0x98 */
		{ 0x00000000u, 0xf8300000u | 2u << 24, true },	/* visibility op 2 */
	};
	struct sgxemu_task t;
	struct rig r;
	char line[T_TEXT_BYTES];

	hunt_open(&r);
	for (unsigned int i = 0; i < sizeof(c) / sizeof(c[0]); i++) {
		const uint32_t prog[] = { c[i].lo, c[i].hi };

		sgxemu_usse2_format(c[i].lo, c[i].hi, line, sizeof(line));
		memset(&t, 0, sizeof(t));
		CHECK(hunt_task(&r, &t, prog, sizeof(prog) / 4) == c[i].ok, "%s: ok want %d (%s)", line,
		      c[i].ok, r.e->err);
	}
	rig_close(&r);
}

/*
 * The SGX545's instructions in a pixel quad's four tasks, on the interpreter, the code cache
 * and the native code (SGXEMU_JIT 0, 1, 2; the last two with SGXEMU_JIT_CHECK, which runs
 * each private stretch again in lock step and aborts on a difference): the tasks, the locks,
 * the memory, the counters and the error must come out the same in each mode. Their
 * registers and predicates are random, a seed each run.
 */
#define T_JQ_CODE_OFF		0x2000u		/* past the other hunt programs */
#define T_JQ_PROG_BYTES		0x200u
#define T_JQ_PROG_WORDS		40u
#define T_JQ_SEEDS		24u
#define T_JQ_BUDGET		64u
#define T_JQ_MODES		3u
#define T_JQ_MEM_BYTES		0x100u		/* the ld/st's memory, at T_PROBE_VA */
#define T_JQ_TASK_STRIDE	0x10u		/* each task's r21: T_PROBE_VA + this * k */
#define T_JQ_SMALL_BYTES_MASK	0x0f0f0f0fu	/* an ima8 that doesn't pass 255 */
#define T_JQ_BIG_ONE_IN		4u		/* a quarter of the tasks' bytes full */
#define T_JQ_D(n)		((uint32_t)(n) << 21)	/* the byte classes' destination (l21-27) */
#define T_JQ_ADIF_LO		0x00c00082u		/* adif r6, r1, r2 */
#define T_JQ_ADIF_HI		0xb0000000u
#define T_JQ_ADIFSUM_LO		0x00c0c082u		/* adifsum r6, r3, r1, r2 */
#define T_JQ_ADIFSUM_HI		0xb0000040u
#define T_JQ_IMA8_LO		0x00c04103u		/* ima8 r6, r1, r2, r3 */
#define T_JQ_IMA8_HI		0x98000000u
#define T_JQ_RLP_LO		0x20c00080u		/* rlp r6, r1, p0 [rpt=2] */
#define T_JQ_RLP_HI		0x70011000u
#define T_JQ_SMBO_V0_2_HI	0xfb100020u		/* smbo #2, #0, #0, #0 (lo 0) */
#define T_JQ_SMBO_ZERO_HI	0xfb100000u		/* smbo #0, #0, #0, #0: none set */
#define T_JQ_IMO_V3_2_LO	0x00000002u		/* imo #0, #0, #0, #2 */
#define T_JQ_IMO_HI		0xfc100000u
#define T_JQ_SMOA_V3_2_LO	0x00000002u		/* smoa #0, #0, #0, #2 */
#define T_JQ_SMOA_HI		0xf8100000u
#define T_JQ_LDB_MOE_LO		0xa0254180u		/* ld.a.b r1, r21, #3 [moe] */
#define T_JQ_LDB_MOE_HI		0xe8230020u
#define T_JQ_LDW_LO		0xa0254080u		/* ld.a.w r1, r21, #1 */
#define T_JQ_LDW_HI		0xe8030010u
#define T_JQ_STB_MOE_LO		0x80054092u		/* st.a.b r21, #1, r18 [moe] */
#define T_JQ_STB_MOE_HI		0xf0220020u
#define T_JQ_STW_MOE_LO		0x80054192u		/* st.a.w r21, #3, r18 [moe] */
#define T_JQ_STW_MOE_HI		0xf0220010u
#define T_JQ_WDF_HI		0xf9200000u		/* wdf (lo 0) */
#define T_JQ_DEPTHF_LO		0xf0004184u		/* depthf pa1, sa3, sa4 */
#define T_JQ_DEPTHF_HI		0xfb300004u
#define T_JQ_DEPTHF_P1_END_HI	0xfb340404u		/* (p1) depthf pa1, sa3, sa4 [end] */
#define T_JQ_PHASE1_WORD	7u			/* the depthf program's phase 1 */
#define T_JQ_LOCK_A		1u
#define T_JQ_LOCK_B		2u
#define T_JQ_BASE_REG		21u
#define T_JQ_DATA_REG		18u
#define T_JQ_FSUB_REG		2u		/* test.fsub.ge p1, r0, r2 */
#define T_JQ_SRC_FIRST		1u		/* r1-r3: the byte classes' sources */
#define T_JQ_SRC_LAST		3u
#define T_JQ_PREDS		4u
#define T_JQ_QUAD_X_MASK	1u
#define T_JQ_QUAD_Y_SHIFT	1
#define T_JQ_BYTE_PROGRAM	0u
#define T_JQ_MOE_PROGRAM	1u
#define T_JQ_MOE_STOP_PROGRAM	2u
#define T_JQ_LOCK_PROGRAM	3u		/* run as T_JQ_LOCK_QUADS quads */
#define T_JQ_LOCK_QUADS		2u
#define T_JQ_DEPTHF_PROGRAM	4u
#define T_JQ_FDUAL_PROGRAM	5u
/* fdual (class 0x04) words, on random r0-r3 and i0-i3 */
#define T_JQ_FDUAL_MUL_LO	0x104c0381u	/* fdual.mul.rcp r4, r1 [... sd=1 smask=7] */
#define T_JQ_FDUAL_MUL_HI	0x20807148u
#define T_JQ_FDUAL_DP3_LO	0x10c40482u	/* fdual.dp3.rsq r6, r2 [ai=1 ...]: i1 as just written */
#define T_JQ_FDUAL_DP3_HI	0x20806148u
#define T_JQ_FDUAL_MAD_LO	0x10e20083u	/* fdual.mad.mov r7, r3 [... route=2] */
#define T_JQ_FDUAL_MAD_HI	0x20805948u
#define T_JQ_FDUAL_SUB_LO	0x110c0081u	/* fdual.sub.rcp r8, -r1 [... neg] */
#define T_JQ_FDUAL_SUB_HI	0x2480f948u
#define T_JQ_FDUAL_SAME_LO	0x00ac0102u	/* fdual.mul.rcp r10, r2 [sd=0 smask=2]: reads i0.y first */
#define T_JQ_FDUAL_SAME_HI	0x20807148u
#define T_JQ_F16_PROGRAM	6u
#define T_JQ_F16_MUL_LO		0x00840040u	/* fmul16 r4, r0.xyzw, r2.xyzw */
#define T_JQ_F16_MUL_HI		0x10a44784u
#define T_JQ_F16_ADD_LO		0x00f01002u	/* fadd16 r6.xyw, |r4.yzxz|, r0.x0h1 */
#define T_JQ_F16_ADD_HI		0x10c4c59cu
#define T_JQ_F16_MASK_LO	0x00a98083u	/* fmul16 r4.yz, -r6.xxxx, |r4.wzyx| */
#define T_JQ_F16_MASK_HI	0x10800360u
#define T_JQ_F16_INSNS		(4u * SGXEMU_QUAD_TASKS)	/* three words and the nop [end] */
#define T_JQ_PCK_PROGRAM	7u
#define T_JQ_PCK_END_LO		0x001d8002u	/* pck o0, r0.xyzw, r2 [end] */
#define T_JQ_PCK_END_HI		0x40840c3du
#define T_JQ_PCK_MARK		0x7e7e0000u	/* o0 before the pack, and after it if it did not end */
#define T_JQ_PCK_R0		T_F32_ONE	/* 1.0, -1.0, 0.25, 1.0 */
#define T_JQ_PCK_R1		T_F32_MINUS_ONE
#define T_JQ_PCK_R2		T_F32_QUARTER
#define T_JQ_PCK_R3		T_F32_ONE
#define T_JQ_PCK_O0		0xff4000ffu	/* packed */
#define T_JQ_PCK_INSNS		(6u * SGXEMU_QUAD_TASKS)	/* five limm and the pack */
#define T_JQ_FDUAL_SRC_LAST	3u		/* r0-r3 random floats */
#define T_JQ_FDUAL_INSNS	(8u * SGXEMU_QUAD_TASKS)	/* seven words and the nop [end] */
#define T_JQ_SEED_MUL		0x9e3779b9u
#define T_JQ_XS_A		13		/* jq_rand()'s xorshift32 */
#define T_JQ_XS_B		17
#define T_JQ_XS_C		5

/* the code at T_JQ_CODE_OFF of each program, nop [end] after its last word */
static unsigned int jq_program(unsigned int which, uint32_t *w)
{
	uint32_t phase1 = T_JQ_CODE_OFF / T_INSN_BYTES + T_JQ_PHASE1_WORD;
	unsigned int n = 0;

#define JQ(lo, hi) do { w[n++] = (lo); w[n++] = (hi); } while (0)
	switch (which) {
	case T_JQ_BYTE_PROGRAM:	/* the byte classes and a release, among limm */
		JQ(T_JQ_ADIF_LO, T_JQ_ADIF_HI);
		JQ(T_JQ_ADIFSUM_LO + T_JQ_D(1), T_JQ_ADIFSUM_HI);
		JQ(T_LIMMX_LO(9, 0x1234u), T_LIMMX_HI(T_LIMMX_BANK_VAL_R, 0x1234u));
		JQ(T_RELEASE_LO(T_JQ_LOCK_B), T_LOCK_HI);
		JQ(T_JQ_IMA8_LO + T_JQ_D(2), T_JQ_IMA8_HI);
		JQ(T_JQ_ADIF_LO + T_JQ_D(4), T_JQ_ADIF_HI);
		JQ(T_JQ_RLP_LO + T_JQ_D(5), T_JQ_RLP_HI);
		JQ(T_LIMMX_LO(10, 0x55u), T_LIMMX_HI(T_LIMMX_BANK_VAL_R, 0x55u));
		break;
	case T_JQ_MOE_PROGRAM:	/* the MOE's offsets on limm and ld/st, then cleared */
		JQ(0, T_JQ_SMBO_V0_2_HI);
		JQ(T_LIMMX_LO(4, 9u), T_LIMMX_HI(T_LIMMX_BANK_VAL_R, 9u));
		JQ(T_JQ_LDB_MOE_LO, T_JQ_LDB_MOE_HI);
		JQ(0, T_JQ_WDF_HI);
		JQ(T_JQ_IMO_V3_2_LO, T_JQ_IMO_HI);
		JQ(T_JQ_STB_MOE_LO, T_JQ_STB_MOE_HI);
		JQ(T_LIMMX_LO(5, 0x77u), T_LIMMX_HI(T_LIMMX_BANK_VAL_R, 0x77u));
		JQ(T_JQ_SMOA_V3_2_LO, T_JQ_SMOA_HI);
		JQ(T_JQ_STW_MOE_LO, T_JQ_STW_MOE_HI);
		JQ(0, T_JQ_SMBO_ZERO_HI);
		JQ(T_JQ_ADIF_LO + T_JQ_D(8), T_JQ_ADIF_HI);
		JQ(T_JQ_LDW_LO, T_JQ_LDW_HI);
		JQ(0, T_JQ_WDF_HI);
		JQ(T_LIMMX_LO(4, 7u), T_LIMMX_HI(T_LIMMX_BANK_VAL_R, 7u));
		break;
	case T_JQ_MOE_STOP_PROGRAM:	/* an offset left set: the adif after it stops each task */
		JQ(T_JQ_IMO_V3_2_LO, T_JQ_IMO_HI);
		JQ(T_LIMMX_LO(4, 9u), T_LIMMX_HI(T_LIMMX_BANK_VAL_R, 9u));
		JQ(T_JQ_ADIF_LO, T_JQ_ADIF_HI);
		break;
	case T_JQ_LOCK_PROGRAM:	/* locks: taken and released by the quad, one left held at the end */
		JQ(T_LOCK_LO(T_JQ_LOCK_A), T_LOCK_HI);
		JQ(T_JQ_ADIF_LO, T_JQ_ADIF_HI);
		JQ(T_LIMMX_LO(9, 3u), T_LIMMX_HI(T_LIMMX_BANK_VAL_R, 3u));
		JQ(T_RELEASE_LO(T_JQ_LOCK_A), T_LOCK_HI);
		JQ(T_LOCK_LO(T_JQ_LOCK_A), T_LOCK_HI);
		JQ(T_RELEASE_LO(T_JQ_LOCK_A), T_LOCK_HI);
		JQ(T_LOCK_LO(T_JQ_LOCK_B), T_LOCK_HI);
		JQ(T_JQ_ADIF_LO + T_JQ_D(1), T_JQ_ADIF_HI);
		break;
	case T_JQ_FDUAL_PROGRAM:	/* fdual words, each reading what the one before wrote */
		JQ(T_JQ_FDUAL_MUL_LO, T_JQ_FDUAL_MUL_HI);
		JQ(T_JQ_FDUAL_DP3_LO, T_JQ_FDUAL_DP3_HI);
		JQ(T_LIMMX_LO(9, 0x1234u), T_LIMMX_HI(T_LIMMX_BANK_VAL_R, 0x1234u));
		JQ(T_JQ_FDUAL_MAD_LO, T_JQ_FDUAL_MAD_HI);
		JQ(T_JQ_FDUAL_SUB_LO, T_JQ_FDUAL_SUB_HI);
		JQ(T_JQ_FDUAL_SAME_LO, T_JQ_FDUAL_SAME_HI);
		JQ(T_JQ_FDUAL_MUL_LO, T_JQ_FDUAL_MUL_HI);
		break;
	case T_JQ_F16_PROGRAM:	/* class 0x02 words, each reading what the one before wrote */
		JQ(T_JQ_F16_MUL_LO, T_JQ_F16_MUL_HI);
		JQ(T_JQ_F16_ADD_LO, T_JQ_F16_ADD_HI);
		JQ(T_JQ_F16_MASK_LO, T_JQ_F16_MASK_HI);
		break;
	case T_JQ_PCK_PROGRAM:	/* the pack's h18: o0 is written, and nothing after it runs */
		JQ(T_LIMMX_LO(0, T_JQ_PCK_R0), T_LIMMX_HI(T_LIMMX_BANK_VAL_R, T_JQ_PCK_R0));
		JQ(T_LIMMX_LO(1, T_JQ_PCK_R1), T_LIMMX_HI(T_LIMMX_BANK_VAL_R, T_JQ_PCK_R1));
		JQ(T_LIMMX_LO(2, T_JQ_PCK_R2), T_LIMMX_HI(T_LIMMX_BANK_VAL_R, T_JQ_PCK_R2));
		JQ(T_LIMMX_LO(3, T_JQ_PCK_R3), T_LIMMX_HI(T_LIMMX_BANK_VAL_R, T_JQ_PCK_R3));
		JQ(T_LIMMX_LO(0, T_JQ_PCK_MARK), T_LIMMX_HI(T_LIMMX_BANK_VAL_O, T_JQ_PCK_MARK));
		JQ(T_JQ_PCK_END_LO, T_JQ_PCK_END_HI);
		JQ(T_LIMMX_LO(0, T_JQ_PCK_MARK), T_LIMMX_HI(T_LIMMX_BANK_VAL_O, T_JQ_PCK_MARK));
		break;
	default:	/* depthf, plain and then (p1) [end] into phase 1 */
		JQ(T_PHAS0_LO(phase1), T_PHAS0_HI);
		JQ(T_LIMMX_LO(T_DEPTHF_PA, T_F32_QUARTER), T_LIMMX_HI(T_LIMMX_BANK_VAL_PA, T_F32_QUARTER));
		JQ(T_JQ_DEPTHF_LO, T_JQ_DEPTHF_HI);
		JQ(T_LIMMX_LO(12, 0x123u), T_LIMMX_HI(T_LIMMX_BANK_VAL_R, 0x123u));
		JQ(T_TEST_FSUB_GE_LO, T_TEST_FSUB_GE_HI);
		JQ(T_JQ_DEPTHF_LO, T_JQ_DEPTHF_P1_END_HI);
		JQ(T_NOP_END_LO, T_NOP_END_HI);
		JQ(T_LIMMX_LO(13, 0x77u), T_LIMMX_HI(T_LIMMX_BANK_VAL_R, 0x77u));	/* phase 1 */
		break;
	}
#undef JQ
	w[n++] = T_NOP_END_LO;
	w[n++] = T_NOP_END_HI;
	return n;
}
#define T_JQ_PROGRAMS		8u

struct jq_out {
	struct sgxemu_task t[SGXEMU_QUAD_TASKS];
	uint32_t locks_held, lock_tasks[SGXEMU_LOCKS];
	uint8_t mem[T_JQ_MEM_BYTES];
	uint64_t insns;
	char err[SGXEMU_LOG_BYTES];
};

static uint32_t jq_rand(uint32_t *x)
{
	*x ^= *x << T_JQ_XS_A;
	*x ^= *x >> T_JQ_XS_B;
	*x ^= *x << T_JQ_XS_C;
	return *x;
}

/* @quads quads of program @which on a new rig in SGXEMU_JIT mode @mode, from @seed, into @o */
static void jq_run(const char *mode, unsigned int which, unsigned int quads, uint32_t seed,
		   struct jq_out *o)
{
	static struct sgxemu_task t[SGXEMU_QUAD_TASKS];
	static struct sgxemu_pixel pix[SGXEMU_QUAD_TASKS];
	static struct sgxemu_tile tile;
	static struct sgxemu_quad q;
	uint32_t prog[T_JQ_PROG_WORDS], x = seed;
	unsigned int n = jq_program(which, prog);
	struct rig r;

	setenv("SGXEMU_JIT", mode, 1);
	hunt_open(&r);
	sgxemu_write(r.e, SGX_CR_BIF_3D_REQ_BASE, 0);
	put_prog(r.mem, T_CODE_VA + T_JQ_CODE_OFF, prog, n);
	for (unsigned int i = 0; i < T_JQ_MEM_BYTES; i += 4)
		testmem_w32(r.mem, T_PROBE_VA + i, jq_rand(&x));
	for (unsigned int qi = 0; qi < quads; qi++) {
		bool running[SGXEMU_QUAD_TASKS];
		unsigned int live = SGXEMU_QUAD_TASKS;
		uint64_t budget = (uint64_t)T_JQ_BUDGET * SGXEMU_QUAD_TASKS;

		memset(&q, 0, sizeof(q));
		q.serial = ++r.e->quad_serial;
		for (unsigned int k = 0; k < SGXEMU_QUAD_TASKS; k++) {
			uint32_t mask = jq_rand(&x) % T_JQ_BIG_ONE_IN ? T_JQ_SMALL_BYTES_MASK : ~0u;

			memset(&t[k], 0, sizeof(t[k]));
			for (unsigned int i = 0; i < SGXEMU_USSE_OUTPUTS; i++)
				t[k].o[i] = jq_rand(&x);
			for (unsigned int i = T_JQ_SRC_FIRST; i <= T_JQ_SRC_LAST; i++)
				t[k].r[i] = jq_rand(&x) & mask;
			if (which == T_JQ_DEPTHF_PROGRAM)
				t[k].r[T_JQ_FSUB_REG] = jq_rand(&x) & 1 ? T_F32_ONE : T_F32_MINUS_ONE;
			if (which == T_JQ_FDUAL_PROGRAM || which == T_JQ_F16_PROGRAM) {
				for (unsigned int i = 0; i <= T_JQ_FDUAL_SRC_LAST; i++)
					t[k].r[i] = f32_bits((float)(int32_t)jq_rand(&x) /
							     (float)(jq_rand(&x) | 1u));
				for (unsigned int i = 0; i < SGXEMU_USSE_IREGS; i++)
					for (unsigned int l = 0; l < SGXEMU_USSE_IREG_LANES; l++)
						t[k].iv[i][l] = f32_bits((float)(int32_t)jq_rand(&x) /
									 (float)(jq_rand(&x) | 1u));
			}
			t[k].r[T_JQ_BASE_REG] = T_PROBE_VA + T_JQ_TASK_STRIDE * k;
			t[k].r[T_JQ_DATA_REG] = jq_rand(&x);
			for (unsigned int i = 0; i < T_JQ_PREDS; i++)
				t[k].p[i] = jq_rand(&x) & 1;
			pix[k] = (struct sgxemu_pixel){ .tile = &tile, .px = (int)(k & T_JQ_QUAD_X_MASK),
							.py = (int)(k >> T_JQ_QUAD_Y_SHIFT) };
			t[k].pix = &pix[k];
			t[k].core = 0;
			t[k].code_base = T_CODE_VA;
			t[k].pc = T_CODE_VA + T_JQ_CODE_OFF;
			t[k].quad = &q;
			t[k].quad_idx = k;
			q.t[k] = &t[k];
			running[k] = true;
		}
		sgxemu_clear_error(r.e);
		/* sgx544_3d.c shade_quad()'s loop */
		if (r.e->jit)
			sgxemu_jit_quad(r.e, q.t, running, &live, &budget);
		while (live)
			for (unsigned int k = 0; k < SGXEMU_QUAD_TASKS; k++) {
				if (!running[k])
					continue;
				if (budget) {
					budget--;
					if (sgxemu_usse_task_step(r.e, &t[k]) == SGXEMU_TASK_STEP_RUNNING)
						continue;
				}
				running[k] = false;
				live--;
			}
	}
	memcpy(o->t, t, sizeof(o->t));
	o->locks_held = r.e->locks_held;
	memcpy(o->lock_tasks, r.e->lock_tasks, sizeof(o->lock_tasks));
	memcpy(o->mem, r.mem->b + T_PROBE_VA, sizeof(o->mem));
	o->insns = r.e->stats.insns;
	memcpy(o->err, r.e->err, sizeof(o->err));
	rig_close(&r);
}

static void test_hunt_jit_quad(void)
{
	static const char *const modes[T_JQ_MODES] = { "0", "1", "2" };
	static struct jq_out out[T_JQ_MODES];
	const char *was_mode = getenv("SGXEMU_JIT"), *was_check = getenv("SGXEMU_JIT_CHECK");
	char mode[T_TEXT_BYTES] = "", check[T_TEXT_BYTES] = "";

	/* the environment as it was, for the tests after */
	if (was_mode)
		snprintf(mode, sizeof(mode), "%s", was_mode);
	if (was_check)
		snprintf(check, sizeof(check), "%s", was_check);
	setenv("SGXEMU_JIT_CHECK", "1", 1);
	for (unsigned int which = 0; which < T_JQ_PROGRAMS; which++)
		for (unsigned int seed = 1; seed <= T_JQ_SEEDS; seed++) {
			/* the lock program twice: the second quad meets the lock the first left held */
			unsigned int quads = which == T_JQ_LOCK_PROGRAM ? T_JQ_LOCK_QUADS : 1;

			for (unsigned int m = 0; m < T_JQ_MODES; m++)
				jq_run(modes[m], which, quads, seed * T_JQ_SEED_MUL, &out[m]);
			/* the fdual words all run: every task reaches its nop [end] */
			if (which == T_JQ_FDUAL_PROGRAM)
				CHECK(!out[0].err[0] && out[0].insns == T_JQ_FDUAL_INSNS,
				      "the fdual program, seed %u: \"%s\", %llu instructions", seed,
				      out[0].err, (unsigned long long)out[0].insns);
			if (which == T_JQ_F16_PROGRAM)
				CHECK(!out[0].err[0] && out[0].insns == T_JQ_F16_INSNS,
				      "the fmul16 program, seed %u: \"%s\", %llu instructions", seed,
				      out[0].err, (unsigned long long)out[0].insns);
			for (unsigned int k = 0; which == T_JQ_PCK_PROGRAM && k < SGXEMU_QUAD_TASKS; k++)
				CHECK(!out[0].err[0] && out[0].insns == T_JQ_PCK_INSNS &&
				      out[0].t[k].o[0] == T_JQ_PCK_O0,
				      "the pck [end] program, task %u: \"%s\", %llu instructions, o0 %08x", k,
				      out[0].err, (unsigned long long)out[0].insns, out[0].t[k].o[0]);
			for (unsigned int m = 1; m < T_JQ_MODES; m++) {
				for (unsigned int k = 0; k < SGXEMU_QUAD_TASKS; k++)
					CHECK(!memcmp(&out[m].t[k], &out[0].t[k], sizeof(out[0].t[k])),
					      "program %u seed %u: task %u differs on SGXEMU_JIT=%s", which,
					      seed, k, modes[m]);
				CHECK(out[m].locks_held == out[0].locks_held &&
				      !memcmp(out[m].lock_tasks, out[0].lock_tasks, sizeof(out[0].lock_tasks)),
				      "program %u seed %u: the locks differ on SGXEMU_JIT=%s", which, seed,
				      modes[m]);
				CHECK(!memcmp(out[m].mem, out[0].mem, sizeof(out[0].mem)),
				      "program %u seed %u: the memory differs on SGXEMU_JIT=%s", which, seed,
				      modes[m]);
				CHECK(out[m].insns == out[0].insns && !strcmp(out[m].err, out[0].err),
				      "program %u seed %u: the counts or error differ on SGXEMU_JIT=%s (\"%s\", \"%s\")",
				      which, seed, modes[m], out[m].err, out[0].err);
			}
		}
	if (was_check)
		setenv("SGXEMU_JIT_CHECK", check, 1);
	else
		unsetenv("SGXEMU_JIT_CHECK");
	if (was_mode)
		setenv("SGXEMU_JIT", mode, 1);
	else
		unsetenv("SGXEMU_JIT");
}

/* ---- several PBE emits in one end-of-tile task (A31, 2026-12-27) --------- */

#define T_PBE_EMIT_LO		0x03200082u	/* emit to the PBE from r0-r5 */
#define T_PBE_EMIT_HI		0xfb200000u
#define T_PBE_EMIT_END_HI	0xfb240000u	/* the same, ending the task */
#define T_PBE_R0_RGBA8		0x00010000u
#define T_PBE_R0_ROTL8		0x00310000u	/* the channel field (b20-23) 3: o0 rotated left by 8 */
#define T_PBE_R3_OTHER		0x0000ff00u	/* an r3 with bits set: still o0 */
#define T_PBE_ROTL8_BITS	8
#define T_PBE_HALF_PITCH_32PX	15u		/* r2: 32 pixels / 2 - 1 */
#define T_PBE_EXTENT_32PX	(31u | 31u << 12)
#define T_PBE_CHAIN_FLAG	BIT(31)		/* r5 b31: another emit follows */
#define T_PBE_EMPTY_R4		1u
#define T_PBE_TARGET_VA(k)	(0x00070000u + (uint32_t)(k) * 0x1000u)
#define T_PBE_TARGET_FILL	0xa5a5a5a5u
#define T_PBE_EOT_CODE_OFF	0x800u
#define T_PBE_EOT_PDS_VA	0x00068000u
#define T_PBE_PE_ROWS		1u		/* the launch program's four data words */
#define T_PBE_EMIT_WORDS	14u		/* six limm and the emit, in words */
#define T_PBE_EMITS_MAX		4u
#define T_PBE_O0(i)		(0x10203040u + (uint32_t)(i))
#define T_PBE_O1		0xff445566u
#define T_PBE_BUDGET		64u

struct pbe_emit {
	uint32_t r0, r3, r4, r5;
	int target;			/* -1: none (an empty emit) */
};

/* @n emits, the last ending the task, at @w; the words written */
static unsigned int pbe_program(uint32_t *w, const struct pbe_emit *em, unsigned int n)
{
	unsigned int at = 0;

	for (unsigned int k = 0; k < n; k++) {
		const uint32_t v[] = {
			em[k].r0, em[k].target < 0 ? 0 : T_PBE_TARGET_VA(em[k].target),
			T_PBE_HALF_PITCH_32PX, em[k].r3, em[k].r4, em[k].r5,
		};

		for (unsigned int i = 0; i < sizeof(v) / sizeof(v[0]); i++) {
			w[at++] = T_LIMMX_LO(i, v[i]);
			w[at++] = T_LIMMX_HI(T_LIMMX_BANK_VAL_R, v[i]);
		}
		w[at++] = T_PBE_EMIT_LO;
		w[at++] = k + 1 == n ? T_PBE_EMIT_END_HI : T_PBE_EMIT_HI;
	}
	return at;
}

/* The end-of-tile task alone over a tile whose o0 and o1 are set: each emit's format, always o0. */
static void test_pbe_emits_task(void)
{
	static struct sgxemu_tile tile;
	static const struct pbe_emit em[] = {
		{ T_PBE_R0_RGBA8, 0, 0, T_PBE_EXTENT_32PX | T_PBE_CHAIN_FLAG, 0 },
		{ T_PBE_R0_ROTL8, T_PBE_R3_OTHER, 0, T_PBE_EXTENT_32PX, 1 },
	};
	uint32_t prog[T_PBE_EMIT_WORDS * T_PBE_EMITS_MAX];
	struct sgxemu_pixel pix = { .tile = &tile, .px = -1, .py = -1 };
	struct sgxemu_task t;
	struct rig r;
	unsigned int n = pbe_program(prog, em, sizeof(em) / sizeof(em[0]));

	memset(&tile, 0, sizeof(tile));
	tile.px = SGXEMU_TILE_PX;	/* one sample a pixel (tile_begin()'s) */
	for (unsigned int i = 0; i < SGXEMU_TILE_PIXELS; i++) {
		tile.o[i][0] = T_PBE_O0(i);
		tile.o[i][1] = T_PBE_O1;
	}
	rig_open(&r, "a31-mp2");
	edm_setup(&r, prog, n);
	memset(&t, 0, sizeof(t));
	t.code_base = T_CODE_VA;
	t.pc = T_CODE_VA;
	t.pix = &pix;
	sgxemu_usse_run(r.e, &t, T_PBE_BUDGET);
	CHECK(!t.failed && !r.e->err[0], "two chained emits: %s", r.e->err);
	for (unsigned int i = 0; i < SGXEMU_TILE_PIXELS; i += SGXEMU_TILE_PX + 1) {
		uint32_t o0 = T_PBE_O0(i);

		CHECK_EQ(testmem_r32(r.mem, T_PBE_TARGET_VA(0) + 4 * i), o0, "emit A: o0, RGBA8");
		CHECK_EQ(testmem_r32(r.mem, T_PBE_TARGET_VA(1) + 4 * i),
			 o0 << T_PBE_ROTL8_BITS | o0 >> (32 - T_PBE_ROTL8_BITS),
			 "emit B: o0 in its own format, whatever r3");
	}
	rig_close(&r);
}

/* A transfer render of tile (0, 0) whose end-of-tile task makes @n emits: the error it reports. */
static void pbe_render(const struct pbe_emit *em, unsigned int n, const char *want_err)
{
	uint32_t prog[T_PBE_EMIT_WORDS * T_PBE_EMITS_MAX];
	unsigned int words = pbe_program(prog, em, n);
	const char *err;
	struct rig r;

	rig_open(&r, "a31-mp2");
	rig_edm(&r, T_EVENT_DATA0_KERNEL);
	put_prog(r.mem, T_CODE_VA + T_PBE_EOT_CODE_OFF, prog, words);
	put_launch_pds_w1(r.mem, T_PBE_EOT_PDS_VA, T_PBE_EOT_CODE_OFF, 0);
	for (unsigned int k = 0; k < T_PBE_EMITS_MAX; k++)
		testmem_w32(r.mem, T_PBE_TARGET_VA(k), T_PBE_TARGET_FILL);
	sgxemu_write(r.e, SGX_CR_BIF_3D_REQ_BASE, 0);
	sgxemu_write(r.e, SGX544_CR_3D_RENDER_TYPE, SGX544_RENDER_TYPE_VAL_TRANSFER);
	sgxemu_write(r.e, SGX544_CR_3D_FIRST_TILE, 0);
	sgxemu_write(r.e, SGX544_CR_3D_LAST_TILE, 0);
	sgxemu_write(r.e, SGX544_CR_PIXEL_EVENT_PDS, T_PBE_EOT_PDS_VA);
	sgxemu_write(r.e, SGX544_CR_PIXEL_EVENT_ROWS, T_PBE_PE_ROWS);
	sgxemu_write(r.e, T_CORE0_BANK + SGX544_CR_3D_KICK, SGX544_CR_3D_KICK_START_FLAG);
	sgxemu_run(r.e, T_RUN_INSNS);
	err = sgxemu_last_error(r.e);
	if (want_err)
		CHECK(strstr(err, want_err) != NULL, "%u emits: error \"%s\", want \"%s\"", n, err, want_err);
	else
		CHECK(err[0] == 0, "%u emits: error \"%s\"", n, err);
	/* the stores are made as asked, every target the tile's o0 (0 here: nothing drew) */
	for (unsigned int k = 0; k < n; k++)
		if (em[k].target >= 0)
			CHECK_EQ(testmem_r32(r.mem, T_PBE_TARGET_VA(em[k].target)), 0u, "a target's o0");
	rig_close(&r);
}

static void test_pbe_emit_counts(void)
{
	const uint32_t chain = T_PBE_EXTENT_32PX | T_PBE_CHAIN_FLAG, last = T_PBE_EXTENT_32PX;
	const struct pbe_emit one[] = { { T_PBE_R0_RGBA8, 0, 0, last, 0 } };
	const struct pbe_emit two[] = {
		{ T_PBE_R0_RGBA8, 0, 0, chain, 0 }, { T_PBE_R0_RGBA8, 0, 0, last, 1 },
	};
	const struct pbe_emit two_padded[] = {
		{ T_PBE_R0_RGBA8, 0, 0, chain, 0 }, { T_PBE_R0_RGBA8, 0, 0, chain, 1 },
		{ T_PBE_R0_RGBA8, 0, T_PBE_EMPTY_R4, 0, -1 },
	};
	const struct pbe_emit three[] = {
		{ T_PBE_R0_RGBA8, 0, 0, chain, 0 }, { T_PBE_R0_RGBA8, 0, 0, chain, 1 },
		{ T_PBE_R0_RGBA8, 0, 0, last, 2 },
	};
	const struct pbe_emit unchained[] = {
		{ T_PBE_R0_RGBA8, 0, 0, last, 0 }, { T_PBE_R0_RGBA8, 0, 0, chain, 1 },
		{ T_PBE_R0_RGBA8, 0, 0, last, 2 },
	};

	pbe_render(one, 1, NULL);
	pbe_render(two, 2, "an even count never finishes");
	pbe_render(two_padded, 3, NULL);
	pbe_render(three, 3, NULL);
	pbe_render(unchained, 3, "without r5 b31");
}

/* ---- ima32 (usse2-isa.md "ima32 is dst = src0 x src1 + src2", I1-I3, I7) - */

#define T_LIMM_HI		0xfc200000u
#define T_LIMM_LO(reg, imm)	((uint32_t)(reg) << 21 | (uint32_t)(imm))	/* limm rN, #imm */
#define T_IMA32_LO		0x00600082u	/* ima32 r3, r0, r1, r2 [skipinv] */
#define T_IMA32_HI		0xd0800000u
#define T_IMA32_S2NEG_FLAG	BIT(7)		/* h7 */
#define T_IMA32_NOSCHED_FLAG	BIT(22)		/* h22: no change to the result (A31, superopt6) */
#define T_NOP_END_HI		0xf8040140u
#define T_IMA32_BUDGET		8u

static void test_ima32(void)
{
	static const struct { uint32_t r0, r1, r2, hi, want; } runs[] = {
		{ 3, 5, 7, T_IMA32_HI, 22 },				/* I1 */
		{ 3, 5, 7, T_IMA32_HI | T_IMA32_S2NEG_FLAG, 8 },	/* I2 */
		{ 0x10000, 3, 0, T_IMA32_HI, 0x30000 },			/* I3 */
		{ 3, 0x10000, 0, T_IMA32_HI, 0 },			/* I7 */
		{ 3, 5, 7, T_IMA32_HI | T_IMA32_NOSCHED_FLAG, 22 },	/* nosched */
	};
	struct rig r;

	for (unsigned int i = 0; i < sizeof(runs) / sizeof(runs[0]); i++) {
		const uint32_t prog[] = {
			T_LIMM_LO(0, runs[i].r0), T_LIMM_HI,
			T_LIMM_LO(1, runs[i].r1), T_LIMM_HI,
			T_LIMM_LO(2, runs[i].r2), T_LIMM_HI,
			T_IMA32_LO, runs[i].hi,
			0, T_NOP_END_HI,
		};
		struct sgxemu_task t;
		bool ok;

		rig_open(&r, "a31-mp2");
		edm_setup(&r, prog, sizeof(prog) / sizeof(prog[0]));
		memset(&t, 0, sizeof(t));
		t.code_base = T_CODE_VA;
		t.pc = T_CODE_VA;
		ok = sgxemu_usse_run(r.e, &t, T_IMA32_BUDGET);
		CHECK(ok, "ima32 run %u: the task failed (%s)", i, r.e->err);
		CHECK_EQ(t.r[3], runs[i].want, "ima32 result");
		rig_close(&r);
	}
}

/*
 * ldr with its index in a register reaches every core's bank in the model (ASSUMPTION past
 * three cores, sgx544-emulator.md "Virtual parts"; the S4 reached core 2's, sgx544-a31.md
 * "Round 5"): on
 * eight cores, core 7's USE_CODE_BASE 14 at word (9 x 0x4000 + 0x0a44) / 4.
 */
static void test_virtual_ldr_reach(void)
{
	const unsigned int n = 8, core = n - 1;
	uint32_t reg = SGX_WINDOW_BYTES(core) + SGX_CR_USE_CODE_BASE_0 + 4 * T_CODE_BASE_SPARE_WORD;
	const uint32_t prog[] = {
		T_LIMM_LO(1, T_PROBE_VA), T_LIMM_HI,
		T_LIMM_LO(5, reg / 4), T_LIMM_HI,
		T_LDR_R7_R5_LO, T_LDR_REG_HI,
		0, T_WDF_HI,
		0x80004007, 0xf0220000,	/* st.a.d r1, #0, r7 [moe] */
		0, T_FA44_HI, 0, T_NOP_END_HI,
	};
	struct rig r;

	rig_open(&r, sgxemu_profile_name(t_virtual(n)));
	edm_setup(&r, prog, sizeof(prog) / 4);
	t_clocks_on_n(r.e, n, n);
	sgxemu_write(r.e, reg, T_CORE_MARK(core));
	kick(&r);
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA), T_CORE_MARK(core), "ldr r7, r5: core 7's bank");
	CHECK_EQ(sgxemu_last_error(r.e)[0], 0, "no error");
	rig_close(&r);
}

/* ---- round 3: the doorbell, DOUT selects, emitted DOUTD to sa, emit operands, the timer -----
 *
 * Each repeats a tablet result (sgx544-a31.md, "Round 3"). The programs given as { word index,
 * word } pairs are our probes, built for this layout (AREA 0x10000, PROBE 0x30000); zero
 * words are left out.
 */

static const uint32_t t_evin12[][2] = {
	{ 0x000, 0x00030000 }, { 0x001, 0xfc200000 }, { 0x002, 0x2100004b }, { 0x003, 0xfe210000 },
	{ 0x005, 0xf9200000 }, { 0x006, 0xa0000000 }, { 0x007, 0xf0220000 }, { 0x008, 0xa0000081 },
	{ 0x009, 0xf0220000 }, { 0x00a, 0xa0000102 }, { 0x00b, 0xf0220000 }, { 0x00c, 0xa0000183 },
	{ 0x00d, 0xf0220000 }, { 0x00e, 0xa0000204 }, { 0x00f, 0xf0220000 }, { 0x010, 0xa0000285 },
	{ 0x011, 0xf0220000 }, { 0x012, 0xa0000306 }, { 0x013, 0xf0220000 }, { 0x014, 0xa0000387 },
	{ 0x015, 0xf0220000 }, { 0x016, 0xa0000408 }, { 0x017, 0xf0220000 }, { 0x018, 0xa0000489 },
	{ 0x019, 0xf0220000 }, { 0x01a, 0xa000050a }, { 0x01b, 0xf0220000 }, { 0x01c, 0xa000058b },
	{ 0x01d, 0xf0220000 }, { 0x01e, 0x80000608 }, { 0x01f, 0xf0220000 }, { 0x020, 0x003e0001 },
	{ 0x021, 0xfc20f110 }, { 0x022, 0x80000681 }, { 0x023, 0xf0220000 }, { 0x025, 0xf9200000 },
	{ 0x027, 0xfa440700 }, { 0x029, 0xf8040140 }, { 0x080, 0x00030000 }, { 0x081, 0xfc200000 },
	{ 0x082, 0x002d0001 }, { 0x083, 0xfc218000 }, { 0x084, 0x80000801 }, { 0x085, 0xf0220000 },
	{ 0x087, 0xf9200000 }, { 0x089, 0xfa440700 }, { 0x08b, 0xf8040140 }, { 0x090, 0x00030000 },
	{ 0x091, 0xfc200000 }, { 0x092, 0x002d0101 }, { 0x093, 0xfc218000 }, { 0x094, 0x80000801 },
	{ 0x095, 0xf0220000 }, { 0x097, 0xf9200000 }, { 0x099, 0xfa440700 }, { 0x09b, 0xf8040140 },
	{ 0x0a0, 0x00030000 }, { 0x0a1, 0xfc200000 }, { 0x0a2, 0x002d0201 }, { 0x0a3, 0xfc218000 },
	{ 0x0a4, 0x80000801 }, { 0x0a5, 0xf0220000 }, { 0x0a7, 0xf9200000 }, { 0x0a9, 0xfa440700 },
	{ 0x0ab, 0xf8040140 }, { 0x0b0, 0x00030000 }, { 0x0b1, 0xfc200000 }, { 0x0b2, 0x002d0301 },
	{ 0x0b3, 0xfc218000 }, { 0x0b4, 0x80000801 }, { 0x0b5, 0xf0220000 }, { 0x0b7, 0xf9200000 },
	{ 0x0b9, 0xfa440700 }, { 0x0bb, 0xf8040140 }, { 0x0c0, 0x00030000 }, { 0x0c1, 0xfc200000 },
	{ 0x0c2, 0x002d0401 }, { 0x0c3, 0xfc218000 }, { 0x0c4, 0x80000801 }, { 0x0c5, 0xf0220000 },
	{ 0x0c7, 0xf9200000 }, { 0x0c9, 0xfa440700 }, { 0x0cb, 0xf8040140 }, { 0x0d0, 0x00030000 },
	{ 0x0d1, 0xfc200000 }, { 0x0d2, 0x002d0501 }, { 0x0d3, 0xfc218000 }, { 0x0d4, 0x80000801 },
	{ 0x0d5, 0xf0220000 }, { 0x0d7, 0xf9200000 }, { 0x0d9, 0xfa440700 }, { 0x0db, 0xf8040140 },
	{ 0x0e0, 0x00030000 }, { 0x0e1, 0xfc200000 }, { 0x0e2, 0x002d0601 }, { 0x0e3, 0xfc218000 },
	{ 0x0e4, 0x80000801 }, { 0x0e5, 0xf0220000 }, { 0x0e7, 0xf9200000 }, { 0x0e9, 0xfa440700 },
	{ 0x0eb, 0xf8040140 }, { 0x0f0, 0x00030000 }, { 0x0f1, 0xfc200000 }, { 0x0f2, 0x002d0701 },
	{ 0x0f3, 0xfc218000 }, { 0x0f4, 0x80000801 }, { 0x0f5, 0xf0220000 }, { 0x0f7, 0xf9200000 },
	{ 0x0f9, 0xfa440700 }, { 0x0fb, 0xf8040140 },
};
static const uint32_t t_evin12_pds[] = {
	0x0000000f, 0x04000001, 0x00000000, 0x00000100, 0x00000000, 0x00000000, 0x00000200,
	0x00000300, 0x00000000, 0x00000000, 0x00000400, 0x00000500, 0x00000000, 0x00000000,
	0x00000600, 0x00000700, 0x00000000, 0x00000000, 0x00000800, 0x00000900, 0x00000000,
	0x00000000, 0x00000a00, 0x00000b00, 0x07800206, 0x07800706, 0x07841206, 0x07841706,
	0x07882206, 0x07882706, 0x078c3206, 0x078c3706, 0x07904206, 0x07904706, 0x07945206,
	0x07945706, 0x07000185, 0xaf000000,
};
static const uint32_t t_doutd3[][2] = {
	{ 0x000, 0x00000900 }, { 0x001, 0xfc200040 }, { 0x002, 0x00401040 }, { 0x003, 0xfc200000 },
	{ 0x004, 0x00800000 }, { 0x005, 0xfc200000 }, { 0x006, 0x00c00082 }, { 0x007, 0xfb20b188 },
	{ 0x008, 0x00000900 }, { 0x009, 0xfc200040 }, { 0x00a, 0x00401050 }, { 0x00b, 0xfc200000 },
	{ 0x00c, 0x00c00082 }, { 0x00d, 0xfb20b108 }, { 0x00f, 0xfa440700 }, { 0x011, 0xf8040140 },
	{ 0x080, 0x00030000 }, { 0x081, 0xfc200000 }, { 0x082, 0xb0000000 }, { 0x083, 0xf0220000 },
	{ 0x084, 0xb0000081 }, { 0x085, 0xf0220000 }, { 0x086, 0xb0000102 }, { 0x087, 0xf0220000 },
	{ 0x088, 0xb0000183 }, { 0x089, 0xf0220000 }, { 0x08a, 0xa0000200 }, { 0x08b, 0xf0220000 },
	{ 0x08c, 0xa0000281 }, { 0x08d, 0xf0220000 }, { 0x08e, 0xa0000302 }, { 0x08f, 0xf0220000 },
	{ 0x090, 0xa0000383 }, { 0x091, 0xf0220000 }, { 0x092, 0xb0000404 }, { 0x093, 0xf0220000 },
	{ 0x094, 0xb0000485 }, { 0x095, 0xf0220000 }, { 0x096, 0xb0000506 }, { 0x097, 0xf0220000 },
	{ 0x098, 0xb0000587 }, { 0x099, 0xf0220000 }, { 0x09b, 0xf9200000 }, { 0x09d, 0xfa440700 },
	{ 0x09f, 0xf8040140 }, { 0x0e1, 0xfa440700 }, { 0x0e3, 0xf8040140 }, { 0x100, 0x00010480 },
	{ 0x101, 0x00000007 }, { 0x102, 0x0000070f }, { 0x103, 0x00000001 }, { 0x104, 0x07000183 },
	{ 0x105, 0x07000985 }, { 0x106, 0xaf000000 }, { 0x120, 0x5d000030 }, { 0x121, 0x5d000031 },
	{ 0x122, 0x5d000032 }, { 0x123, 0x5d000033 }, { 0x124, 0x5d000034 }, { 0x125, 0x5d000035 },
	{ 0x126, 0x5d000036 }, { 0x127, 0x5d000037 }, { 0x142, 0x0000040f }, { 0x143, 0x00000001 },
	{ 0x144, 0x07000985 }, { 0x145, 0xaf000000 },
};
static const uint32_t t_emit6_345[][2] = {
	{ 0x001, 0xfc200000 }, { 0x002, 0x00200000 }, { 0x003, 0xfc200000 }, { 0x004, 0x00400000 },
	{ 0x005, 0xfc200000 }, { 0x006, 0x00600000 }, { 0x007, 0xfc200000 }, { 0x008, 0x00800000 },
	{ 0x009, 0xfc200000 }, { 0x00a, 0x00a00000 }, { 0x00b, 0xfc200000 }, { 0x00c, 0x00c00000 },
	{ 0x00d, 0xfc200000 }, { 0x00e, 0x00e00000 }, { 0x00f, 0xfc200000 }, { 0x010, 0x01000000 },
	{ 0x011, 0xfc200000 }, { 0x012, 0x01200000 }, { 0x013, 0xfc200000 }, { 0x014, 0x01400000 },
	{ 0x015, 0xfc200000 }, { 0x016, 0x02000000 }, { 0x017, 0xfc200000 }, { 0x018, 0x02400000 },
	{ 0x019, 0xfc200000 }, { 0x01a, 0x02800000 }, { 0x01b, 0xfc200000 }, { 0x01c, 0x00c00900 },
	{ 0x01d, 0xfc2000c0 }, { 0x01e, 0x01001040 }, { 0x01f, 0xfc200000 }, { 0x020, 0x01500010 },
	{ 0x021, 0xfc204000 }, { 0x022, 0x00c0c205 }, { 0x023, 0xfb20b108 }, { 0x025, 0xfa440700 },
	{ 0x027, 0xf8040140 }, { 0x080, 0x00030000 }, { 0x081, 0xfc200000 }, { 0x082, 0xa0000000 },
	{ 0x083, 0xf0220000 }, { 0x084, 0xa0000081 }, { 0x085, 0xf0220000 }, { 0x086, 0xa0000102 },
	{ 0x087, 0xf0220000 }, { 0x088, 0xa0000183 }, { 0x089, 0xf0220000 }, { 0x08a, 0x002e0004 },
	{ 0x08b, 0xfc21b130 }, { 0x08c, 0x80000201 }, { 0x08d, 0xf0220000 }, { 0x08f, 0xf9200000 },
	{ 0x091, 0xfa440700 }, { 0x093, 0xf8040140 }, { 0x102, 0x0000040f }, { 0x103, 0x00000001 },
	{ 0x107, 0x00000100 }, { 0x10a, 0x00000200 }, { 0x10b, 0x00000300 }, { 0x10c, 0x07801206 },
	{ 0x10d, 0x07801706 }, { 0x10e, 0x07842206 }, { 0x10f, 0x07842706 }, { 0x110, 0x07000985 },
	{ 0x111, 0xaf000000 },
};
static const uint32_t t_emit6_012[][2] = {
	{ 0x001, 0xfc200000 }, { 0x002, 0x00200000 }, { 0x003, 0xfc200000 }, { 0x004, 0x00400000 },
	{ 0x005, 0xfc200000 }, { 0x006, 0x00600000 }, { 0x007, 0xfc200000 }, { 0x008, 0x00800000 },
	{ 0x009, 0xfc200000 }, { 0x00a, 0x00a00000 }, { 0x00b, 0xfc200000 }, { 0x00c, 0x00c00000 },
	{ 0x00d, 0xfc200000 }, { 0x00e, 0x00e00000 }, { 0x00f, 0xfc200000 }, { 0x010, 0x01000000 },
	{ 0x011, 0xfc200000 }, { 0x012, 0x01200000 }, { 0x013, 0xfc200000 }, { 0x014, 0x01400000 },
	{ 0x015, 0xfc200000 }, { 0x016, 0x02000000 }, { 0x017, 0xfc200000 }, { 0x018, 0x02400000 },
	{ 0x019, 0xfc200000 }, { 0x01a, 0x02800000 }, { 0x01b, 0xfc200000 }, { 0x01c, 0x00000900 },
	{ 0x01d, 0xfc2000c0 }, { 0x01e, 0x00401040 }, { 0x01f, 0xfc200000 }, { 0x020, 0x008d1234 },
	{ 0x021, 0xfc22a1e0 }, { 0x022, 0x00c00082 }, { 0x023, 0xfb20b108 }, { 0x025, 0xfa440700 },
	{ 0x027, 0xf8040140 }, { 0x080, 0x00030000 }, { 0x081, 0xfc200000 }, { 0x082, 0xa0000000 },
	{ 0x083, 0xf0220000 }, { 0x084, 0xa0000081 }, { 0x085, 0xf0220000 }, { 0x086, 0xa0000102 },
	{ 0x087, 0xf0220000 }, { 0x088, 0xa0000183 }, { 0x089, 0xf0220000 }, { 0x08a, 0x002e0004 },
	{ 0x08b, 0xfc21b130 }, { 0x08c, 0x80000201 }, { 0x08d, 0xf0220000 }, { 0x08f, 0xf9200000 },
	{ 0x091, 0xfa440700 }, { 0x093, 0xf8040140 }, { 0x102, 0x0000040f }, { 0x103, 0x00000001 },
	{ 0x107, 0x00000100 }, { 0x10a, 0x00000200 }, { 0x10b, 0x00000300 }, { 0x10c, 0x07801206 },
	{ 0x10d, 0x07801706 }, { 0x10e, 0x07842206 }, { 0x10f, 0x07842706 }, { 0x110, 0x07000985 },
	{ 0x111, 0xaf000000 },
};
static const uint32_t t_tack[][2] = {
	{ 0x000, 0x00030000 }, { 0x001, 0xfc200000 }, { 0x002, 0x21000051 }, { 0x003, 0xfe210000 },
	{ 0x005, 0xf9200000 }, { 0x006, 0x80000008 }, { 0x007, 0xf0220000 }, { 0x008, 0x003a0001 },
	{ 0x009, 0xfc21e130 }, { 0x00a, 0x80000081 }, { 0x00b, 0xf0220000 }, { 0x00d, 0xf9200000 },
	{ 0x00e, 0x00200000 }, { 0x00f, 0xfc208000 }, { 0x011, 0xf8000140 }, { 0x013, 0xf9200000 },
	{ 0x015, 0xfa440700 }, { 0x017, 0xf8040140 },
};
static const uint32_t t_sus_limm[][2] = {
	{ 0x000, 0x00030000 }, { 0x001, 0xfc200000 }, { 0x002, 0x00200001 }, { 0x003, 0xfc200000 },
	{ 0x004, 0x0040031e }, { 0x005, 0xfc200000 }, { 0x006, 0x00600077 }, { 0x007, 0xfc200000 },
	{ 0x008, 0x05800001 }, { 0x009, 0xfc280000 }, { 0x00a, 0x05a0031e }, { 0x00b, 0xfc280000 },
	{ 0x00c, 0x05c00077 }, { 0x00d, 0xfc280000 }, { 0x00e, 0xb000002c }, { 0x00f, 0xf0220000 },
	{ 0x010, 0xb00000ad }, { 0x011, 0xf0220000 }, { 0x012, 0xb000012e }, { 0x013, 0xf0220000 },
	{ 0x014, 0x009e0003 }, { 0x015, 0xfc217120 }, { 0x016, 0x80000184 }, { 0x017, 0xf0220000 },
	{ 0x019, 0xf9200000 }, { 0x01b, 0xfac80000 }, { 0x01c, 0x009e0004 }, { 0x01d, 0xfc217120 },
	{ 0x01e, 0x80000204 }, { 0x01f, 0xf0220000 }, { 0x020, 0x2101801e }, { 0x021, 0xfe210000 },
	{ 0x023, 0xf9200000 }, { 0x024, 0x80000288 }, { 0x025, 0xf0220000 }, { 0x027, 0xf9200000 },
	{ 0x029, 0xfa440700 }, { 0x02b, 0xf8040140 },
};
static const uint32_t t_b04[][2] = {
	{ 0x000, 0x00030000 }, { 0x001, 0xfc200000 }, { 0x002, 0x21014041 }, { 0x003, 0xfe210000 },
	{ 0x005, 0xf9200000 }, { 0x006, 0x80000008 }, { 0x007, 0xf0220000 }, { 0x009, 0xf9200000 },
	{ 0x00a, 0x00240001 }, { 0x00b, 0xfc202180 }, { 0x00d, 0xf8200000 }, { 0x00e, 0x21814041 },
	{ 0x00f, 0xfe210000 }, { 0x011, 0xf9200000 }, { 0x012, 0x21414041 }, { 0x013, 0xfe210000 },
	{ 0x015, 0xf9200000 }, { 0x016, 0x8000008c }, { 0x017, 0xf0220000 }, { 0x018, 0x8000010a },
	{ 0x019, 0xf0220000 }, { 0x01a, 0x0024000f }, { 0x01b, 0xfc202180 }, { 0x01c, 0x80000181 },
	{ 0x01d, 0xf0220000 }, { 0x01f, 0xf9200000 }, { 0x021, 0xfa440700 }, { 0x023, 0xf8040140 },
};
static const uint32_t t_ldh0[][2] = {
	{ 0x000, 0x00030000 }, { 0x001, 0xfc200000 }, { 0x002, 0x008d0004 }, { 0x003, 0xfc237150 },
	{ 0x004, 0x00ad0001 }, { 0x005, 0xfc2130a0 }, { 0x006, 0xa0800180 }, { 0x007, 0xe8230001 },
	{ 0x009, 0xf9200001 }, { 0x00a, 0x80000004 }, { 0x00b, 0xf0220000 }, { 0x00c, 0x80000085 },
	{ 0x00d, 0xf0220000 }, { 0x00f, 0xf9200000 }, { 0x011, 0xfa440700 }, { 0x013, 0xf8040140 },
};
static const uint32_t t_w20[][2] = {
	{ 0x000, 0x00030000 }, { 0x001, 0xfc200000 }, { 0x002, 0x00300000 }, { 0x003, 0xfc22e160 },
	{ 0x004, 0x80000081 }, { 0x005, 0xf0220000 }, { 0x007, 0xf9200000 }, { 0x009, 0xfa440700 },
	{ 0x00b, 0xf8040140 }, { 0x080, 0x00030000 }, { 0x081, 0xfc200000 }, { 0x082, 0x00200000 },
	{ 0x083, 0xfc208010 }, { 0x084, 0x80000801 }, { 0x085, 0xf0220000 }, { 0x086, 0x80000881 },
	{ 0x087, 0xf0220000 }, { 0x088, 0x80000901 }, { 0x089, 0xf0220000 }, { 0x08a, 0x80000981 },
	{ 0x08b, 0xf0220000 }, { 0x08c, 0x80000a01 }, { 0x08d, 0xf0220000 }, { 0x08e, 0x80000a81 },
	{ 0x08f, 0xf0220000 }, { 0x090, 0x80000b01 }, { 0x091, 0xf0220000 }, { 0x092, 0x80000b81 },
	{ 0x093, 0xf0220000 }, { 0x094, 0x80000c01 }, { 0x095, 0xf0220000 }, { 0x096, 0x80000c81 },
	{ 0x097, 0xf0220000 }, { 0x098, 0x80000d01 }, { 0x099, 0xf0220000 }, { 0x09a, 0x80000d81 },
	{ 0x09b, 0xf0220000 }, { 0x09c, 0x80000e01 }, { 0x09d, 0xf0220000 }, { 0x09e, 0x80000e81 },
	{ 0x09f, 0xf0220000 }, { 0x0a0, 0x80000f01 }, { 0x0a1, 0xf0220000 }, { 0x0a2, 0x80000f81 },
	{ 0x0a3, 0xf0220000 }, { 0x0a4, 0x80001001 }, { 0x0a5, 0xf0220000 }, { 0x0a6, 0x80001081 },
	{ 0x0a7, 0xf0220000 }, { 0x0a8, 0x80001101 }, { 0x0a9, 0xf0220000 }, { 0x0aa, 0x80001181 },
	{ 0x0ab, 0xf0220000 }, { 0x0ad, 0xf9200000 }, { 0x0af, 0xfa440700 }, { 0x0b1, 0xf8040140 },
};
static const uint32_t t_w20_pds[] = {
	0x00000000, 0x0000040f, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x07000585, 0xaf000000,
};

#define T_KICKER_VA		(T_PROBE_VA + 0x1000u)	/* EVENT_KICKER's word */
#define T_KICKER_UNMAPPED_VA	0x3f000000u	/* as on the tablet (0 is mapped here) */
#define T_EVIN12_DATA0		6u
#define T_EVIN12_MARK_DWORD	13
#define T_EVIN12_MARK_RAW	0x3e3e0001u
#define T_IN2_DOORBELL_RAW	0x00000040u
#define T_IN2_DOORBELLS_ONE_RAW	0x00010000u
#define T_EVIN12_IN2_DWORD	2

static void rig_evin12(struct rig *r, uint32_t enable)
{
	rig_open(r, "a31-mp2");
	rig_edm(r, T_EVIN12_DATA0);
	PUT_SPARSE(r->mem, T_CODE_VA, t_evin12);
	put_prog(r->mem, T_EVENT_PDS_VA, t_evin12_pds, sizeof(t_evin12_pds) / 4);
	sgxemu_write(r->e, T_CORE0_BANK + SGX_CR_EVENT_PDS_ENABLE, enable);
}

static void evin12_clear(struct rig *r)
{
	for (unsigned int i = 0; i <= T_EVIN12_MARK_DWORD; i++)
		testmem_w32(r->mem, T_PROBE_VA + 4 * i, 0);
}

static void doorbell(struct rig *r, uint32_t bank)
{
	sgxemu_write(r->e, bank + SGX_CR_EVENT_KICK, 0);
	sgxemu_run(r->e, T_RUN_INSNS);
}

/*
 * door, door2, cap: a write of any value to EVENT_KICK (0x0ac8), core 0's bank or bank 0, with
 * EVENT_KICKER (0x0ac4) at a mapped word starts the event program with in0 0 and in2 0x40 |
 * the doorbells before it << 16; a KICK2 has that count in in2 too; an unmapped EVENT_KICKER faults
 * with the PDS's requestor and starts nothing.  The event program's DOUTU pair has b0 of its
 * second word set: all fourteen stores land.
 */
static void test_round3_doorbell(void)
{
	struct rig r;
	uint32_t st;

	rig_evin12(&r, T_EVENT_ENABLE_TIMER);
	sgxemu_write(r.e, SGX_CR_EVENT_KICKER, T_KICKER_UNMAPPED_VA);
	doorbell(&r, T_CORE0_BANK);
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA + 4 * T_EVIN12_MARK_DWORD), 0u, "unmapped: no task");
	st = sgxemu_read(r.e, T_CORE0_BANK + SGX_CR_BIF_INT_STAT) & SGX_CR_BIF_INT_STAT_FAULT_REQ_MASK;
	CHECK_EQ(st, BIT(SGX544_BIF_REQ_PDS_SHIFT), "unmapped: the PDS's fault");
	CHECK_EQ(sgxemu_read(r.e, T_CORE0_BANK + SGX_CR_BIF_FAULT), T_KICKER_UNMAPPED_VA,
		 "unmapped: the fault address");
	rig_close(&r);

	rig_evin12(&r, T_EVENT_ENABLE_TIMER);
	sgxemu_write(r.e, SGX_CR_EVENT_KICKER, T_KICKER_VA);
	CHECK_EQ(sgxemu_read(r.e, 0xc000 + SGX_CR_EVENT_KICKER), 0u, "bank 0's write: not core 1's");
	doorbell(&r, T_CORE0_BANK);
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA + 4 * T_EVIN12_MARK_DWORD), T_EVIN12_MARK_RAW,
		 "the doorbell's task: all fourteen stores");
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA), 0u, "doorbell: in0");
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA + 4 * T_EVIN12_IN2_DWORD), T_IN2_DOORBELL_RAW,
		 "doorbell: in2");
	evin12_clear(&r);
	doorbell(&r, 0);
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA + 4 * T_EVIN12_IN2_DWORD),
		 T_IN2_DOORBELL_RAW | T_IN2_DOORBELLS_ONE_RAW, "the second doorbell (bank 0): in2");
	evin12_clear(&r);
	kick(&r);
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA), T_IN0_KICK2_RAW, "KICK2 after: in0");
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA + 4 * T_EVIN12_IN2_DWORD), 2 * T_IN2_DOORBELLS_ONE_RAW,
		 "KICK2 after two doorbells: in2");
	CHECK(!sgxemu_last_error(r.e)[0], "doorbell: %s", sgxemu_last_error(r.e));
	rig_close(&r);
}

/* dsel, dsel2, em2: a DOUT MOVS's first word by b10-11, its second (the limit's b0) by b8-9 */
static void test_round3_dout_selects(void)
{
	static const struct { uint32_t movs; unsigned int worker; } cases[] = {
		{ 0x07000585, 1 }, { 0x07000d85, 3 }, { 0x07001d85, 7 }, { 0x07040585, 5 },
		{ 0x07000545, 1 }, { 0x07000d45, 3 }, { 0x07001945, 6 }, { 0x07000145, 0 },
	};
	uint32_t p[10];
	struct rig r;
	unsigned int n = 0;

	for (unsigned int k = 0; k < 8; k++)
		p[k] = t_worker(k);
	p[9] = T_PDS_HALT;
	for (unsigned int i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		p[8] = cases[i].movs;
		CHECK(event_worker(p, 10, 2) == cases[i].worker + 1, "MOVS 0x%08x: worker %u",
		      cases[i].movs, cases[i].worker);
	}
	/* pair (0, W20) with b10 and b8: the task's second word is W20 (b0 set): twenty stores */
	rig_open(&r, "a31-mp2");
	rig_edm(&r, 2);
	PUT_SPARSE(r.mem, T_CODE_VA, t_w20);
	put_prog(r.mem, T_EVENT_PDS_VA, t_w20_pds, sizeof(t_w20_pds) / 4);
	kick(&r);
	for (unsigned int i = 0; i < 20; i++)
		n += testmem_r32(r.mem, T_PROBE_VA + 0x40 + 4 * i) != 0;
	CHECK_EQ(n, 20u, "the b10 task's stores (its second word by b8-9)");
	rig_close(&r);
}

#define T_DOUTD3_EMIT_HI_WORD	0x007	/* the first emit's high word: h7 set */
#define T_DOUTD3_EMIT_HI_NOH7	0xfb20b108u
#define T_DOUTD3_BLOCK_RAW(i)	(0x5d000030u + (i))	/* case 3's block */

/*
 * doutd3: with the emit word's h7 the program's DOUTD loads sa, which the next task sees. Its
 * worker is limited (the second program's DOUTU pair has 0 in its second word): the tablet
 * stored ten words, sa0-3, pa0-3 and sa4-5; the model stalls at the eleventh.
 */
static void test_round3_doutd_sa(bool h7)
{
	static const unsigned int sa_dword[] = { 0, 1, 2, 3, 8, 9 };
	struct rig r;

	rig_open(&r, "a31-mp2");
	rig_edm(&r, T_EVENT_DATA0_KERNEL);
	put_launch_pds(r.mem, T_EVENT_PDS_VA, 0);
	PUT_SPARSE(r.mem, T_CODE_VA, t_doutd3);
	if (!h7)
		testmem_w32(r.mem, T_CODE_VA + 4 * T_DOUTD3_EMIT_HI_WORD, T_DOUTD3_EMIT_HI_NOH7);
	kick(&r);
	for (unsigned int i = 0; i < sizeof(sa_dword) / sizeof(sa_dword[0]); i++)
		CHECK(h7 == (testmem_r32(r.mem, T_PROBE_VA + 4 * sa_dword[i]) == T_DOUTD3_BLOCK_RAW(i)),
		      "sa%u: %s", i, h7 ? "the block in the next task's sa" : "not the block");
	CHECK(strstr(sgxemu_last_error(r.e), "eleventh"), "doutd3: the limit, %s",
	      sgxemu_last_error(r.e));
	rig_close(&r);
}

/* emit6: the fields count pairs; the third reaches the program as in0 (b0-23) and in2 (b24-31) */
static void test_round3_emit_operands(void)
{
	struct rig r;

	rig_open(&r, "a31-mp2");
	rig_edm(&r, T_EVENT_DATA0_KERNEL);
	put_launch_pds(r.mem, T_EVENT_PDS_VA, 0);
	PUT_SPARSE(r.mem, T_CODE_VA, t_emit6_345);
	kick(&r);
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA), 0x00100010u, "fields 3 4 5, r10 0x10100010: in0");
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA + 8), 0x10u, "in2");
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA + 16), 0x6e6e0004u, "the worker ran");
	rig_close(&r);

	rig_open(&r, "a31-mp2");
	rig_edm(&r, T_EVENT_DATA0_KERNEL);
	put_launch_pds(r.mem, T_EVENT_PDS_VA, 0);
	PUT_SPARSE(r.mem, T_CODE_VA, t_emit6_012);
	kick(&r);
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA), 0x00cd1234u, "fields 0 1 2, r4 0xabcd1234: in0");
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA + 4), 0u, "in1");
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA + 8), 0xabu, "in2");
	CHECK_EQ(sgxemu_last_error(r.e)[0], 0, "emit6: no error");
	rig_close(&r);
}

#define T_TIMER_PERIODS		8
#define T_TACK_MARK_RAW		0x7a7a0001u
#define T_TACK_STARTS		5u

/*
 * tack, tack2, cap: five starts, b29 never acknowledged; then no event task, KICK2's neither.
 * Round 4: the five are the limited tasks' shared ten operations, two stores a task; the
 * sixth stalls, and the next start refused clears 0x0b10 b16
 */
static void test_round3_timer(void)
{
	struct rig r;
	uint32_t b10;

	rig_open(&r, "a31-mp2");
	rig_edm(&r, T_EVENT_DATA0_KERNEL);
	put_launch_pds(r.mem, T_EVENT_PDS_VA, 0);
	PUT_SPARSE(r.mem, T_CODE_VA, t_tack);
	sgxemu_write(r.e, T_CORE0_BANK + SGX_CR_EVENT_PDS_ENABLE, T_EVENT_ENABLE_TIMER);
	sgxemu_write(r.e, T_CORE0_BANK + SGX_CR_EVENT_TIMER, T_EVENT_TIMER_RAW);
	for (unsigned int i = 0; i < T_TIMER_PERIODS; i++) {
		sgxemu_set_time(r.e, sgxemu_next_event_ns(r.e));
		sgxemu_run(r.e, T_RUN_INSNS);
	}
	b10 = sgxemu_read(r.e, T_CORE0_BANK + SGX544_CR_EDM_BUSY_A);
	CHECK_EQ(b10 & SGX544_CR_EDM_BUSY_A_ENDS_MASK, T_TACK_STARTS,
		 "five timer tasks");
	CHECK_EQ(b10 & SGX544_CR_EDM_BUSY_IDLE_RAW, 0u, "0x0b10 b16 clear after them");
	testmem_w32(r.mem, T_PROBE_VA + 4, 0);
	kick(&r);
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA + 4), 0u, "a KICK2 after them starts nothing");
	rig_close(&r);
}

#define T_LD_FILL_RAW		0x11223344u
#define T_LD_SOURCE_DWORD	3

/* sus, b04, ldh0: sa writes in an event task; 0x0b04 b0; the h0 load on DRC 1 */
static void test_round3_usse(void)
{
	struct rig r;

	run_sparse(&r, t_sus_limm, sizeof(t_sus_limm) / sizeof(t_sus_limm[0]));
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA), 0u, "limm sa44 in an event task: not held");
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA + 12), 0x5e5e0003u, "the stores before the suspend");
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA + 16), 0u, "none after");
	rig_close(&r);

	run_sparse(&r, t_b04, sizeof(t_b04) / sizeof(t_b04[0]));
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA), SGX544_CR_0B04_B0_FLAG, "0x0b04 before the idf");
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA + 4), SGX544_CR_0B04_B0_FLAG, "at once after it");
	CHECK_EQ(sgxemu_read(r.e, 0xc000 + SGX544_CR_0B04), SGX544_CR_0B04_B0_FLAG, "core 1's, CPU");
	rig_close(&r);

	rig_open(&r, "a31-mp2");
	rig_edm(&r, T_EVENT_DATA0_KERNEL);
	put_launch_pds(r.mem, T_EVENT_PDS_VA, 0);
	PUT_SPARSE(r.mem, T_CODE_VA, t_ldh0);
	testmem_w32(r.mem, T_PROBE_VA + 4 * T_LD_SOURCE_DWORD, T_LD_FILL_RAW);
	kick(&r);
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA), T_LD_FILL_RAW, "ld with h0, wdf on DRC 1");
	CHECK_EQ(sgxemu_last_error(r.e)[0], 0, "ldh0: no error");
	rig_close(&r);
}


/* ---- round 4: ld/st write-back, the shared budget, the timer, the suspend word ---------
 *
 * Each repeats a tablet result (sgx544-a31.md, "Round 4"); the rest of round 4's probes run
 * through sgxemu-edm (tests/edm-round4.lines against tests/edm-round4.expect, make test).
 */

#define T_R4_A_VA		(T_PROBE_VA + 0x400u)	/* r1: A[k] = 0x1000 + k */
#define T_R4_B_VA		(T_PROBE_VA + 0x800u)	/* r2: B[k] = 0x2000 + k */
#define T_R4_A_RAW(k)		(0x1000u + (k))
#define T_R4_B_RAW(k)		(0x2000u + (k))
#define T_R4_DATA_WORDS		64u
#define T_R4_ST0_RAW		0x51000000u	/* r20 */
#define T_R4_ST1_RAW		0x51000001u	/* r21 */
#define T_R4_NO_STORE		0xffffffffu

/*
 * limm r0, #0x30000; limm r1, #A; limm r2, #B; limm r20, #ST0; limm r21, #ST1; ACCESS; wdf;
 * st.a.d r0, #0..3, r1, r2, r4, r5 [moe]; wdf; fa440700; nop [end]
 */
static const uint32_t t_r4_pre[] = {
	0x00030000, 0xfc200000, 0x00230400, 0xfc200000, 0x00430800, 0xfc200000,
	0x02800000, 0xfc214080, 0x02a00001, 0xfc214080,
};
static const uint32_t t_r4_post[] = {
	0x00000000, 0xf9200000, 0x80000001, 0xf0220000, 0x80000082, 0xf0220000,
	0x80000104, 0xf0220000, 0x80000185, 0xf0220000, 0x00000000, 0xf9200000,
	0x00000000, 0xfa440700, 0x00000000, 0xf8040140,
};

static void test_round4_ldst(void)
{
	static const struct {
		const char *text;
		uint32_t lo, hi;
		uint32_t r1, r2, r4, r5;
		uint32_t st_a, st_b;	/* the stores' byte offsets in A and B, or T_R4_NO_STORE */
	} cases[] = {
		/* a repeated load without moe reads through its one base register, one operation */
		{ "ld.a.d r4, r1, #27 [rpt=8]", 0xa0804d80, 0xe8037000,
		  T_R4_A_VA, T_R4_B_VA, T_R4_A_RAW(28), T_R4_A_RAW(29), T_R4_NO_STORE, T_R4_NO_STORE },
		{ "ld.a.d r4, r1, #5 [postinc rpt=2]", 0xa0804280, 0xe8031200,
		  T_R4_A_VA + 8, T_R4_B_VA, T_R4_A_RAW(5), T_R4_A_RAW(6), T_R4_NO_STORE, T_R4_NO_STORE },
		{ "ld.a.d r4, r1, #0 [preinc rpt=2]", 0xa0804000, 0xe8031100,
		  T_R4_A_VA + 8, T_R4_B_VA, T_R4_A_RAW(1), T_R4_A_RAW(2), T_R4_NO_STORE, T_R4_NO_STORE },
		{ "ld.a.d r4, r1, #3 [postinc moe rpt=2]", 0xa0804180, 0xe8231200,
		  T_R4_A_VA + 12, T_R4_B_VA + 12, T_R4_A_RAW(0), T_R4_B_RAW(0), T_R4_NO_STORE,
		  T_R4_NO_STORE },
		{ "ld.a.d r4, r1, #2 [preinc moe]", 0xa0804100, 0xe8230100,
		  T_R4_A_VA + 8, T_R4_B_VA, T_R4_A_RAW(2), 0, T_R4_NO_STORE, T_R4_NO_STORE },
		{ "st.a.d r1, #6, r20 [postinc rpt=2]", 0x80004314, 0xf0021200,
		  T_R4_A_VA, T_R4_B_VA + 8, 0, 0, 0x18, 0x1c },
		{ "st.a.d r1, #0, r20 [preinc rpt=2]", 0x80004014, 0xf0021100,
		  T_R4_A_VA, T_R4_B_VA + 8, 0, 0, 0x4, 0x8 },
		{ "st.a.d r1, #1, r20 [postinc moe]", 0x80004094, 0xf0220200,
		  T_R4_A_VA + 4, T_R4_B_VA, 0, 0, 0x0, T_R4_NO_STORE },
	};
	const unsigned int npre = sizeof(t_r4_pre) / 4;

	for (unsigned int c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
		struct rig r;

		rig_open(&r, "a31-mp2");
		edm_setup(&r, t_r4_pre, npre);
		testmem_w32(r.mem, T_CODE_VA + 4 * npre, cases[c].lo);
		testmem_w32(r.mem, T_CODE_VA + 4 * npre + 4, cases[c].hi);
		put_prog(r.mem, T_CODE_VA + 4 * npre + 8, t_r4_post, sizeof(t_r4_post) / 4);
		for (unsigned int k = 0; k < T_R4_DATA_WORDS; k++) {
			testmem_w32(r.mem, T_R4_A_VA + 4 * k, T_R4_A_RAW(k));
			testmem_w32(r.mem, T_R4_B_VA + 4 * k, T_R4_B_RAW(k));
		}
		kick(&r);
		CHECK(!sgxemu_last_error(r.e)[0], "%s: %s", cases[c].text, sgxemu_last_error(r.e));
		CHECK(testmem_r32(r.mem, T_PROBE_VA) == cases[c].r1, "%s: r1 0x%08x", cases[c].text,
		      testmem_r32(r.mem, T_PROBE_VA));
		CHECK(testmem_r32(r.mem, T_PROBE_VA + 4) == cases[c].r2, "%s: r2 0x%08x", cases[c].text,
		      testmem_r32(r.mem, T_PROBE_VA + 4));
		CHECK(testmem_r32(r.mem, T_PROBE_VA + 8) == cases[c].r4, "%s: r4 0x%08x", cases[c].text,
		      testmem_r32(r.mem, T_PROBE_VA + 8));
		CHECK(testmem_r32(r.mem, T_PROBE_VA + 12) == cases[c].r5, "%s: r5 0x%08x", cases[c].text,
		      testmem_r32(r.mem, T_PROBE_VA + 12));
		if (cases[c].st_a != T_R4_NO_STORE)
			CHECK(testmem_r32(r.mem, T_R4_A_VA + cases[c].st_a) == T_R4_ST0_RAW,
			      "%s: the first store at A + 0x%x", cases[c].text, cases[c].st_a);
		if (cases[c].st_b != T_R4_NO_STORE)
			CHECK(testmem_r32(r.mem, T_R4_B_VA + cases[c].st_b) == T_R4_ST1_RAW,
			      "%s: the second store at B + 0x%x", cases[c].text, cases[c].st_b);
		rig_close(&r);
	}
}

/* limm r0, #0x30000; limm r1, #0x600d0001; st.a.d r0, #0..5, r1 [moe]; wdf; fa440700; nop [end] */
static const uint32_t t_r4_st6[] = {
	0x00030000, 0xfc200000, 0x002d0001, 0xfc218000, 0x80000001, 0xf0220000,
	0x80000081, 0xf0220000, 0x80000101, 0xf0220000, 0x80000181, 0xf0220000,
	0x80000201, 0xf0220000, 0x80000281, 0xf0220000, 0x00000000, 0xf9200000,
	0x00000000, 0xfa440700, 0x00000000, 0xf8040140,
};
#define T_R4_ST6_MARK_RAW	0x600d0001u
#define T_R4_ST6_STORES		6u
#define T_R4_ST6_WORDS		(sizeof(t_r4_st6) / 4)
#define T_R4_STORE_WORDS	2u	/* a store's two words in t_r4_st6 */
#define T_R4_ST6_FIRST_STORE	4u	/* its word index */

static unsigned int r4_landed(struct rig *r)
{
	unsigned int n = 0;

	for (unsigned int i = 0; i < T_R4_ST6_STORES; i++) {
		n += testmem_r32(r->mem, T_PROBE_VA + 4 * i) == T_R4_ST6_MARK_RAW;
		testmem_w32(r->mem, T_PROBE_VA + 4 * i, 0);
	}
	return n;
}

/*
 * k4-lim6-a/b/c: limited KICK2 tasks of six stores with no reset between them land six, then
 * four (the shared ten), then none; 0x0b10 b16 stays set through the stall and clears once
 * the next KICK2 is refused
 */
static void test_round4_budget_kick(void)
{
	static const unsigned int want[] = { 6, 4, 0 };
	static const bool b16[] = { true, true, false };
	struct rig r;

	rig_open(&r, "a31-mp2");
	edm_setup(&r, t_r4_st6, T_R4_ST6_WORDS);
	for (unsigned int i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
		kick(&r);
		CHECK_EQ(r4_landed(&r), want[i], "KICK2 task's stores, no reset between");
		CHECK_EQ((sgxemu_read(r.e, T_CORE0_BANK + SGX544_CR_EDM_BUSY_A) &
			  SGX544_CR_EDM_BUSY_IDLE_RAW) != 0, b16[i], "0x0b10 b16");
	}
	CHECK(strstr(sgxemu_last_error(r.e), "eleventh"), "the stall: %s", sgxemu_last_error(r.e));
	rig_close(&r);
}

#define T_R4_TIMER_PERIODS	32u
#define T_R4_DOUTU1_UNLIMITED_RAW	(T_DOUTU1_RAW | T_DOUTU1_UNLIMITED_RAW)

/* the timer for T_R4_TIMER_PERIODS periods over t_r4_st6 cut to @stores stores; 0x0b10 */
static uint32_t r4_timer(unsigned int stores, uint32_t w1)
{
	struct rig r;
	uint32_t b10;

	rig_open(&r, "a31-mp2");
	edm_setup(&r, t_r4_st6, T_R4_STORE_WORDS * 2);
	put_prog(r.mem, T_CODE_VA + 4 * T_R4_ST6_FIRST_STORE, t_r4_st6 + T_R4_ST6_FIRST_STORE,
		 stores * T_R4_STORE_WORDS);
	put_prog(r.mem, T_CODE_VA + 4 * (T_R4_ST6_FIRST_STORE + stores * T_R4_STORE_WORDS),
		 t_r4_st6 + T_R4_ST6_FIRST_STORE + T_R4_ST6_STORES * T_R4_STORE_WORDS,
		 T_R4_ST6_WORDS - T_R4_ST6_FIRST_STORE - T_R4_ST6_STORES * T_R4_STORE_WORDS);
	put_launch_pds_w1(r.mem, T_EVENT_PDS_VA, 0, w1);
	sgxemu_write(r.e, T_CORE0_BANK + SGX_CR_EVENT_PDS_ENABLE, T_EVENT_ENABLE_TIMER);
	sgxemu_write(r.e, T_CORE0_BANK + SGX_CR_EVENT_TIMER, T_EVENT_TIMER_RAW);
	for (unsigned int i = 0; i < T_R4_TIMER_PERIODS; i++) {
		sgxemu_set_time(r.e, sgxemu_next_event_ns(r.e));
		sgxemu_run(r.e, T_RUN_INSNS);
	}
	b10 = sgxemu_read(r.e, T_CORE0_BANK + SGX544_CR_EDM_BUSY_A);
	rig_close(&r);
	return b10;
}

/*
 * t4-lim-st1/2/4, t4-unl-st2: limited timer tasks of one, two and four stores ran ten, five
 * and two times (0x0b10's count), b16 clear after; with the event program's DOUTU second word
 * b0 set the timer starts its task every period
 */
static void test_round4_budget_timer(void)
{
	static const struct { unsigned int stores, runs; } lim[] = { { 1, 10 }, { 2, 5 }, { 4, 2 } };
	uint32_t b10;

	for (unsigned int i = 0; i < sizeof(lim) / sizeof(lim[0]); i++) {
		b10 = r4_timer(lim[i].stores, T_DOUTU1_RAW);
		CHECK(FIELD_GET(SGX544_CR_EDM_BUSY_A_ENDS_MASK, b10) == lim[i].runs,
		      "limited timer task of %u stores: %u runs, want %u", lim[i].stores,
		      FIELD_GET(SGX544_CR_EDM_BUSY_A_ENDS_MASK, b10), lim[i].runs);
		CHECK_EQ(b10 & SGX544_CR_EDM_BUSY_IDLE_RAW, 0u, "0x0b10 b16 clear after them");
	}
	b10 = r4_timer(2, T_R4_DOUTU1_UNLIMITED_RAW);
	CHECK_EQ(FIELD_GET(SGX544_CR_EDM_BUSY_A_ENDS_MASK, b10), T_R4_TIMER_PERIODS,
		 "unlimited: a run every period");
	CHECK_EQ(b10 & SGX544_CR_EDM_BUSY_IDLE_RAW, SGX544_CR_EDM_BUSY_IDLE_RAW, "unlimited: b16 set");
}

/*
 * limm r0, #0x30000; limm r9, #1; ld.a.d r4, r0, #2 [moe]; wdf; imae r4, r4, #1, r9;
 * st.a.d r0, #2, r4 [moe]; st.a.d r0, #3, r7 [moe]; imae r7, r7, #1, r9; wdf; suspend
 */
static const uint32_t t_r4_sus[] = {
	0x00030000, 0xfc200000, 0x01200001, 0xfc200000, 0xa0800100, 0xe8230000,
	0x00000000, 0xf9200000, 0x80810089, 0xa8020000, 0x80000104, 0xf0220000,
	0x80000187, 0xf0220000, 0x80e1c089, 0xa8020000, 0x00000000, 0xf9200000,
	0x00000000, 0xfac80000,
};
#define T_R4_SUS_RUNS_MIN	1000u

/*
 * k4-sus-lim, k5-sus-reg: a limited KICK2 task ending in the suspend word runs again and
 * again from its first word (a memory count in word 2), r7 kept from run to run (word 3),
 * far past the ten operations; the EDM stays busy
 */
static void test_round4_suspend(void)
{
	struct sgxemu_stats s;
	struct rig r;
	uint32_t runs;

	rig_open(&r, "a31-mp2");
	edm_setup(&r, t_r4_sus, sizeof(t_r4_sus) / 4);
	kick(&r);
	runs = testmem_r32(r.mem, T_PROBE_VA + 8);
	sgxemu_get_stats(r.e, &s);
	CHECK(runs >= T_R4_SUS_RUNS_MIN, "the suspended task's runs: %u", runs);
	CHECK_EQ(testmem_r32(r.mem, T_PROBE_VA + 12), runs - 1, "r7 kept: the run count less one");
	CHECK_EQ(s.event_tasks, 1u, "one event task");
	CHECK(s.suspends + 1 >= runs, "the suspends counted: %llu", (unsigned long long)s.suspends);
	CHECK(sgxemu_busy(r.e), "the EDM still busy");
	CHECK_EQ(sgxemu_last_error(r.e)[0], 0, "no error");
	rig_close(&r);
}

int main(void)
{
	test_profiles();
	test_sgx535();
	test_identity_and_hang();
	test_banks();
	test_irq();
	test_omap_gate();
	test_virtual_parts();
	test_mmu();
	test_edm_store_rules();
	test_edm_local();
	test_edm_ten_ops();
	test_edm_no_fa44();
	test_edm_emit(1);
	test_edm_emit(0);
	test_edm_moe_and_h1();
	test_edm_ldr_forms();
	test_virtual_ldr_reach();
	test_edm_emit_rows(T_PDS_MOVS_DOUTU_RAW, 0, T_DOUTU1_UNLIMITED_RAW, T_EMIT_STORES);
	test_edm_emit_rows(T_PDS_MOVS_DOUTU_RAW, 0, 0, 10);
	test_edm_emit_rows(T_PDS_MOVS_DOUTU_SRC2_ROW1_RAW, 6, T_DOUTU1_UNLIMITED_RAW, T_EMIT_STORES);
	test_event_rows();
	test_event_inputs(false);
	test_event_inputs(true);
	test_event_input_master(true);
	test_event_input_master(false);
	test_event_tst();
	test_emit_doutd(0);
	test_emit_doutd(T_DOUTD_CTL_REG4_RAW);
	test_round2_usse();
	test_round3_doorbell();
	test_round3_dout_selects();
	test_round3_doutd_sa(true);
	test_round3_doutd_sa(false);
	test_round3_emit_operands();
	test_round3_timer();
	test_round3_usse();
	test_round4_ldst();
	test_round4_budget_kick();
	test_round4_budget_timer();
	test_round4_suspend();
	test_st_h1();
	test_region_clear();
	test_otpm_load_event();
	test_pctl_addr_b31();
	test_ta_stream_offsets();
	test_tex();
	test_tex_wide_formats();
	test_discard();
	test_depthf_text();
	test_depthf_task();
	test_depthf_render();
	test_pds_two_samples();
	test_hunt_locks();
	test_hunt_subword();
	test_hunt_pair();
	test_hunt_moe();
	test_hunt_byteops();
	test_hunt_stops();
	test_hunt_jit_quad();
	test_pbe_emits_task();
	test_pbe_emit_counts();
	test_ima32();
	printf("%d checks, %d failed\n", checks, failures);
	return failures ? 1 : 0;
}
