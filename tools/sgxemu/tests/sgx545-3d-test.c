// SPDX-License-Identifier: MIT
/* Copyright © 2026 Joseph Telaak */

/*
 * The SGX545's 3D (src/sgx545_3d.c, pds_sgx545.c, sgx545_tex.c, usse1_smp.c) on the ce5300
 * profile: a transfer that clears four tiles, a flat-colored triangle, a depth-tested pair
 * and one smp. The scenes are built by hand and handed over with sgxemu_3d545_set_scene()
 * (the TA is not involved). The words are hand-assembled: the PDS ones from docs/PDS.md's
 * fields, the USSE1 ones from docs/STATE.md (the end-of-tile program) and docs/ISA.md
 * (limm, mov, smp), as usse1-test.c has them.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/sgxemu_int.h"
#include "../src/sgxemu_hw.h"
#include "../src/sgx545.h"
#include "../src/sgx545_3d.h"
#include "../src/usse1.h"
#include "../src/usse2_jit.h"
#include "testmem.h"

#define W(lo, hi)		((uint64_t)(hi) << 32 | (lo))

/* where things go in the test memory (identity-mapped) */
#define T_PDS_BASE		0x00040000u	/* 0x0ab8 */
#define T_BG_PDS		(T_PDS_BASE + 0x000u)
#define T_TRI_A_PDS		(T_PDS_BASE + 0x100u)
#define T_TRI_B_PDS		(T_PDS_BASE + 0x200u)
#define T_PE_PDS		(T_PDS_BASE + 0x300u)
#define T_REQ_BASE		0x00050000u	/* 0x0cac */
#define T_BG_BLOCK		(T_REQ_BASE + 0x100u)
#define T_CODE_VA		0x00060000u	/* code base 0 */
#define T_BG_PROG		(T_CODE_VA + 0x000u)
#define T_TRI_A_PROG		(T_CODE_VA + 0x040u)
#define T_TRI_B_PROG		(T_CODE_VA + 0x080u)
#define T_EOT_PROG		(T_CODE_VA + 0x100u)
#define T_SMP_PROG		(T_CODE_VA + 0x200u)
#define T_TEX_VA		0x00070000u
#define T_TARGET_VA		0x00100000u
#define T_TARGET_W		64u		/* two tiles across */
#define T_TARGET_H		32u		/* two tiles down */
#define T_TARGET_BYTES		(T_TARGET_W * T_TARGET_H * 4u)
#define T_LAST_TILE		1u
#define T_BUDGET		64u

/* the 3D's registers (sgx545_3d.c has the sources) */
#define T_CR_TE_SCREEN		0x0210
#define   T_TE_SCREEN_X_MASK	GENMASK(11, 0)
#define   T_TE_SCREEN_Y_MASK	GENMASK(23, 12)
#define T_CR_RENDER_TYPE	0x0404
#define   T_RENDER_TYPE_VAL_TRANSFER 3
#define T_CR_FIRST_TILE		0x040c
#define T_CR_LAST_TILE		0x0410
#define   T_TILE_X_MASK		GENMASK(31, 16)
#define   T_TILE_Y_MASK		GENMASK(15, 0)
#define T_CR_3D_KICK		0x0428
#define T_CR_BG_DEPTH		0x04b8
#define T_CR_BG_OBJECT		0x04c4
#define   T_BG_OBJECT_ON_FLAG	BIT(25)
#define T_CR_PAGE_RELEASE	0x063c
#define   T_PAGE_RELEASE_VAL_ARMED 3
#define T_CR_PE_PDS		0x0a5c
#define T_CR_PE_ROWS		0x0a60
#define T_CR_PDS_EXEC_BASE	0x0ab8

