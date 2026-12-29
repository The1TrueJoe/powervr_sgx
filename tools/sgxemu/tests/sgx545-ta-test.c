// SPDX-License-Identifier: MIT
/* Copyright © 2026 Joseph Telaak */

/*
 * The SGX545's TA (src/sgx545_ta.c) on the ce5300 profile: a hand-built VDM stream with a
 * state entry (its PDS program DMAs a TA state block into the attributes, its USSE1 task
 * emits it), draws (the vertex PDS program fetches a position by index and starts the
 * vertex task, whose emits hand it on) and the terminate entry. Checked: the scene's
 * triangles (window positions, ISP and PDS words, tile box, facing), a culled triangle,
 * a strip, and EVENT_STATUS b13 (TA_FINISHED) after each kick.
 *
 * The PDS words are hand-assembled from mesa/src/sgx/pds/sgx_pds.xml's fields, in the forms
 * mesa/src/gallium/winsys/sgx/drm/sgx_frame.c builds (state_block, vdm_fetch); the USSE1
 * words are mesa/src/sgx/compiler/usse1/sgx_fixed_words.h's (state_emit, VS_EPILOGUE).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/sgxemu_int.h"
#include "../src/sgxemu_hw.h"
#include "../src/sgx545.h"
#include "testmem.h"

#define W(lo, hi)		((uint64_t)(hi) << 32 | (lo))

/* where the test puts things (device address = physical, testmem.h) */
#define T_VDM_VA		0x00100000u
#define T_STATE_PDS_VA		0x00110000u
#define T_STATE2_PDS_VA		0x00110100u
#define T_HALT_PDS_VA		0x00110200u
#define T_BLOCK_VA		0x00111000u
#define T_BLOCK2_VA		0x00111100u
#define T_VERTEX_PDS_VA		0x00120000u
#define T_VERTICES_VA		0x00130000u
#define T_INDEX_VA		0x00140000u
#define T_CODE_BASE_VA		0x00200000u
#define T_STATE_CODE_OFF	0x0800u
#define T_VERTEX_CODE_OFF	0x1000u
#define T_INSN_BYTES		8u
#define T_VERTEX_STRIDE		16u
/* the screen: 128 x 64, four by two 32-px scene tiles */
#define T_SCREEN_W		128u
#define T_SCREEN_H		64u

/* the TA's registers (core.usasm's TA_TE table) */
#define T_CR_TA_KICK		0x0200u
#define T_CR_TA_VDM		0x0238u
#define T_CR_TA_SCREEN		0x0248u
#define T_EVENT_TA_FINISHED	BIT(13)

/* VDM words (vdm.xml) */
#define T_VDM_STATE		(2u << 29)
#define T_VDM_TERMINATE		(3u << 29)
#define T_VDM_DRAW		(4u << 29)
#define T_VDM_END		(6u << 29)
#define T_VDM_ROWS_SHIFT	26
#define T_VDM_KIND_TA_BLOCK	(0x20224u << 8)
#define T_VDM_PRIM_SHIFT	26
#define T_VDM_PRIM_STRIP	3u
#define T_VDM_UNKNOWN_22_23	(3u << 22)
#define T_VDM_BATCH_16		(15u << 28)
#define T_VDM_MAX_INDEX		0x3fffffu
#define T_VDM_OUT_SIZE_SHIFT	24	/* ceil(output dwords / 4) */
#define T_VDM_N_MIN3_SHIFT	22
#define T_VDM_IN_SIZE_SHIFT	7	/* ceil(input bytes / 16) */
#define T_VDM_W5(rows)		(1u << T_VDM_OUT_SIZE_SHIFT | 3u << T_VDM_N_MIN3_SHIFT | \
				 1u << T_VDM_IN_SIZE_SHIFT | (rows))
