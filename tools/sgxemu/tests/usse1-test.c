// SPDX-License-Identifier: MIT
/* Copyright © 2026 Joseph Telaak */

/*
 * The USSE1 core's tests (src/usse1.c): words run in a task on the ce5300 profile, with the
 * registers, predicates, memory, register window and branches checked after, and the text
 * of each word checked against sgx-disasm's. The words come from
 * tools/usc/cleanroom-tests/ (*.enc.txt) and mesa/src/sgx/isa/tests/ (*.txt); the ones marked
 * "hand-assembled" were put together from sgx.xml's fields.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/sgxemu_int.h"
#include "../src/sgxemu_hw.h"
#include "../src/usse1.h"
#include "testmem.h"

#define T_CODE_VA		0x00010000u
#define T_DATA_VA		0x00030000u
#define T_BUDGET		64u
#define T_WORDS_MAX		16u
#define T_TEXT_BYTES		256u
#define T_F1_5			0x3fc00000u	/* 1.5f */
#define T_F1			0x3f800000u	/* 1.0f */
#define T_F2			0x40000000u	/* 2.0f */
#define T_F3			0x40400000u	/* 3.0f */
#define T_WINDOW_WORD		(SGX_CR_EVENT_PDS_DATA0 / 4)	/* 667: str/ldr's #667 */
#define W(lo, hi)		((uint64_t)(hi) << 32 | (lo))

static int failures, checks;

#define CHECK(cond, ...) do { \
	checks++; \
	if (!(cond)) { \
		failures++; \
		printf("FAIL %s:%d: ", __func__, __LINE__); \
		printf(__VA_ARGS__); \
		printf("\n"); \
	} \
} while (0)

#define CHECK_EQ(got, want, what) CHECK((got) == (want), "%s: 0x%08x, want 0x%08x", what, \
					  (unsigned int)(got), (unsigned int)(want))

/* the words the tests run */
static const uint64_t NOP_END = W(0x00000000, 0xf8040140);		/* nop [end] */
static const uint64_t LIMM_R0_4096 = W(0x00001000, 0xfc200000);	/* limm r0, #4096 */
static const uint64_t LIMM_R0_BIG = W(0x00145678, 0xfc204110);		/* limm r0, #305419896 */
static const uint64_t MOV_R0_R1 = W(0x20000080, 0x28010000);		/* mov r0, r1 */
static const uint64_t P0_MOV_R0_R1 = W(0x20000080, 0x29010000);	/* (p0) mov r0, r1 */
/* mov r4, r0 [rcnt rpt=4] */
static const uint64_t MOV_R4_R0_RPT4 = W(0x20800000, 0x28213000);
static const uint64_t MOV_O0_R15_END = W(0x20000780, 0x28050001);	/* mov o0, r15 [end] */
static const uint64_t AND_R0_R1_R2 = W(0x00000082, 0x50001000);
static const uint64_t OR_R0_R1_R2 = W(0x00000082, 0x50001008);
static const uint64_t AND_R5_R8_ROT = W(0x20bf8400, 0x50011430);	/* #65280 [rot=16] */
static const uint64_t AND_INV_R0_R1_1 = W(0x20000081, 0x50011800);	/* and.inv r0, r1, #1 */
static const uint64_t SHL_R0_R1_4 = W(0x20000084, 0x60011000);
static const uint64_t SHR_R0_R1_R2 = W(0x00000082, 0x68001000);
static const uint64_t ASR_R0_R1_3 = W(0x20000083, 0x68011008);
static const uint64_t ROL_R0_R1_8_ROT4 = W(0x20000088, 0x60011108);	/* rol r0, r1, #8 [rot=4] */
static const uint64_t TEST_AND_NE = W(0xa00c0000, 0x480b1281);		/* test.and.ne p0, #0, #0 */
static const uint64_t TEST_SHL_NEG = W(0x200cc09f, 0x48091489);	/* test.shl.neg p2, r1, #31 */
static const uint64_t TEST_FSUB_EQ = W(0x00038001, 0x48081181);	/* test.fsub.eq p0, r0, r1 */
static const uint64_t TESTMASK_LT = W(0x00138082, 0x780016a0);	/* .fsub.lt.dword r0, r1, r2 */
/* imae r0, r1, r2, r3 [t2=s16] */
static const uint64_t IMAE_S16 = W(0x00004103, 0xa8000040);
static const uint64_t IMA16_PLAIN = W(0x00004103, 0xa0000000);		/* ima16 r0, r1, r2, r3 */
static const uint64_t IMA32_PLAIN = W(0x00004103, 0xd0000000);		/* ima32 r0, r1, r2, r3 */
static const uint64_t BR_3 = W(0x00000003, 0xf8000040);
static const uint64_t BR_M2 = W(0x0003fffe, 0xf8000040);
static const uint64_t BR_3_LINK = W(0x00000003, 0xf8000240);
static const uint64_t LAPC = W(0x00000000, 0xf8000080);
static const uint64_t SETL_R3 = W(0x00000180, 0xf80000c0);
static const uint64_t SAVL_R5 = W(0x00a00000, 0xf8000100);
static const uint64_t SMLSI_1111 = W(0x01010101, 0xfa100000);		/* smlsi #1, #1, #1, #1 */
static const uint64_t SMLSI_SWZ = W(0x0004ffe4, 0xfa100001);		/* #0, #4, #-1, #0.xyzw */
static const uint64_t SETFC_11 = W(0x00000101, 0xfd100000);		/* setfc #1, #1 */
static const uint64_t SETFC_00 = W(0x00000000, 0xfd100000);		/* setfc #0, #0 */
static const uint64_t PHASI_128 = W(0x00000080, 0xfa440004);		/* phas.i #128, #4 */
static const uint64_t PHASI_EVENT = W(0x00000000, 0xfa440700);		/* phas.i #0, #0 [wait=7] */
/* phas.i #0, #0 [end wait=7] */
static const uint64_t PHASI_END = W(0x00000000, 0xfa4c0700);
static const uint64_t WDF = W(0x00000000, 0xf9200000);
/* ld.a.d pa0, pa0, #0 [moe] */
static const uint64_t LD_PA0_MOE = W(0xa0000000, 0xe8230084);
/* ld.a.d pa0, sa1, #4 [moe rpt=4] */
static const uint64_t LD_MOE_RPT4 = W(0xa0004200, 0xe8273084);