/* PDS words (PDS.md): the op, condition and fields */
#define P_OP_MASK		GENMASK(31, 28)
#define   P_OP_VAL_MOVS		0x0
#define   P_OP_VAL_TST		0x8
#define   P_OP_VAL_BRA		0x9
#define   P_OP_VAL_ANDOR	0xc
#define P_S_FLAG		BIT(27)		/* op 0xc: AND */
#define P_CC_MASK		GENMASK(26, 24)
#define   P_CC_VAL_P0		0
#define   P_CC_VAL_ALWAYS	7
#define P_MOVS_SRC1_MASK	GENMASK(23, 18)
#define P_MOVS_SRC2_MASK	GENMASK(17, 13)
#define P_MOVS_SEL0_MASK	GENMASK(12, 11)
#define P_MOVS_SEL1_MASK	GENMASK(10, 9)
#define P_MOVS_SEL2_MASK	GENMASK(8, 7)
#define P_MOVS_SEL3_MASK	GENMASK(6, 5)
#define   P_SEL_VAL_S1_LO	0
#define   P_SEL_VAL_S1_HI	1
#define   P_SEL_VAL_S2_LO	2
#define   P_SEL_VAL_S2_HI	3
#define P_MOVS_DEST_MASK	GENMASK(4, 0)
#define   P_DEST_VAL_DOUTU	5
#define P_ALU_SRC1_MASK		GENMASK(23, 16)
#define P_ALU_SRC2_MASK		GENMASK(15, 9)
#define P_ALU_DST_MASK		GENMASK(6, 0)
#define P_HALF_WORD_MASK	GENMASK(7, 1)	/* an S1/S2 operand counts halves */
#define P_S1_INPUT_BASE		0x40		/* S1's words from 0x40 are the inputs */
#define P_BRA_TARGET_MASK	GENMASK(23, 0)
#define P_HALT			0xaf000000u
#define P_ROW_WORDS		4
#define P_ROW_BYTES		16
#define P_STATE_ROWS_MASK	GENMASK(31, 26)
#define P_STATE_OFFSET_MASK	GENMASK(25, 0)

/* USSE1 words (usse1-test.c; STATE.md "The end-of-tile program") */
static const uint64_t NOP_END = W(0x00000000, 0xf8040140);		/* nop [end] */
static const uint64_t MOV_O0_R15_END = W(0x20000780, 0x28050001);	/* mov o0, r15 [end] */
static const uint64_t EMIT_PBE_LO = W(0x00200080, 0xfb200100);		/* emit.t0 r0, r1 */
#define LIMM_LO_DN_MASK		GENMASK(27, 21)
#define LIMM_LO_I_MASK		GENMASK(20, 0)
#define LIMM_HI_RAW		0xfc200000u
#define LIMM_HI_I1_MASK		GENMASK(8, 4)
#define LIMM_HI_I2_MASK		GENMASK(17, 12)
#define LIMM_V_LO_MASK		GENMASK(20, 0)
#define LIMM_V_MID_MASK		GENMASK(25, 21)
#define LIMM_V_HI_MASK		GENMASK(31, 26)
#define EMIT_END_LO_RAW		0x00208180u	/* emit.t0 r2, r3 [end imm=side] */
#define EMIT_END_HI_RAW		0xfb240000u
#define EMIT_LO_IMM_A_MASK	GENMASK(27, 22)
#define EMIT_HI_IMM_B_MASK	GENMASK(8, 3)
#define EMIT_HI_IMM_C_MASK	GENMASK(23, 22)
#define EMIT_IMM_A_MASK		GENMASK(5, 0)
#define EMIT_IMM_B_MASK		GENMASK(11, 6)
#define EMIT_IMM_C_MASK		GENMASK(13, 12)
/* smp (ISA.md hw 1c): class h27-31, mask h12, dim h10-11, src2 #0 (l29 + h16) */
#define SMP_HI_CLASS_MASK	GENMASK(31, 27)
#define   SMP_CLASS_VAL		0x1c
#define SMP_HI_MASK_MASK	GENMASK(15, 12)
#define SMP_HI_DIM_MASK		GENMASK(11, 10)
#define   SMP_DIM_VAL_2D	1
#define SMP_HI_SRC2_IMM_FLAG	BIT(16)
#define SMP_LO_SRC2_IMM_FLAG	BIT(29)
#define SMP_LO_DST_MASK		GENMASK(27, 21)
#define SMP_LO_COORD_MASK	GENMASK(20, 14)
#define SMP_LO_STATE_MASK	GENMASK(13, 7)