#define T_VDM_ATTR_SIZE(dw)	(((dw) + 3) / 4)
#define T_VDM_PDS_ADDR(va)	((va) >> 4)
#define T_SCREEN_H_SHIFT	16	/* 0x0248: (h - 1) << 16 | (w - 1) */

/* the PDS words (sgx_pds.xml): see the top */
#define PDS_HALT		0xaf000000u	/* halt */
#define PDS_TST_DS0_0		0x87000000u	/* tst ds0[0] */
#define PDS_TST_DS0_2		0x87040000u	/* tst ds0[2] */
#define PDS_BRA_P0_6		0x90000006u	/* (p0) bra #6 */
/* movs doutd: r1 = 0, selects 0 1 0 0 (state_block's first DMA) */
#define PDS_DOUTD_R1_0		0x07000203u
#define PDS_DOUTD_R1_1		0x07040203u	/* the same, r1 = 1 */
/* movs doutu: r1 = 2, selects 0 1 2 0 */
#define PDS_DOUTU_R1_2		0x07080305u
/* mul16 ds1[0x32], in0, ds1[0]: DST U 0x72, SRC2 S2 0, SRC1 S1 0x80 (in0) */
#define PDS_MUL16_IDX		0x67800072u
/* movs.x2.s27 doutd: r1 = 0, r2 = 0x19, selects 0 1 2 2 (address + ds1[0x32]) */
#define PDS_DOUTD_FETCH		0x2f032343u
/* movs.cc3 doutu: r1 = 1, selects 0 1 3 3 (the vertex fetch's closing DOUTU) */
#define PDS_DOUTU_CC3_R1_1	0x030403e5u
/* DOUTD control (doutd-ctrl): dwords - 1, reg b8-21, kind b22-24, secondary b25 */
#define PDS_DOUTD_REG_SHIFT	8
#define PDS_DOUTD_KIND_SHIFT	22
#define PDS_DOUTD_SEC_SHIFT	25
#define PDS_DOUTD_CTRL(n, reg, kind, sec) \
	(((uint32_t)(n) - 1) | (uint32_t)(reg) << PDS_DOUTD_REG_SHIFT | \
	 (uint32_t)(kind) << PDS_DOUTD_KIND_SHIFT | (uint32_t)(sec) << PDS_DOUTD_SEC_SHIFT)
/* DOUTU word 0: base 0, offset / 8 at b4-21 */
#define PDS_DOUTU_OFF_SHIFT	4
#define PDS_DOUTU_W0(off)	(((uint32_t)(off) / T_INSN_BYTES) << PDS_DOUTU_OFF_SHIFT)

/* the USSE1 words (sgx_fixed_words.h) */
static const uint64_t PHASI_WAIT7 = W(0x00000000, 0xfa440700);	/* phas.i #0, #0 [wait=7] */
/* mov o0, pa0 [skipinv rcnt rpt=<n>]: state_emit's, rpt - 1 in h12-15 */
#define MOV_RPT_SHIFT		12
#define MOV_O0_PA0(n)		W(0xa0000000, 0x28a10001u | ((uint32_t)(n) - 1) << MOV_RPT_SHIFT)
static const uint64_t EMIT_T3 = W(0xa0000000, 0xfb23c000);	/* emit.t3 r0, #0, #0 */
/* emit.t1 o0, #0, #0 [end f3_20] */
static const uint64_t EMIT_T1_O0_END = W(0xa0200000, 0xfb2f4000);
/* emit.t3 r0, #0, #0 [end f12 f10]: a vertex program's phase 0 end */
static const uint64_t EMIT_T3_END = W(0xa0000000, 0xfb27d400);
/* emit.t1 r0, #0, #0 [end f12 f10 f3_20]: VS_EPILOGUE */
static const uint64_t EMIT_T1_END = W(0xa0200000, 0xfb275400);
/* phas.i #<pc>, #0: vs_xy's first word with pc l0-17 */
#define PHASI_PC(pc)		W((uint32_t)(pc), 0xfa440000)