/* hand-assembled from sgx.xml (the fields named in each comment) */
/* xor r0, r1, r2: and's word in class 0b */
static const uint64_t XOR_R0_R1_R2 = W(0x00000082, 0x58001000);
/* rol r0, r1, #8: the word above with rot h6-10 = 0 */
static const uint64_t ROL_R0_R1_8 = W(0x20000088, 0x60011008);
/* limm r<n>, #v (v < 2^21): DN l21-27, I0 l0-20 */
#define LIMM(n, v)		W((uint32_t)(n) << 21 | (v), 0xfc200000)
/* (p0) limm r1, #7: LPRED h9-11 = 1 */
static const uint64_t P0_LIMM_R1_7 = W(0x00200007, 0xfc200200);
/* ba #3: TARGET l0-17 */
static const uint64_t BA_3 = W(0x00000003, 0xf8000000);
/* mov r8, r0 [rcnt rpt=2]: DN l21-27 = 8, count h12-15 = 1, rcnt h21 */
static const uint64_t MOV_R8_R0_RPT2 = W(0x21000000, 0x28211000);
/* smlsi #1, #1, #2, #1: V2 l8-15 = 2 */
static const uint64_t SMLSI_1121 = W(0x01010201, 0xfa100000);
/* ld.a.d r0, r1, #2 [moe]: BN l14-20 = 1, S1 #2 (bank 2, h17), MOE h21, the no-src2 pattern */
static const uint64_t LD_R0_R1_2_MOE = W(0xa0004100, 0xe8230000);
/* ld.a.d r4, r1, #0 [rpt=2]: DN 4, RPT h12-15 = 1 */
static const uint64_t LD_R4_R1_0_RPT2 = W(0xa0804000, 0xe8031000);
/* ld.a.d r0, r1, #1 [postinc moe]: POSTINC h9 */
static const uint64_t LD_R0_R1_1_POST = W(0xa0004080, 0xe8230200);
/* st.a.d r1, #3, r2 [moe]: sgxemu-test.c's T_ST_MOE with i = 3 */
static const uint64_t ST_R1_3_R2_MOE = W(0x80004182, 0xf0220000);
/* ldr r5, #667: A2N l0-6 = 27, AHI l14-20 = 5, bank 2 + A2E h16, DN 5 */
static const uint64_t LDR_R5_667 = W(0x20a1401b, 0xfe210000);
/* str #667, r4: S1N 4, the same address fields */
static const uint64_t STR_667_R4 = W(0x2001421b, 0xfe290000);
/* class 05 with h22 set and form 0: no form matches */
static const uint64_t NO_FORM = W(0x20000000, 0x28400000);

