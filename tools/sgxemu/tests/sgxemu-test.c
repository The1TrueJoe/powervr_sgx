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
#define T_PDS_MOVS_DOUTU_RAW	0x07000185u	/* MOVS DS0[0] → DOUTU */
#define T_PDS_HALT_RAW		0xaf000000u
#define T_RUN_INSNS		100000u
#define T_ST_MOE_LO(i)		(0x80004002u | (uint32_t)(i) << 7)	/* st.a.d r1, #i, r2 [moe] */
#define T_ST_MOE_HI		0xf0220000u
#define T_CLOCK_WRITE_4020	0x2aau
#define T_CLOCK_WRITE_4004	0xau
#define T_RESET_PULSE_RAW	0x57fu
#define T_A31_CORES		2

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
static void put_launch_pds(struct testmem *m, uint32_t va, uint32_t entry_bytes)
{
	const uint32_t w[] = {
		T_CODE_BASE_KERNEL | (entry_bytes / T_INSN_BYTES) << 4, T_DOUTU1_RAW, 0, 0,
		T_PDS_MOVS_DOUTU_RAW, T_PDS_HALT_RAW,
	};
	put_prog(m, va, w, sizeof(w) / sizeof(w[0]));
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
	put_launch_pds(r.mem, T_EMIT_PDS_VA, T_WORKER_OFF_BYTES);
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

/* ---- ima32 (usse2-isa.md "ima32 is dst = src0 x src1 + src2", I1-I3, I7) - */

#define T_LIMM_HI		0xfc200000u
#define T_LIMM_LO(reg, imm)	((uint32_t)(reg) << 21 | (uint32_t)(imm))	/* limm rN, #imm */
#define T_IMA32_LO		0x00600082u	/* ima32 r3, r0, r1, r2 [skipinv] */
#define T_IMA32_HI		0xd0800000u
#define T_IMA32_S2NEG_FLAG	BIT(7)		/* h7 */
#define T_NOP_END_HI		0xf8040140u
#define T_IMA32_BUDGET		8u

static void test_ima32(void)
{
	static const struct { uint32_t r0, r1, r2, hi, want; } runs[] = {
		{ 3, 5, 7, T_IMA32_HI, 22 },				/* I1 */
		{ 3, 5, 7, T_IMA32_HI | T_IMA32_S2NEG_FLAG, 8 },	/* I2 */
		{ 0x10000, 3, 0, T_IMA32_HI, 0x30000 },			/* I3 */
		{ 3, 0x10000, 0, T_IMA32_HI, 0 },			/* I7 */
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

int main(void)
{
	test_profiles();
	test_sgx535();
	test_identity_and_hang();
	test_banks();
	test_irq();
	test_omap_gate();
	test_mmu();
	test_edm_store_rules();
	test_edm_ten_ops();
	test_edm_no_fa44();
	test_edm_emit(1);
	test_edm_emit(0);
	test_tex();
	test_discard();
	test_ima32();
	printf("%d checks, %d failed\n", checks, failures);
	return failures ? 1 : 0;
}