/* the state block (STATE.md section 3) */
#define BLK_ISPA		0x00a00010u
#define BLK_ISPB		0x00000000u
#define BLK_PDS0		0x00001000u
#define BLK_PDS1		0x00002000u
#define BLK_PDS2		0x00003000u
#define BLK_OUTSEL		0x00043000u	/* 4 output dwords, a draw */
#define BLK_MTE			0x01555620u	/* the draw constant, no cull */
#define BLK_MTE_CULL_CW		(BLK_MTE | 1u)
#define BLK_HDR			0x5543u		/* ISPA ISPB PDS VIEWPORT OUTSEL MTE TSP */
#define BLK_HDR_MTE		0x1000u
#define BLK_DWORDS		15u
#define F32_0			0x00000000u
#define F32_HALF		0x3f000000u
#define F32_M_HALF		0xbf000000u
#define F32_1			0x3f800000u
#define F32_16			0x41800000u
#define F32_32			0x42000000u
#define F32_64			0x42800000u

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
#define CHECK_F(got, want, what) CHECK((got) == (want), "%s: %g, want %g", what, \
				       (double)(got), (double)(want))

struct rig {
	struct testmem *mem;
	struct sgxemu *e;
	uint32_t vdm;			/* the next VDM word's address */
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
	/* every requestor on directory list 0 (BIF_BANK0 = 0) over the identity map */
	rig.e->core[0].w[SGX_CR_BIF_DIR_LIST_BASE0 / 4] = TESTMEM_PD_PA;
	rig.e->core[0].w[SGX_CR_USE_CODE_BASE_0 / 4] =
		T_CODE_BASE_VA >> SGX545_USE_CODE_BASE_UNIT_SHIFT;
	rig.e->core[0].w[T_CR_TA_SCREEN / 4] =
		(T_SCREEN_H - 1) << T_SCREEN_H_SHIFT | (T_SCREEN_W - 1);
	rig.e->clocks_on = true;
	if (getenv("SGXEMU_TEST_VERBOSE"))
		sgxemu_set_trace(rig.e, SGXEMU_TRACE_INSNS_FLAG | SGXEMU_TRACE_TASKS_FLAG);
}

static void put_words(uint32_t va, const uint32_t *w, unsigned int n)
{
	for (unsigned int i = 0; i < n; i++)
		testmem_w32(rig.mem, va + 4 * i, w[i]);
}

static void put_code(uint32_t off, const uint64_t *w, unsigned int n)
{
	for (unsigned int i = 0; i < n; i++) {
		uint32_t va = T_CODE_BASE_VA + off + i * T_INSN_BYTES;

		testmem_w32(rig.mem, va, (uint32_t)w[i]);
		testmem_w32(rig.mem, va + 4, (uint32_t)(w[i] >> 32));
	}
}

/*
 * A state program as state_block() writes it: two optional DMAs (the second empty), then
 * the state task. Data rows: DS0 0-5 (the block's address, its DMA control, 0, 0, the
 * DOUTU word, 0), DS1 0.
 */
static void put_state_pds(uint32_t va, uint32_t block, unsigned int dwords)
{
	const uint32_t w[] = {
		block, PDS_DOUTD_CTRL(dwords, 0, 1, 1), 0, 0,
		0, 0, 0, 0,
		PDS_DOUTU_W0(T_STATE_CODE_OFF), 0, 0, 0,
		PDS_TST_DS0_0, PDS_BRA_P0_6, PDS_DOUTD_R1_0,
		PDS_TST_DS0_2, PDS_BRA_P0_6, PDS_DOUTD_R1_1,
		PDS_DOUTU_R1_2, PDS_HALT,
	};

	put_words(va, w, sizeof(w) / sizeof(w[0]));
}

#define T_STATE_ROWS		3u
#define T_VERTEX_ROWS		2u