struct rig {
	struct testmem *mem;
	struct sgxemu *e;
};

static struct rig rig;

static void rig_irq(void *opaque, int level)
{
}

static void rig_log(void *opaque, const char *line)
{
	if (getenv("SGXEMU_TEST_VERBOSE"))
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

static void rig_open(void)
{
	const struct sgxemu_profile *p = sgxemu_profile_find("ce5300");
	const struct sgxemu_host h = {
		.opaque = &rig, .dma_read = rig_dma_read, .dma_write = rig_dma_write,
		.irq = rig_irq, .log = rig_log,
	};

	if (!p) {
		printf("no profile ce5300\n");
		exit(1);
	}
	rig.mem = calloc(1, sizeof(*rig.mem));
	if (!rig.mem) {
		printf("out of memory\n");
		exit(1);
	}
	rig.e = sgxemu_create(p, &h);
	if (!rig.e) {
		printf("sgxemu_create failed\n");
		exit(1);
	}
	testmem_map_identity(rig.mem);
	/* the EDM's directory list (BIF_BANK0's index 0) over the identity map, clocks on */
	rig.e->core[0].w[SGX_CR_BIF_DIR_LIST_BASE0 / 4] = TESTMEM_PD_PA;
	rig.e->clocks_on = true;
	if (getenv("SGXEMU_TEST_VERBOSE"))
		sgxemu_set_trace(rig.e, SGXEMU_TRACE_INSNS_FLAG);
}

static void task_reset(struct sgxemu_task *t)
{
	memset(t, 0, sizeof(*t));
	sgxemu_usse1_task_init(t);
	t->code_base = T_CODE_VA;
	t->pc = T_CODE_VA;
}

/* @n words at the code base, then nop [end]; true if the task ended without a stall */
static bool run(struct sgxemu_task *t, const uint64_t *w, unsigned int n)
{
	struct sgxemu *e = rig.e;
	unsigned int i;

	for (i = 0; i <= n && i < T_WORDS_MAX; i++) {
		uint64_t v = i < n ? w[i] : NOP_END;

		testmem_w32(rig.mem, T_CODE_VA + i * USSE1_INSN_BYTES, (uint32_t)v);
		testmem_w32(rig.mem, T_CODE_VA + i * USSE1_INSN_BYTES + 4, (uint32_t)(v >> 32));
	}
	e->err[0] = '\0';
	e->edm_wedged = false;
	t->pc = t->code_base;
	return sgxemu_usse1_run(e, t, T_BUDGET) && !e->edm_wedged && !e->err[0];
}

#define RUN(t, ...) run(t, (const uint64_t[]){ __VA_ARGS__ }, \
			sizeof((const uint64_t[]){ __VA_ARGS__ }) / sizeof(uint64_t))

static void check_text(uint64_t w, uint8_t fc, const char *want)
{
	char buf[T_TEXT_BYTES];

	sgxemu_usse1_format(w, fc, buf, sizeof(buf));
	CHECK(!strcmp(buf, want), "%08x %08x: '%s', want '%s'", (uint32_t)w, (uint32_t)(w >> 32),
	      buf, want);
}

/* ---- the tests -------------------------------------------------------------- */

static void test_limm(void)
{
	struct sgxemu_task t;

	task_reset(&t);
	CHECK(RUN(&t, LIMM_R0_4096), "limm ran: %s", rig.e->err);
	CHECK_EQ(t.r[0], 4096u, "limm r0, #4096");
	CHECK(RUN(&t, LIMM_R0_BIG), "limm ran: %s", rig.e->err);
	CHECK_EQ(t.r[0], 305419896u, "limm r0, #305419896");
}