/* the PBE (STATE.md "PBE words") */
#define PBE_W0_X_MASK		GENMASK(15, 0)
#define PBE_W0_Y_MASK		GENMASK(31, 16)
#define PBE_W2_WRITE_FLAG	BIT(15)
#define PBE_W2_PITCH_MASK	GENMASK(27, 16)
#define PBE_PITCH_UNIT_PX	2
#define PBE_SIDE_FORMAT_MASK	GENMASK(5, 0)
#define   PBE_FORMAT_VAL_RGBA8888 1
#define   PBE_FORMAT_VAL_RGB565	3
#define PBE_SIDE_B9_FLAG	BIT(9)		/* always set by the driver */
/* the background block's size words (STATE.md section 6) */
#define BG_WORDS		24
#define BG_PRIMARY_WORD		2
#define BG_WIDTH_WORD		18
#define BG_WIDTH_MASK		GENMASK(31, 16)
#define BG_WIDTH_LOW_RAW	0x10
#define BG_HEIGHT_WORD		20
#define BG_HEIGHT_MASK		GENMASK(23, 8)
#define BG_SIZE_BIAS		0x1000
/* the pixel event: in1 b1 = a tile's end (sgx545_3d.c) */
#define PE_TILE_END_BIT		2u
#define PE_SCRATCH_U		10	/* a DS0 word the program writes */
/* the ISP */
#define ISPA_DCMP_MASK		GENMASK(24, 22)
#define   ISPA_DCMP_VAL_LESS	1
#define   ISPA_DCMP_VAL_ALWAYS	7
/* colors: o0 is packed BGRA8, an RGBA8888 pixel R, G, B, A bytes */
#define C_B_MASK		GENMASK(7, 0)
#define C_G_MASK		GENMASK(15, 8)
#define C_R_MASK		GENMASK(23, 16)
#define C_A_MASK		GENMASK(31, 24)
#define PX_R_MASK		GENMASK(7, 0)
#define PX_G_MASK		GENMASK(15, 8)
#define PX_B_MASK		GENMASK(23, 16)
#define PX_A_MASK		GENMASK(31, 24)
/* the texture: 2 x 2 RGBA8888, twiddled, nearest, no mipmaps (sgx545_tex.c) */
#define TEX_T0_NO_MIPMAPS_FLAG	BIT(18)
#define TEX_T0_LOD_BIAS_MASK	GENMASK(26, 21)
#define   TEX_LOD_BIAS_VAL_NONE	63
#define TEX_T1_HEIGHT_MASK	GENMASK(11, 0)
#define TEX_T1_WIDTH_MASK	GENMASK(23, 12)
#define TEX_T1_FORMAT_MASK	GENMASK(28, 24)
#define   TEX_FORMAT_VAL_RGBA8888 0x0d
#define TEX_SIZE		2u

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
	rig.e->core[0].w[SGX_CR_BIF_DIR_LIST_BASE0 / 4] = TESTMEM_PD_PA;
	rig.e->clocks_on = true;
	if (getenv("SGXEMU_TEST_VERBOSE"))
		sgxemu_set_trace(rig.e, SGXEMU_TRACE_INSNS_FLAG | SGXEMU_TRACE_TASKS_FLAG);
}

/* ---- encoders --------------------------------------------------------------- */

static uint32_t bgra(uint32_t r, uint32_t g, uint32_t b, uint32_t a)
{
	return FIELD_PREP(C_R_MASK, r) | FIELD_PREP(C_G_MASK, g) | FIELD_PREP(C_B_MASK, b) |
	       FIELD_PREP(C_A_MASK, a);
}

/* o0 as an RGBA8888 pixel */
static uint32_t rgba_px(uint32_t o0)
{
	return FIELD_PREP(PX_R_MASK, FIELD_GET(C_R_MASK, o0)) |
	       FIELD_PREP(PX_G_MASK, FIELD_GET(C_G_MASK, o0)) |
	       FIELD_PREP(PX_B_MASK, FIELD_GET(C_B_MASK, o0)) |
	       FIELD_PREP(PX_A_MASK, FIELD_GET(C_A_MASK, o0));
}

static uint32_t f32_bits(float f)
{
	uint32_t u;

	memcpy(&u, &f, sizeof(u));
	return u;
}

static uint64_t limm(unsigned int n, uint32_t v)
{
	return W(FIELD_PREP(LIMM_LO_DN_MASK, n) |
		 FIELD_PREP(LIMM_LO_I_MASK, FIELD_GET(LIMM_V_LO_MASK, v)),
		 LIMM_HI_RAW | FIELD_PREP(LIMM_HI_I1_MASK, FIELD_GET(LIMM_V_MID_MASK, v)) |
		 FIELD_PREP(LIMM_HI_I2_MASK, FIELD_GET(LIMM_V_HI_MASK, v)));
}