static void setup(void)
{
	/* the state task: state_emit for 15 dwords, its op0xd6 left out (see the report) */
	const uint64_t state[] = { PHASI_WAIT7, MOV_O0_PA0(BLK_DWORDS), EMIT_T3, EMIT_T1_O0_END };
	/* a vertex program: position to o0-o3, phase 0's emit.t3, phase 1's emit.t1 */
	const unsigned int ph1 = (T_VERTEX_CODE_OFF / T_INSN_BYTES) + 3;
	const uint64_t vertex[] = {
		PHASI_PC(ph1), MOV_O0_PA0(4), EMIT_T3_END, PHASI_WAIT7, EMIT_T1_END,
	};
	/* the vertex fetch as vdm_fetch() writes it: data DS0 0-3, DS1 0 = the stride */
	const uint32_t fetch[] = {
		T_VERTICES_VA, PDS_DOUTD_CTRL(4, 0, 0, 0), T_VERTEX_STRIDE, 0,
		PDS_DOUTU_W0(T_VERTEX_CODE_OFF), 0, 0, 0,
		PDS_MUL16_IDX, PDS_DOUTD_FETCH, PDS_DOUTU_CC3_R1_1, PDS_HALT,
	};
	/* viewport: x = 64 x + 64, y = 32 y + 32, z = z / 2 + 1/2 */
	const uint32_t block[BLK_DWORDS] = {
		BLK_HDR, BLK_ISPA, BLK_ISPB, BLK_PDS0, BLK_PDS1, BLK_PDS2,
		F32_64, F32_64, F32_32, F32_32, F32_HALF, F32_HALF,
		BLK_OUTSEL, BLK_MTE, 0,
	};
	const uint32_t block2[2] = { BLK_HDR_MTE, BLK_MTE_CULL_CW };
	/* clip positions, w = 1: window (32, 16), (96, 16), (32, 48), (96, 48) */
	const uint32_t vtx[] = {
		F32_M_HALF, F32_M_HALF, F32_0, F32_1,
		F32_HALF, F32_M_HALF, F32_0, F32_1,
		F32_M_HALF, F32_HALF, F32_0, F32_1,
		F32_HALF, F32_HALF, F32_0, F32_1,
	};
	const uint32_t halt = PDS_HALT;
	/* 16-bit indices: 0 1 2 | 0 2 1 | 0 1 2 3 */
	const uint32_t idx[] = { 0x00010000, 0x00000002, 0x00010002, 0x00010000, 0x00030002 };

	put_code(T_STATE_CODE_OFF, state, sizeof(state) / sizeof(state[0]));
	put_code(T_VERTEX_CODE_OFF, vertex, sizeof(vertex) / sizeof(vertex[0]));
	put_words(T_VERTEX_PDS_VA, fetch, sizeof(fetch) / sizeof(fetch[0]));
	put_words(T_BLOCK_VA, block, BLK_DWORDS);
	put_words(T_BLOCK2_VA, block2, 2);
	put_words(T_VERTICES_VA, vtx, sizeof(vtx) / sizeof(vtx[0]));
	put_words(T_HALT_PDS_VA, &halt, 1);
	put_words(T_INDEX_VA, idx, sizeof(idx) / sizeof(idx[0]));
	put_state_pds(T_STATE_PDS_VA, T_BLOCK_VA, BLK_DWORDS);
	put_state_pds(T_STATE2_PDS_VA, T_BLOCK2_VA, 2);
}

/* ---- the VDM stream ------------------------------------------------------- */

static void vdm_begin(void)
{
	rig.vdm = T_VDM_VA;
}

static void vdm_word(uint32_t v)
{
	testmem_w32(rig.mem, rig.vdm, v);
	rig.vdm += 4;
}

static void vdm_state(uint32_t pds, unsigned int rows, unsigned int dwords)
{
	vdm_word(T_VDM_STATE | T_VDM_PDS_ADDR(pds));
	vdm_word((uint32_t)rows << T_VDM_ROWS_SHIFT | T_VDM_KIND_TA_BLOCK |
		 T_VDM_ATTR_SIZE(dwords));
}