static void test_mov(void)
{
	struct sgxemu_task t;

	task_reset(&t);
	t.r[1] = 0xabcd;
	CHECK(RUN(&t, MOV_R0_R1), "mov ran: %s", rig.e->err);
	CHECK_EQ(t.r[0], 0xabcdu, "mov r0, r1");
	for (unsigned int i = 0; i < 4; i++)
		t.r[i] = 0x100 + i;
	CHECK(RUN(&t, MOV_R4_R0_RPT4), "mov rpt ran: %s", rig.e->err);
	for (unsigned int i = 0; i < 4; i++)
		CHECK_EQ(t.r[4 + i], 0x100u + i, "mov r4, r0 [rcnt rpt=4]");
}

static void test_bitwise(void)
{
	struct sgxemu_task t;

	task_reset(&t);
	t.r[1] = 0xf0f0f0f0;
	t.r[2] = 0x0ff00ff0;
	t.r[8] = 0x12345678;
	CHECK(RUN(&t, AND_R0_R1_R2), "and: %s", rig.e->err);
	CHECK_EQ(t.r[0], 0x00f000f0u, "and r0, r1, r2");
	CHECK(RUN(&t, OR_R0_R1_R2), "or: %s", rig.e->err);
	CHECK_EQ(t.r[0], 0xfff0fff0u, "or r0, r1, r2");
	CHECK(RUN(&t, XOR_R0_R1_R2), "xor: %s", rig.e->err);
	CHECK_EQ(t.r[0], 0xff00ff00u, "xor r0, r1, r2");
	/* #65280 rotated left 16: 0xff000000 */
	CHECK(RUN(&t, AND_R5_R8_ROT), "and rot: %s", rig.e->err);
	CHECK_EQ(t.r[5], 0x12000000u, "and r5, r8, #65280 [rot=16]");
	t.r[1] = 0xff;
	CHECK(RUN(&t, AND_INV_R0_R1_1), "and.inv: %s", rig.e->err);
	CHECK_EQ(t.r[0], 0xfeu, "and.inv r0, r1, #1");
	t.r[1] = 0x80000011;
	t.r[2] = 4;
	CHECK(RUN(&t, SHL_R0_R1_4), "shl: %s", rig.e->err);
	CHECK_EQ(t.r[0], 0x00000110u, "shl r0, r1, #4");
	CHECK(RUN(&t, SHR_R0_R1_R2), "shr: %s", rig.e->err);
	CHECK_EQ(t.r[0], 0x08000001u, "shr r0, r1, r2");
	CHECK(RUN(&t, ASR_R0_R1_3), "asr: %s", rig.e->err);
	CHECK_EQ(t.r[0], 0xf0000002u, "asr r0, r1, #3");
	CHECK(RUN(&t, ROL_R0_R1_8), "rol: %s", rig.e->err);
	CHECK_EQ(t.r[0], 0x00001180u, "rol r0, r1, #8");
	/* #8 rotated left 4 is 128: a rotate by 0 mod 32 */
	CHECK(RUN(&t, ROL_R0_R1_8_ROT4), "rol rot: %s", rig.e->err);
	CHECK_EQ(t.r[0], 0x80000011u, "rol r0, r1, #8 [rot=4]");
}

static void test_test(void)
{
	struct sgxemu_task t;

	task_reset(&t);
	t.p[0] = true;
	CHECK(RUN(&t, TEST_AND_NE), "test.and: %s", rig.e->err);
	CHECK(!t.p[0], "test.and.ne p0, #0, #0: p0 set");
	t.r[1] = 1;
	CHECK(RUN(&t, TEST_SHL_NEG), "test.shl: %s", rig.e->err);
	CHECK(t.p[2], "test.shl.neg p2, r1, #31 with r1 = 1: p2 clear");
	t.r[1] = 2;
	CHECK(RUN(&t, TEST_SHL_NEG), "test.shl: %s", rig.e->err);
	CHECK(!t.p[2], "test.shl.neg p2, r1, #31 with r1 = 2: p2 set");
	t.r[0] = T_F1_5;
	t.r[1] = T_F1_5;
	CHECK(RUN(&t, TEST_FSUB_EQ), "test.fsub: %s", rig.e->err);
	CHECK(t.p[0], "test.fsub.eq p0, r0, r1 equal: p0 clear");
	t.r[1] = T_F2;
	CHECK(RUN(&t, TEST_FSUB_EQ), "test.fsub: %s", rig.e->err);
	CHECK(!t.p[0], "test.fsub.eq p0, r0, r1 unequal: p0 set");
	t.r[1] = T_F1;
	t.r[2] = T_F2;
	CHECK(RUN(&t, TESTMASK_LT), "testmask: %s", rig.e->err);
	CHECK_EQ(t.r[0], 0xffffffffu, "testmask.fsub.lt.dword 1 < 2");
	t.r[1] = T_F3;
	CHECK(RUN(&t, TESTMASK_LT), "testmask: %s", rig.e->err);
	CHECK_EQ(t.r[0], 0u, "testmask.fsub.lt.dword 3 < 2");
}