static uint64_t emit_end(uint32_t side)
{
	uint32_t lo = FIELD_PREP(EMIT_LO_IMM_A_MASK, FIELD_GET(EMIT_IMM_A_MASK, side));
	uint32_t hi = FIELD_PREP(EMIT_HI_IMM_B_MASK, FIELD_GET(EMIT_IMM_B_MASK, side)) |
		      FIELD_PREP(EMIT_HI_IMM_C_MASK, FIELD_GET(EMIT_IMM_C_MASK, side));

	return W(EMIT_END_LO_RAW | lo, EMIT_END_HI_RAW | hi);
}

static void put_code(uint32_t va, const uint64_t *w, unsigned int n)
{
	for (unsigned int i = 0; i < n; i++) {
		testmem_w32(rig.mem, va + i * USSE1_INSN_BYTES, (uint32_t)w[i]);
		testmem_w32(rig.mem, va + i * USSE1_INSN_BYTES + 4, (uint32_t)(w[i] >> 32));
	}
}

static uint32_t doutu_w0(uint32_t prog)
{
	return FIELD_PREP(SGX545_DOUTU_W0_ENTRY_MASK, (prog - T_CODE_VA) / SGX545_USSE_INSN_BYTES);
}

static uint32_t pds_movs_doutu(void)
{
	/* the four words of row 0: ds0[0], ds0[1], ds1[0], ds1[1] */
	return FIELD_PREP(P_OP_MASK, P_OP_VAL_MOVS) | FIELD_PREP(P_CC_MASK, P_CC_VAL_ALWAYS) |
	       FIELD_PREP(P_MOVS_SRC1_MASK, 0) | FIELD_PREP(P_MOVS_SRC2_MASK, 0) |
	       FIELD_PREP(P_MOVS_SEL0_MASK, P_SEL_VAL_S1_LO) |
	       FIELD_PREP(P_MOVS_SEL1_MASK, P_SEL_VAL_S1_HI) |
	       FIELD_PREP(P_MOVS_SEL2_MASK, P_SEL_VAL_S2_LO) |
	       FIELD_PREP(P_MOVS_SEL3_MASK, P_SEL_VAL_S2_HI) |
	       FIELD_PREP(P_MOVS_DEST_MASK, P_DEST_VAL_DOUTU);
}

/* @nrows data rows, then @ncode words */
static void put_pds(uint32_t va, const uint32_t *rows, unsigned int nrows, const uint32_t *code,
		    unsigned int ncode)
{
	for (unsigned int i = 0; i < nrows * P_ROW_WORDS; i++)
		testmem_w32(rig.mem, va + 4 * i, rows[i]);
	for (unsigned int i = 0; i < ncode; i++)
		testmem_w32(rig.mem, va + 4 * (nrows * P_ROW_WORDS + i), code[i]);
}

/* a program that only starts @prog: its DOUTU in row 0 */
static uint32_t put_pds_doutu(uint32_t va, uint32_t prog)
{
	const uint32_t rows[P_ROW_WORDS] = { doutu_w0(prog), 0, 0, 0 };
	const uint32_t code[] = { pds_movs_doutu(), P_HALT };

	put_pds(va, rows, 1, code, 2);
	return FIELD_PREP(P_STATE_ROWS_MASK, 1) |
	       FIELD_PREP(P_STATE_OFFSET_MASK, (va - T_PDS_BASE) / P_ROW_BYTES);
}

/* limm r15, #@o0; mov o0, r15 [end] */
static void put_color_prog(uint32_t va, uint32_t o0)
{
	const uint64_t w[] = { limm(15, o0), MOV_O0_R15_END };

	put_code(va, w, 2);
}