/* a draw of @count 16-bit indices from @first (an index-list position) */
static void vdm_draw(uint32_t prim, unsigned int first, unsigned int count)
{
	vdm_word(T_VDM_DRAW | prim << T_VDM_PRIM_SHIFT | T_VDM_UNKNOWN_22_23 | count);
	vdm_word(T_INDEX_VA + 2 * first);
	vdm_word(T_VDM_BATCH_16);
	vdm_word(T_VDM_MAX_INDEX);
	vdm_word(T_VDM_PDS_ADDR(T_VERTEX_PDS_VA));
	vdm_word(T_VDM_W5(T_VERTEX_ROWS));
}

static void vdm_end(void)
{
	vdm_word(T_VDM_TERMINATE | T_VDM_PDS_ADDR(T_HALT_PDS_VA));
	vdm_word(0);
	vdm_word(T_VDM_END);
}

/* the kick as ta.usasm makes it: 0x0238 the stream, 0x0200 = 1; then the TA runs */
static bool kick(void)
{
	struct sgxemu *e = rig.e;

	e->err[0] = '\0';
	e->core[0].w[SGX_CR_EVENT_STATUS / 4] = 0;
	e->core[0].w[T_CR_TA_VDM / 4] = T_VDM_VA;
	CHECK(sgxemu_ta545_write(e, 0, T_CR_TA_KICK, 1), "the TA takes 0x0200");
	CHECK_EQ(e->core[0].w[T_CR_TA_KICK / 4], 1u, "0x0200 as written");
	CHECK(sgxemu_ta545_pending(e), "a kick is pending");
	sgxemu_ta545_run(e);
	CHECK(!sgxemu_ta545_pending(e), "the kick ran");
	CHECK(!e->err[0], "the TA stopped: %s", e->err);
	CHECK(e->core[0].w[SGX_CR_EVENT_STATUS / 4] & T_EVENT_TA_FINISHED,
	      "EVENT_STATUS 0x%08x has TA_FINISHED", e->core[0].w[SGX_CR_EVENT_STATUS / 4]);
	return !e->err[0];
}

static void check_vtx(const struct sgxemu_ta_vtx *v, float x, float y, const char *what)
{
	CHECK(v->x == x && v->y == y && v->z == 0.5f && v->rhw == 1.0f,
	      "%s: (%g, %g, %g, %g), want (%g, %g, 0.5, 1)", what, (double)v->x, (double)v->y,
	      (double)v->z, (double)v->rhw, (double)x, (double)y);
}

/* ---- the tests ------------------------------------------------------------ */