static void test_integer(void)
{
	struct sgxemu_task t;

	task_reset(&t);
	t.r[1] = 0x00010003;
	t.r[2] = 0x00020005;
	t.r[3] = 0x0000fffe;	/* -2 as s16 */
	CHECK(RUN(&t, IMAE_S16), "imae: %s", rig.e->err);
	CHECK_EQ(t.r[0], 13u, "imae r0, r1, r2, r3 [t2=s16]");
	t.r[3] = 0x00010007;
	CHECK(RUN(&t, IMA16_PLAIN), "ima16: %s", rig.e->err);
	CHECK_EQ(t.r[0], 22u, "ima16 r0, r1, r2, r3");
	t.r[1] = 0x00010000;
	t.r[2] = 0x00010000;
	t.r[3] = 5;
	CHECK(RUN(&t, IMA32_PLAIN), "ima32: %s", rig.e->err);
	CHECK_EQ(t.r[0], 5u, "ima32 r0, r1, r2, r3: the low word");
}

static void test_ldst(void)
{
	struct sgxemu_task t;

	task_reset(&t);
	for (unsigned int i = 0; i < 8; i++)
		testmem_w32(rig.mem, T_DATA_VA + 4 * i, 0xd0 + i);
	t.r[1] = T_DATA_VA;
	CHECK(RUN(&t, LD_R0_R1_2_MOE), "ld moe: %s", rig.e->err);
	CHECK_EQ(t.r[0], 0xd2u, "ld.a.d r0, r1, #2 [moe]: base + 2 * 4");
	CHECK(RUN(&t, LD_R4_R1_0_RPT2), "ld rpt: %s", rig.e->err);
	CHECK_EQ(t.r[4], 0xd1u, "ld.a.d r4, r1, #0 [rpt=2]: base + 4 (i + 1)");
	CHECK_EQ(t.r[5], 0xd2u, "ld.a.d r4, r1, #0 [rpt=2]: repeat 1");
	CHECK(RUN(&t, LD_R0_R1_1_POST), "ld postinc: %s", rig.e->err);
	CHECK_EQ(t.r[0], 0xd0u, "ld.a.d r0, r1, #1 [postinc moe]: the old base");
	CHECK_EQ(t.r[1], T_DATA_VA + 4, "ld.a.d r0, r1, #1 [postinc moe]: base + 4");
	t.pa[0] = T_DATA_VA + 12;
	CHECK(RUN(&t, LD_PA0_MOE), "ld pa: %s", rig.e->err);
	CHECK_EQ(t.pa[0], 0xd3u, "ld.a.d pa0, pa0, #0 [moe]");
	t.r[1] = T_DATA_VA;
	t.r[2] = 0xcafef00d;
	CHECK(RUN(&t, ST_R1_3_R2_MOE), "st moe: %s", rig.e->err);
	CHECK_EQ(testmem_r32(rig.mem, T_DATA_VA + 12), 0xcafef00du, "st.a.d r1, #3, r2 [moe]");
	/* moe with a repeat is not modeled (emu.py refuses it too): the task stops */
	CHECK(!RUN(&t, LD_MOE_RPT4), "ld.a.d pa0, sa1, #4 [moe rpt=4] ran");
	CHECK(strstr(rig.e->err, "moe and a repeat") != NULL, "moe rpt error: %s", rig.e->err);
}