/* the end-of-tile program: PBE words 0-3 in r0-r3, two emits (STATE.md) */
static void put_eot(uint32_t format, unsigned int bpp_pitch_px)
{
	const uint64_t w[] = {
		limm(0, FIELD_PREP(PBE_W0_X_MASK, 0) | FIELD_PREP(PBE_W0_Y_MASK, 0)),
		limm(1, FIELD_PREP(PBE_W0_X_MASK, T_TARGET_W - 1) |
			FIELD_PREP(PBE_W0_Y_MASK, T_TARGET_H - 1)),
		limm(2, PBE_W2_WRITE_FLAG |
			FIELD_PREP(PBE_W2_PITCH_MASK, bpp_pitch_px / PBE_PITCH_UNIT_PX - 1)),
		limm(3, T_TARGET_VA),
		EMIT_PBE_LO,
		emit_end(FIELD_PREP(PBE_SIDE_FORMAT_MASK, format) | PBE_SIDE_B9_FLAG),
		NOP_END,
	};

	put_code(T_EOT_PROG, w, sizeof(w) / sizeof(w[0]));
}

/* the pixel event: in1 & 2 → start the end-of-tile program, else nothing */
static void put_pixel_event(void)
{
	const uint32_t rows[2 * P_ROW_WORDS] = {
		doutu_w0(T_EOT_PROG), 0, 0, 0,
		0, 0, PE_TILE_END_BIT, 0,	/* ds1[2] */
	};
	const uint32_t code[] = {
		/* ds0[10] = in1 & ds1[2] */
		FIELD_PREP(P_OP_MASK, P_OP_VAL_ANDOR) | P_S_FLAG |
		FIELD_PREP(P_CC_MASK, P_CC_VAL_ALWAYS) |
		FIELD_PREP(P_ALU_SRC1_MASK, FIELD_PREP(P_HALF_WORD_MASK, P_S1_INPUT_BASE + 1)) |
		FIELD_PREP(P_ALU_SRC2_MASK, FIELD_PREP(P_HALF_WORD_MASK, 2)) |
		FIELD_PREP(P_ALU_DST_MASK, PE_SCRATCH_U),
		/* p0 = ds0[10] == 0 */
		FIELD_PREP(P_OP_MASK, P_OP_VAL_TST) | FIELD_PREP(P_CC_MASK, P_CC_VAL_ALWAYS) |
		FIELD_PREP(P_ALU_SRC1_MASK, FIELD_PREP(P_HALF_WORD_MASK, PE_SCRATCH_U)),
		/* (p0) bra 4 */
		FIELD_PREP(P_OP_MASK, P_OP_VAL_BRA) | FIELD_PREP(P_CC_MASK, P_CC_VAL_P0) |
		FIELD_PREP(P_BRA_TARGET_MASK, 4),
		pds_movs_doutu(),
		P_HALT,
	};

	put_pds(T_PE_PDS, rows, 2, code, sizeof(code) / sizeof(code[0]));
}

/* the background block and its program, clearing to @o0 */
static void put_background(uint32_t o0)
{
	uint32_t bg[BG_WORDS] = { 0 };

	bg[BG_PRIMARY_WORD] = put_pds_doutu(T_BG_PDS, T_BG_PROG);
	bg[BG_WIDTH_WORD] = FIELD_PREP(BG_WIDTH_MASK, T_TARGET_W + BG_SIZE_BIAS) | BG_WIDTH_LOW_RAW;
	bg[BG_HEIGHT_WORD] = FIELD_PREP(BG_HEIGHT_MASK, T_TARGET_H + BG_SIZE_BIAS);
	for (unsigned int i = 0; i < BG_WORDS; i++)
		testmem_w32(rig.mem, T_BG_BLOCK + 4 * i, bg[i]);
	put_color_prog(T_BG_PROG, o0);
}