static void test_triangle(void)
{
	const struct sgxemu_ta_scene *s;
	const struct sgxemu_ta_prim *p;
	struct sgxemu_stats st0, st1;

	sgxemu_get_stats(rig.e, &st0);
	vdm_begin();
	vdm_state(T_STATE_PDS_VA, T_STATE_ROWS, BLK_DWORDS);
	vdm_draw(0, 0, 3);
	vdm_end();
	if (!kick())
		return;
	sgxemu_get_stats(rig.e, &st1);
	CHECK_EQ(st1.ta_kicks - st0.ta_kicks, 1u, "TA kicks");
	CHECK_EQ(st1.ta_triangles - st0.ta_triangles, 1u, "triangles binned");
	/* the state task and three vertex tasks */
	CHECK_EQ(st1.vertex_tasks - st0.vertex_tasks, 4u, "TA tasks");
	s = sgxemu_ta545_scene(rig.e);
	CHECK(s != NULL, "a scene");
	if (!s)
		return;
	CHECK(s->closed, "the terminate entry closed the scene");
	CHECK_EQ(s->n, 1u, "triangles in the scene");
	if (s->n < 1)
		return;
	p = &s->prim[0];
	check_vtx(&p->v[0], 32.0f, 16.0f, "v0");
	check_vtx(&p->v[1], 96.0f, 16.0f, "v1");
	check_vtx(&p->v[2], 32.0f, 48.0f, "v2");
	CHECK_EQ(p->ispa, BLK_ISPA, "ISPA");
	CHECK_EQ(p->ispb, BLK_ISPB, "ISPB");
	CHECK_EQ(p->pds[0], BLK_PDS0, "PDS word 0");
	CHECK_EQ(p->pds[1], BLK_PDS1, "PDS word 1");
	CHECK_EQ(p->pds[2], BLK_PDS2, "PDS word 2");
	CHECK_EQ(p->nsets, 0u, "sets");
	/* x 32-96 is tiles 1-3, y 16-48 tiles 0-1 */
	CHECK_EQ(p->tx0, 1u, "tile x0");
	CHECK_EQ(p->tx1, 3u, "tile x1");
	CHECK_EQ(p->ty0, 0u, "tile y0");
	CHECK_EQ(p->ty1, 1u, "tile y1");
	/* clockwise in memory (y down) */
	CHECK(p->back, "the triangle is clockwise in memory");
}

static void test_cull(void)
{
	const struct sgxemu_ta_scene *s;

	sgxemu_ta545_drawn(rig.e);
	vdm_begin();
	vdm_state(T_STATE2_PDS_VA, T_STATE_ROWS, 2);
	vdm_draw(0, 0, 3);	/* 0 1 2: clockwise in memory, culled */
	vdm_draw(0, 3, 3);	/* 0 2 1: kept */
	vdm_end();
	if (!kick())
		return;
	s = sgxemu_ta545_scene(rig.e);
	CHECK(s && s->n == 1, "one triangle after the cull: %u", s ? (unsigned int)s->n : 0u);
	if (!s || s->n != 1)
		return;
	CHECK(!s->prim[0].back, "the kept one is counter-clockwise in memory");
	check_vtx(&s->prim[0].v[1], 32.0f, 48.0f, "kept v1");
	/* every group is sticky: the first block's ISPA and PDS words still hold */
	CHECK_EQ(s->prim[0].ispa, BLK_ISPA, "sticky ISPA");
	CHECK_EQ(s->prim[0].pds[0], BLK_PDS0, "sticky PDS word 0");
}

static void test_strip(void)
{
	const struct sgxemu_ta_scene *s;

	sgxemu_ta545_drawn(rig.e);
	vdm_begin();
	vdm_state(T_STATE_PDS_VA, T_STATE_ROWS, BLK_DWORDS);	/* MTE: no cull again */
	vdm_draw(T_VDM_PRIM_STRIP, 6, 4);
	vdm_end();
	if (!kick())
		return;
	s = sgxemu_ta545_scene(rig.e);
	CHECK(s && s->n == 2, "two strip triangles: %u", s ? (unsigned int)s->n : 0u);
	if (!s || s->n != 2)
		return;
	check_vtx(&s->prim[0].v[0], 32.0f, 16.0f, "strip 0 v0");
	check_vtx(&s->prim[0].v[2], 32.0f, 48.0f, "strip 0 v2");
	/* the second: 2 1 3, GL's order, the same winding as the first */
	check_vtx(&s->prim[1].v[0], 32.0f, 48.0f, "strip 1 v0");
	check_vtx(&s->prim[1].v[1], 96.0f, 16.0f, "strip 1 v1");
	check_vtx(&s->prim[1].v[2], 96.0f, 48.0f, "strip 1 v2");
	CHECK(s->prim[0].back == s->prim[1].back, "the strip's triangles face the same way");
}

int main(void)
{
	rig_open();
	setup();
	test_triangle();
	test_cull();
	test_strip();
	sgxemu_destroy(rig.e);
	free(rig.mem);
	printf("sgx545-ta: %d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