static void test_flow(void)
{
	struct sgxemu_task t;

	task_reset(&t);
	CHECK(RUN(&t, BR_3, LIMM(0, 1), LIMM(0, 2), LIMM(1, 2)), "br: %s", rig.e->err);
	CHECK_EQ(t.r[0], 0u, "br #3 skips both");
	CHECK_EQ(t.r[1], 2u, "br #3 lands");
	/* ba #3: an instruction index from the code base */
	task_reset(&t);
	CHECK(RUN(&t, BA_3, LIMM(2, 7), NOP_END, LIMM(1, 3)), "ba: %s", rig.e->err);
	CHECK_EQ(t.r[1], 3u, "ba #3 lands");
	CHECK_EQ(t.r[2], 0u, "ba #3 skips");
	/* br [link] to 3, savl the link (1) to r5, lapc back to 1 */
	task_reset(&t);
	CHECK(RUN(&t, BR_3_LINK, LIMM(2, 5), NOP_END, SAVL_R5, LAPC), "link: %s", rig.e->err);
	CHECK_EQ(t.r[2], 5u, "lapc returns after the br");
	CHECK_EQ(t.r[5], 1u, "savl r5: the link as an instruction index");
	CHECK_EQ(t.link, T_CODE_VA + USSE1_INSN_BYTES, "br [link] sets the link");
	/* setl r3 (= 4) then lapc skips word 3 */
	task_reset(&t);
	CHECK(RUN(&t, LIMM(3, 4), SETL_R3, LAPC, LIMM(4, 7)), "setl: %s", rig.e->err);
	CHECK_EQ(t.r[4], 0u, "setl r3; lapc skips");
	/* br #-2 from 2 to 0: a loop that runs until the budget stops it */
	task_reset(&t);
	CHECK(!RUN(&t, LIMM(0, 1), WDF, BR_M2), "br #-2 loop ended");
	CHECK(strstr(rig.e->err, "budget") != NULL, "br #-2: %s", rig.e->err);
}

static void test_predicate(void)
{
	struct sgxemu_task t;

	task_reset(&t);
	t.r[0] = 1;
	t.r[1] = 2;
	t.p[0] = false;
	CHECK(RUN(&t, P0_MOV_R0_R1, P0_LIMM_R1_7), "pred: %s", rig.e->err);
	CHECK_EQ(t.r[0], 1u, "(p0) mov with p0 clear");
	CHECK_EQ(t.r[1], 2u, "(p0) limm with p0 clear");
	t.p[0] = true;
	CHECK(RUN(&t, P0_MOV_R0_R1, P0_LIMM_R1_7), "pred: %s", rig.e->err);
	CHECK_EQ(t.r[0], 2u, "(p0) mov with p0 set");
	CHECK_EQ(t.r[1], 7u, "(p0) limm with p0 set");
}

static void test_end(void)
{
	struct sgxemu_task t;

	task_reset(&t);
	t.r[15] = 0x5a5a;
	CHECK(RUN(&t, MOV_O0_R15_END, LIMM(0, 9)), "end: %s", rig.e->err);
	CHECK_EQ(t.o[0], 0x5a5au, "mov o0, r15 [end]");
	CHECK_EQ(t.r[0], 0u, "nothing runs after [end]");
	CHECK(RUN(&t, PHASI_END, LIMM(0, 9)), "phas.i end: %s", rig.e->err);
	CHECK_EQ(t.r[0], 0u, "phas.i [end] ends the task");
	CHECK(RUN(&t, PHASI_128, PHASI_EVENT), "phas.i: %s", rig.e->err);
	CHECK(t.has_phase1 && t.phase1 == T_CODE_VA, "phas.i #0: phase 1 at the code base");
	CHECK(t.ran_fa44, "phas.i #0, #0 [wait=7] marks the event start");
}