/* the registers a render reads; the target and the events cleared */
static void setup(bool transfer)
{
	struct sgxemu *e = rig.e;
	uint32_t *w = e->core[0].w;

	w[SGX_CR_USE_CODE_BASE_0 / 4] = T_CODE_VA >> e->p->code_base_unit_shift;
	w[T_CR_PDS_EXEC_BASE / 4] = T_PDS_BASE;
	w[SGX_CR_BIF_3D_REQ_BASE / 4] = T_REQ_BASE;
	w[T_CR_BG_OBJECT / 4] = T_BG_OBJECT_ON_FLAG | (T_BG_BLOCK - T_REQ_BASE) / P_ROW_BYTES;
	w[T_CR_BG_DEPTH / 4] = f32_bits(1.0f);
	w[T_CR_PE_PDS / 4] = T_PE_PDS;
	w[T_CR_PE_ROWS / 4] = 2;
	w[T_CR_RENDER_TYPE / 4] = transfer ? T_RENDER_TYPE_VAL_TRANSFER : 0;
	w[T_CR_FIRST_TILE / 4] = 0;
	w[T_CR_LAST_TILE / 4] = FIELD_PREP(T_TILE_X_MASK, T_LAST_TILE) |
				FIELD_PREP(T_TILE_Y_MASK, T_LAST_TILE);
	w[T_CR_TE_SCREEN / 4] = FIELD_PREP(T_TE_SCREEN_X_MASK, T_LAST_TILE) |
				FIELD_PREP(T_TE_SCREEN_Y_MASK, T_LAST_TILE);
	w[T_CR_PAGE_RELEASE / 4] = transfer ? 0 : T_PAGE_RELEASE_VAL_ARMED;
	w[SGX_CR_EVENT_STATUS / 4] = 0;
	memset(rig.mem->b + T_TARGET_VA, 0, T_TARGET_BYTES + T_TARGET_W * 4);
	put_pixel_event();
	put_eot(PBE_FORMAT_VAL_RGBA8888, T_TARGET_W);
	e->err[0] = '\0';
}

static bool render(void)
{
	struct sgxemu *e = rig.e;

	/* the test writes memory as the host does, but not through sgxemu_write(): the code
	 * cache's epoch starts here, as a register write would start it */
	if (e->jit)
		sgxemu_jit_epoch(e);
	CHECK(sgxemu_3d545_write(e, 0, T_CR_3D_KICK, 1), "0x0428 is the 3D's");
	CHECK(sgxemu_3d545_pending(e), "a kick is pending");
	sgxemu_3d545_run(e);
	CHECK(!sgxemu_3d545_pending(e), "the kick ran");
	CHECK(!e->err[0], "the render ran: %s", e->err);
	return !e->err[0];
}

static uint32_t px(unsigned int x, unsigned int y)
{
	return testmem_r32(rig.mem, T_TARGET_VA + (y * T_TARGET_W + x) * 4);
}

static uint32_t events(void)
{
	return rig.e->core[0].w[SGX_CR_EVENT_STATUS / 4];
}

/* ---- the tests -------------------------------------------------------------- */

static void prim_init(struct sgxemu_ta_prim *p, uint32_t ispa, uint32_t state,
		      const float xy[SGXEMU_TA_VERTICES][2], float z)
{
	memset(p, 0, sizeof(*p));
	p->ispa = ispa;
	p->pds[2] = state;
	for (unsigned int k = 0; k < SGXEMU_TA_VERTICES; k++) {
		p->v[k].x = xy[k][0];
		p->v[k].y = xy[k][1];
		p->v[k].z = z;
		p->v[k].rhw = 1.0f;
	}
	p->tx1 = T_LAST_TILE;
	p->ty1 = T_LAST_TILE;
}

/* a transfer whose background clears 2 x 2 tiles into RGBA8888, then RGB565 */
static void test_clear(void)
{
	struct sgxemu *e = rig.e;
	const uint32_t o0 = bgra(0x11, 0x22, 0x33, 0x44);
	struct sgxemu_stats before = e->stats;
	bool all = true;

	setup(true);
	put_background(o0);
	sgxemu_3d545_set_scene(e, NULL);
	if (!render())
		return;
	for (unsigned int y = 0; y < T_TARGET_H; y++)
		for (unsigned int x = 0; x < T_TARGET_W; x++)
			all &= px(x, y) == rgba_px(o0);
	CHECK(all, "every pixel cleared: (0,0) 0x%08x (63,31) 0x%08x, want 0x%08x", px(0, 0),
	      px(T_TARGET_W - 1, T_TARGET_H - 1), rgba_px(o0));
	CHECK_EQ(px(0, 0), 0x44332211u, "RGBA8888 bytes R, G, B, A");
	CHECK_EQ(testmem_r32(rig.mem, T_TARGET_VA + T_TARGET_BYTES), 0u, "nothing past the clip");
	CHECK_EQ(e->stats.tiles - before.tiles, 4u, "four tiles");
	CHECK(events() & SGX_CR_EVENT_STATUS_PIXELBE_END_RENDER_FLAG, "the render's end raised");
	CHECK(!(events() & SGX_CR_EVENT_STATUS_DPM_COMMIT_FLAG), "a transfer frees no pages");

	/* the same clear as RGB565: 0x11, 0x22, 0x33 round to 2, 8, 6 */
	setup(true);
	put_eot(PBE_FORMAT_VAL_RGB565, T_TARGET_W);
	if (!render())
		return;
	CHECK_EQ(testmem_r32(rig.mem, T_TARGET_VA), 0x11061106u, "two RGB565 pixels");
	CHECK_EQ(testmem_r32(rig.mem, T_TARGET_VA + T_TARGET_W * 2 * T_TARGET_H), 0u,
		 "RGB565 stops at half the bytes");
}