static void test_moe(void)
{
	struct sgxemu_task t;

	task_reset(&t);
	CHECK(t.fc == USSE1_FC_START_RAW, "task_init fc %u", t.fc);
	CHECK(RUN(&t, SMLSI_SWZ), "smlsi: %s", rig.e->err);
	CHECK(t.moe_inc[USSE1_SLOT_DST] == 0 && t.moe_inc[USSE1_SLOT_SRC0] == 4 &&
	      t.moe_inc[USSE1_SLOT_SRC1] == -1, "smlsi #0, #4, #-1: %d %d %d",
	      t.moe_inc[0], t.moe_inc[1], t.moe_inc[2]);
	CHECK(t.moe_swz[USSE1_SLOT_SRC2] && t.moe_sel[USSE1_SLOT_SRC2] == 0xe4,
	      "smlsi #0.xyzw: %d 0x%02x", t.moe_swz[3], t.moe_sel[3]);
	CHECK(RUN(&t, SMLSI_1111), "smlsi: %s", rig.e->err);
	CHECK(!t.moe_swz[USSE1_SLOT_SRC2] && t.moe_inc[USSE1_SLOT_SRC2] == 1,
	      "smlsi #1, #1, #1, #1 clears the swizzle");
	/* src1 steps by 2: r8 = r0, r9 = r2 */
	t.r[0] = 10;
	t.r[1] = 11;
	t.r[2] = 12;
	CHECK(RUN(&t, SMLSI_1121, MOV_R8_R0_RPT2), "smlsi mov: %s", rig.e->err);
	CHECK_EQ(t.r[8], 10u, "mov r8, r0 [rcnt rpt=2] repeat 0");
	CHECK_EQ(t.r[9], 12u, "mov r8, r0 [rcnt rpt=2] repeat 1 steps src1 by 2");
	CHECK(RUN(&t, SETFC_00), "setfc: %s", rig.e->err);
	CHECK(t.fc == 0, "setfc #0, #0: fc %u", t.fc);
	CHECK(RUN(&t, SETFC_11), "setfc: %s", rig.e->err);
	CHECK(t.fc == (USSE1_FC_EFO_F16_FLAG | USSE1_FC_C10_FLAG), "setfc #1, #1: fc %u", t.fc);
}

static void test_window(void)
{
	struct sgxemu_task t;

	task_reset(&t);
	t.r[4] = 0x13572468;
	CHECK(RUN(&t, STR_667_R4, LDR_R5_667), "str/ldr: %s", rig.e->err);
	CHECK_EQ(rig.e->core[0].w[T_WINDOW_WORD], 0x13572468u, "str #667, r4");
	CHECK_EQ(t.r[5], 0x13572468u, "ldr r5, #667");
}

static void test_unknown(void)
{
	struct sgxemu_task t;
	uint64_t before = rig.e->stats.unknown_insns;

	task_reset(&t);
	CHECK(!RUN(&t, NO_FORM), "a word with no form ran");
	CHECK(rig.e->stats.unknown_insns == before + 1, "unknown_insns not counted");
	CHECK(rig.e->edm_wedged, "an EDM task's stall wedges the EDM");
	check_text(NO_FORM, USSE1_FC_START_RAW, "no match: 2840000020000000");
}