/* one flat-colored triangle over the background */
static void test_triangle(void)
{
	struct sgxemu *e = rig.e;
	const uint32_t bg = bgra(0x11, 0x22, 0x33, 0x44), tri = bgra(0xff, 0x80, 0x00, 0xff);
	const float xy[SGXEMU_TA_VERTICES][2] = { { 4, 4 }, { 60, 4 }, { 4, 28 } };
	static struct sgxemu_ta_prim prim;
	static float pool[SGXEMU_TA_SET_COMPS];
	struct sgxemu_ta_scene sc = { .prim = &prim, .n = 1, .pool = pool, .closed = true };

	setup(false);
	put_background(bg);
	put_color_prog(T_TRI_A_PROG, tri);
	prim_init(&prim, FIELD_PREP(ISPA_DCMP_MASK, ISPA_DCMP_VAL_ALWAYS),
		  put_pds_doutu(T_TRI_A_PDS, T_TRI_A_PROG), xy, 0.5f);
	sgxemu_3d545_set_scene(e, &sc);
	if (!render())
		return;
	CHECK_EQ(px(10, 10), rgba_px(tri), "inside, tile (0,0)");
	CHECK_EQ(px(40, 6), rgba_px(tri), "inside, tile (1,0)");
	CHECK_EQ(px(6, 20), rgba_px(tri), "inside, tile (0,1)");
	CHECK_EQ(px(2, 2), rgba_px(bg), "outside, above and left");
	CHECK_EQ(px(50, 20), rgba_px(bg), "outside, past the long edge");
	CHECK_EQ(px(4, 4), rgba_px(tri), "the top-left vertex's pixel is in");
	CHECK_EQ(px(59, 4), rgba_px(bg), "the right vertex's pixel center is out");
	CHECK(events() & SGX_CR_EVENT_STATUS_PIXELBE_END_RENDER_FLAG, "the render's end raised");
	CHECK(events() & SGX_CR_EVENT_STATUS_DPM_COMMIT_FLAG, "the scene's pages freed");
	sgxemu_3d545_set_scene(e, NULL);
}

/* a near triangle, then a far one over it, both depth LESS: the near one stays */
static void test_depth(void)
{
	struct sgxemu *e = rig.e;
	const uint32_t bg = bgra(0x10, 0x10, 0x10, 0x10), near = bgra(0xff, 0, 0, 0xff);
	const uint32_t far = bgra(0, 0xff, 0, 0xff);
	const float small[SGXEMU_TA_VERTICES][2] = { { 0, 0 }, { 32, 0 }, { 0, 16 } };
	const float big[SGXEMU_TA_VERTICES][2] = { { 0, 0 }, { 128, 0 }, { 0, 64 } };
	const uint32_t ispa = FIELD_PREP(ISPA_DCMP_MASK, ISPA_DCMP_VAL_LESS);
	static struct sgxemu_ta_prim prim[2];
	static float pool[SGXEMU_TA_SET_COMPS];
	struct sgxemu_ta_scene sc = { .prim = prim, .n = 2, .pool = pool, .closed = true };

	setup(false);
	put_background(bg);
	put_color_prog(T_TRI_A_PROG, near);
	put_color_prog(T_TRI_B_PROG, far);
	prim_init(&prim[0], ispa, put_pds_doutu(T_TRI_A_PDS, T_TRI_A_PROG), small, 0.25f);
	prim_init(&prim[1], ispa, put_pds_doutu(T_TRI_B_PDS, T_TRI_B_PROG), big, 0.75f);
	sgxemu_3d545_set_scene(e, &sc);
	if (!render())
		return;
	CHECK_EQ(px(5, 5), rgba_px(near), "the near triangle wins");
	CHECK_EQ(px(40, 20), rgba_px(far), "the far one where it is alone");
	CHECK_EQ(px(62, 30), rgba_px(far), "the far one in the last tile");

	/* the far one at 1.0, the cleared depth: LESS fails everywhere it is alone */
	prim[1].v[0].z = prim[1].v[1].z = prim[1].v[2].z = 1.0f;
	setup(false);
	if (!render())
		return;
	CHECK_EQ(px(5, 5), rgba_px(near), "the near triangle again");
	CHECK_EQ(px(40, 20), rgba_px(bg), "1.0 is not LESS than the cleared 1.0");
	sgxemu_3d545_set_scene(e, NULL);
}

/* smp.2d r0, r8, r4 on a 2 x 2 RGBA8888 texture: one U8 register, B, G, R, A */
static void test_smp(void)
{
	struct sgxemu *e = rig.e;
	/* twiddled: texel (x, y) at index x * 2 + y (y in the lowest bit) */
	const uint32_t texel[TEX_SIZE * TEX_SIZE] = {
		0xff0000ffu,	/* (0,0): R ff, A ff */
		0xff00ff00u,	/* (0,1): G ff */
		0x40302010u,	/* (1,0): R 10, G 20, B 30, A 40 */
		0xffff0000u,	/* (1,1): B ff */
	};
	const uint64_t smp = W(FIELD_PREP(SMP_LO_DST_MASK, 0) | FIELD_PREP(SMP_LO_COORD_MASK, 8) |
			       FIELD_PREP(SMP_LO_STATE_MASK, 4) | SMP_LO_SRC2_IMM_FLAG,
			       FIELD_PREP(SMP_HI_CLASS_MASK, SMP_CLASS_VAL) |
			       FIELD_PREP(SMP_HI_MASK_MASK, 1) |
			       FIELD_PREP(SMP_HI_DIM_MASK, SMP_DIM_VAL_2D) | SMP_HI_SRC2_IMM_FLAG);
	const uint64_t prog[] = { smp, NOP_END };
	struct sgxemu_pixel pix = { .tile = e->tile, .px = 0, .py = 0 };
	static struct sgxemu_task t;

	for (unsigned int i = 0; i < TEX_SIZE * TEX_SIZE; i++)
		testmem_w32(rig.mem, T_TEX_VA + 4 * i, texel[i]);
	put_code(T_SMP_PROG, prog, 2);
	memset(&t, 0, sizeof(t));
	sgxemu_usse1_task_init(&t);
	t.code_base = T_CODE_VA;
	t.pc = T_SMP_PROG;
	t.pix = &pix;
	t.r[4] = TEX_T0_NO_MIPMAPS_FLAG | FIELD_PREP(TEX_T0_LOD_BIAS_MASK, TEX_LOD_BIAS_VAL_NONE);
	t.r[5] = FIELD_PREP(TEX_T1_HEIGHT_MASK, TEX_SIZE - 1) |
		 FIELD_PREP(TEX_T1_WIDTH_MASK, TEX_SIZE - 1) |
		 FIELD_PREP(TEX_T1_FORMAT_MASK, TEX_FORMAT_VAL_RGBA8888);
	t.r[6] = T_TEX_VA;
	t.r[7] = 0;
	t.r[8] = f32_bits(0.75f);
	t.r[9] = f32_bits(0.25f);
	e->err[0] = '\0';
	CHECK(sgxemu_usse1_run(e, &t, T_BUDGET) && !e->err[0], "smp ran: %s", e->err);
	CHECK_EQ(t.r[0], 0x40102030u, "texel (1,0) as B, G, R, A");
	CHECK_EQ(t.r[1], 0u, "one register written");

	t.r[8] = f32_bits(0.25f);
	t.r[9] = f32_bits(0.75f);
	t.pc = T_SMP_PROG;
	e->err[0] = '\0';
	CHECK(sgxemu_usse1_run(e, &t, T_BUDGET) && !e->err[0], "smp ran: %s", e->err);
	CHECK_EQ(t.r[0], 0xff00ff00u, "texel (0,1): G and A");
}

int main(void)
{
	rig_open();
	test_clear();
	test_triangle();
	test_depth();
	test_smp();
	sgxemu_destroy(rig.e);
	free(rig.mem);
	printf("sgx545-3d: %d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