/* sgx-disasm's text (the test files' lines) */
static void test_text(void)
{
	static const struct {
		uint64_t w;
		const char *text;
	} texts[] = {
		{ LIMM_R0_BIG, "limm r0, #305419896" },
		{ W(0x00600007, 0xfc280200), "(p0) limm sa3, #7" },
		{ W(0x000dbeef, 0xfca37150), "limm r0, #3735928559 [skipinv]" },
		{ MOV_R4_R0_RPT4, "mov r4, r0 [rcnt rpt=4]" },
		{ W(0x20800000, 0x28013000), "mov r4, r0 [mask=3]" },
		{ MOV_O0_R15_END, "mov o0, r15 [end]" },
		{ W(0xa0000000, 0x28a10002), "mov pa0, pa0 [skipinv rcnt]" },
		{ W(0xa0003f80, 0x28030000), "mov r0, #127" },
		{ W(0x50005a30, 0x28030380), "movc.nz.i32 r0, r1, c52, c48" },
		{ W(0x00004103, 0x28400180), "movc.gez.u8 r0, r1, r2, r3" },
		{ W(0x00004103, 0x28201580), "movc.nz.c10 r0, r1, r2, r3 [rcnt rpt=2]" },
		{ W(0x00000082, 0x50a03000), "and r0, r1, r2 [skipinv rcnt rpt=4]" },
		{ AND_R5_R8_ROT, "and r5, r8, #65280 [rot=16]" },
		{ AND_INV_R0_R1_1, "and.inv r0, r1, #1" },
		{ ROL_R0_R1_8_ROT4, "rol r0, r1, #8 [rot=4]" },
		{ W(0x70002809, 0x58021000), "xor r0, g16, sa9" },
		{ TEST_AND_NE, "test.and.ne p0, #0, #0" },
		{ TEST_SHL_NEG, "test.shl.neg p2, r1, #31" },
		{ W(0x00038001, 0x49881685), "(p0) test.fsub.lt p1, r0, r1 [skipinv]" },
		{ TESTMASK_LT, "testmask.fsub.lt.dword r0, r1, r2" },
		{ W(0x00138082, 0x7800f2a0), "testmask.fsub.ne.dword r0, r1, r2 [mask=15]" },
		{ IMAE_S16, "imae r0, r1, r2, r3 [t2=s16]" },
		{ W(0xb0004809, 0xa8020886), "imae.sgn pa0, pa1, #16, sa9 [t2=u32]" },
		{ W(0x00004103, 0xa9308728),
		  "imae r0, r1, r2, r3 [s0hi s1hi s2hi cout cin ci=i1 sat f2_15=5]" },
		{ W(0x00004103, 0xa13017b8),
		  "ima16 r0, r1, r2, -r3 [rpt=2 f1=s8 f2=o8 s1hi s2hi sat f2_15=3 dflag1]" },
		{ W(0x00004103, 0xd0008fd4), "ima32.sgn r0, sa1, r2, -r3 [hi=i1 cin=i2 negp]" },
		{ W(0x80004283, 0xd002f000), "ima32 r0, o1, #5, r3 [rpt=8]" },
		{ LD_MOE_RPT4, "ld.a.d pa0, sa1, #4 [moe rpt=4]" },
		{ W(0xa0004080, 0xe8250405), "ld.l.d r0, sa1, pa1 [drc=1 moe]" },
		{ W(0x20004100, 0xe8050804), "ld.t.d r0, sa1, r2" },
		{ W(0xb0004089, 0xf0240404), "st.l.d sa1, pa1, sa9 [moe]" },
		{ LD_R0_R1_2_MOE, "ld.a.d r0, r1, #2 [moe]" },
		{ LD_R4_R1_0_RPT2, "ld.a.d r4, r1, #0 [rpt=2]" },
		{ LD_R0_R1_1_POST, "ld.a.d r0, r1, #1 [postinc moe]" },
		{ ST_R1_3_R2_MOE, "st.a.d r1, #3, r2 [moe]" },
		{ W(0xd0808434, 0xe001452c),
		  "smp.2d.rdata.pcf.f16.bias r4, pa2, sa8, c52 [mask=0]" },
		{ W(0xe0808400, 0xe1011400), "(p0) smp.2d r4, r2, sa8" },
		{ W(0x00000005, 0xfd800040), "(!p0) br #5 [syncend]" },
		{ BR_M2, "br #-2" },
		{ BR_3_LINK, "br #3 [link]" },
		{ W(0x00001077, 0xf8000000), "ba #4215" },
		{ LAPC, "lapc" },
		{ SETL_R3, "setl r3" },
		{ SAVL_R5, "savl r5" },
		{ NOP_END, "nop [end]" },
		{ W(0x00000000, 0xf8000940), "nop [nosched]" },
		{ SMLSI_SWZ, "smlsi #0, #4, #-1, #0.xyzw" },
		{ W(0x0101c601, 0xfa100002), "smlsi #1, #1, #0.zyxw, #1" },
		{ SETFC_11, "setfc #1, #1" },
		{ W(0x00000000, 0xf8200001), "idf [drc=1]" },
		{ WDF, "wdf" },
		{ PHASI_EVENT, "phas.i #0, #0 [wait=7]" },
		{ PHASI_END, "phas.i #0, #0 [end wait=7]" },
		{ W(0x00000000, 0xfa440800), "phas.i #0, #0 [rate=1]" },
		{ PHASI_128, "phas.i #128, #4" },
		{ W(0xf0000184, 0xf9340406), "(p1) atst8 pa0, p0.nw, pa0, sa3, sa4 [end]" },
		{ W(0xf0008184, 0xfb340404), "(p1) depthf pa2, sa3, sa4 [end]" },
		{ LDR_R5_667, "ldr r5, #667" },
		{ STR_667_R4, "str #667, r4" },
	};

	for (unsigned int i = 0; i < sizeof(texts) / sizeof(texts[0]); i++)
		check_text(texts[i].w, USSE1_FC_START_RAW, texts[i].text);
}

int main(void)
{
	rig_open();
	test_limm();
	test_mov();
	test_bitwise();
	test_test();
	test_integer();
	test_ldst();
	test_flow();
	test_predicate();
	test_end();
	test_moe();
	test_window();
	test_unknown();
	test_text();
	sgxemu_destroy(rig.e);
	free(rig.mem);
	printf("usse1: %d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
