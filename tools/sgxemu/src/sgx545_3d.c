// SPDX-License-Identifier: MIT
/* Copyright © 2026 Joseph Telaak */

/*
 * The SGX545's 3D: what a kick of 0x0428 does with the registers the microkernel's 3D start
 * (docs/UKERNEL.md section 7, "3D start") or a transfer (UKERNEL.md "Transfer", docs/TEX.md
 * section 3) left. For each tile it runs the background object, then the scene's triangles
 * that touch the tile, then the pixel event, whose end-of-tile task emits the tile to the
 * PBE (docs/STATE.md section 4). After the last tile the pixel event runs once more for the
 * end of the render, and EVENT_STATUS b18 (PIXELBE_END_RENDER) is raised, after b0
 * (DPM_3D_MEM_FREE) when the render drew a scene and armed the page release (0x063c).
 * sgx544_3d.c is the template; the words are the SGX545's.
 *
 * model, where the docs are silent:
 *  - a render that is not a transfer walks every tile of TE_SCREEN's grid (0x0210), and
 *    draws the TA's closed scene (sgxemu_ta545_scene()), each triangle in the tiles its
 *    box touches (tx0-ty1, in pixel.h's square tiles, as sgx545_ta.c fills them); the
 *    region headers (0x0408) are not read;
 *  - a tile runs the background when 0x04c4 b25 is set (TEX.md 3: `1<<25 | block`); the
 *    background object covers [0, w) x [0, h) of its block's words 18 and 20, and its
 *    coordinate set 0 is (x / w, y / h, 0, 1) at pixel centers (the block's vertex words
 *    are a guess in STATE.md); its color source reads 0;
 *  - the pixel event's in0 is the tile's position, x tile b0-8 and y tile b9-17, in1 2 at a
 *    tile's end and 4 at the render's (STATE.md "The pixel event program": the in1 bits'
 *    meaning is a guess), in2 0;
 *  - emit.t0 without [end] hands the PBE words 0 and 1 (its src0, src1); the next one, with
 *    [end], words 2 and 3 and the sideband (its immediate), and the tile is stored; an
 *    emit.t0 with [end] and no first half is the end of render's (STATE.md: `emit.t0 r0, #0,
 *    r0 [end f3_20 imm=512]`);
 *  - the PBE stores o0 (packed BGRA8, STATE.md "Output select") as is for format 0,
 *    R and B swapped for 1, rounded to the narrower channels for 3-5; dither is not
 *    modeled; a twiddled destination (sideband b13) is the textures' twiddle over the
 *    clip rectangle's size;
 *  - DOUTI (PDS.md "DOUTI"): iterations fill pa in program order from pa0 (after any
 *    DOUTA), each sample's texel right after its own DOUTI's iteration; source k + 1 is
 *    scene set k, or k + 1 when the object's primary iterates the color (0x20), which is
 *    then scene set 0 (STATE.md "Output select and TSP words": the color is TSP set 0 and
 *    a sample's set leaves it out; an iterated set doing the same is the guess); b25-26 = 3 is
 *    perspective-correct, 2 the last vertex's value (flat), 0 linear in the window;
 *    a sample's coordinate is perspective-correct, projected (b10) divides by the set's
 *    last component, and on a cube texture (T1 layout 2) it takes three;
 *  - ISPB's color mask (b4-7) masks o0's bytes as the pixel task leaves them;
 *  - polygon offset (ISPB b23): units (0x041c, a signed integer) of one float32 step at the
 *    pixel's depth, plus the factor (0x0420, a float) times the larger depth slope;
 *  - the rasterizer snaps to 1/16 pixel and samples pixel centers with the top-left rule,
 *    the stencil and depth tests as GL orders them; a punch-through or discarding object
 *    writes depth and stencil after its pixel task, not for a killed pixel.
 * Not modeled: the ZLS (load and store, 0x0480: the SGX545's depth buffer layout is not in
 * our docs; a tile starts from the background depth 0x04b8), DOUTI source 0x22 (the depth
 * plane for pcoeff), visibility queries, rotated or downscaled PBE stores, lines and points
 * as anything but the TA's triangles, and more than one core.
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "sgx545.h"
#include "sgx545_3d.h"
#include "usse2_jit.h"

/* the 3D's registers (UKERNEL.md section 7 and "Transfer"; STATE.md section 6) */
#define SGX545_CR_TE_SCREEN			0x0210	/* last tile X b0-11, Y b12-23 */
#define   SGX545_CR_TE_SCREEN_X_MASK		GENMASK(11, 0)
#define   SGX545_CR_TE_SCREEN_Y_MASK		GENMASK(23, 12)
#define SGX545_CR_3D_RENDER_TYPE		0x0404	/* transfer word 3 */
#define   SGX545_CR_3D_RENDER_TYPE_VAL_TRANSFER	3
#define SGX545_CR_3D_FIRST_TILE			0x040c	/* `x/32 << 16 | y/16` (TEX.md 3) */
#define SGX545_CR_3D_LAST_TILE			0x0410
#define   SGX545_3D_TILE_X_MASK			GENMASK(31, 16)	/* 0x040c and 0x0410's layout */
#define   SGX545_3D_TILE_Y_MASK			GENMASK(15, 0)
#define SGX545_CR_DEPTH_BIAS_UNITS		0x041c	/* render details +0x14 */
#define SGX545_CR_DEPTH_BIAS_FACTOR		0x0420	/* +0x18, a float */
#define SGX545_CR_3D_KICK			0x0428
#define SGX545_CR_ZLS_CTL			0x0480	/* +0x2c */
#define   SGX545_CR_ZLS_CTL_LOAD_B1_SHIFT	1
#define   SGX545_CR_ZLS_CTL_LOAD_B1_FLAG	BIT(SGX545_CR_ZLS_CTL_LOAD_B1_SHIFT)
#define   SGX545_CR_ZLS_CTL_STORE_B2_SHIFT	2
#define   SGX545_CR_ZLS_CTL_STORE_B2_FLAG	BIT(SGX545_CR_ZLS_CTL_STORE_B2_SHIFT)
#define SGX545_CR_ISP_BG_DEPTH			0x04b8	/* +0x40, a float */
#define SGX545_CR_ISP_BG_OBJECT			0x04c4	/* +0x48: `0x2000000 | (block - base)>>4` */
#define   SGX545_CR_ISP_BG_OBJECT_BLOCK_MASK	GENMASK(24, 0)
#define   SGX545_CR_ISP_BG_OBJECT_ON_SHIFT	25
#define   SGX545_CR_ISP_BG_OBJECT_ON_FLAG	BIT(SGX545_CR_ISP_BG_OBJECT_ON_SHIFT)
#define SGX545_BG_OBJECT_BLOCK_UNIT_BYTES	16
#define SGX545_CR_DPM_PAGE_RELEASE		0x063c	/* 3 armed, 0 for a transfer (UKERNEL.md) */
#define SGX545_CR_PIXEL_EVENT_PDS		0x0a5c	/* +0x5c, a device address */
#define SGX545_CR_PIXEL_EVENT_ROWS		0x0a60	/* +0x60, its data rows */
#define SGX545_CR_PDS_EXEC_BASE			0x0ab8	/* transfer word 15: the PDS pixel heap */
/* model: the 3D's requestor bit is the SGX544's */
#define SGX545_BIF_REQ_ISP_SHIFT		SGX544_BIF_REQ_ISP_SHIFT
/* the background block (STATE.md section 6) */
#define BG_WORDS				24
#define BG_SECONDARY_WORD			0
#define BG_PRIMARY_WORD				2
#define BG_WIDTH_WORD				18
#define BG_WIDTH_MASK				GENMASK(31, 16)
#define BG_HEIGHT_WORD				20
#define BG_HEIGHT_MASK				GENMASK(23, 8)
#define BG_SIZE_BIAS_PX				0x1000
/*
 * The SGX535's background as an object (docs/log 2026-11-30-0500): the (u, v) of three
 * vertices in words 3-8, 2 in word 9, then each vertex x << 16 | y in 16ths of a pixel
 * from 0x4000, and its depth. model: it covers the vertices' bounding box.
 */
#define BG535_UV_WORD				3
#define BG535_FORM_WORD				9
#define   BG535_FORM_VAL_OBJECT			2
#define BG535_VERTEX_WORD			11
#define BG535_VERTEX_STRIDE			2
#define BG535_VERTEX_X_MASK			GENMASK(31, 16)
#define BG535_VERTEX_Y_MASK			GENMASK(15, 0)
#define BG535_VERTEX_ORIGIN			0x4000
#define BG535_VERTEX_SUBPIXELS			16.0f
/* a PDS state word (TEX.md 3, STATE.md "PDS program"): data rows b26-31, the program's
 * offset from the PDS heap base (0x0ab8) in 16-byte units */
#define PDS_STATE_ROWS_MASK			GENMASK(31, 26)
#define PDS_STATE_OFFSET_MASK			GENMASK(25, 0)
#define PDS_STATE_UNIT_BYTES			16
#define OBJ_PDS_WORDS				3
/* ISP A, B, C (STATE.md section 3) */
#define ISPA_SREF_MASK				GENMASK(7, 0)
#define ISPA_ISPC_SHIFT				8
#define ISPA_ISPC_FLAG				BIT(ISPA_ISPC_SHIFT)
#define ISPA_ISPB_SHIFT				9
#define ISPA_ISPB_FLAG				BIT(ISPA_ISPB_SHIFT)
#define ISPA_DWRITE_OFF_SHIFT			20
#define ISPA_DWRITE_OFF_FLAG			BIT(ISPA_DWRITE_OFF_SHIFT)
#define ISPA_NO_COLOR_SHIFT			21
#define ISPA_NO_COLOR_FLAG			BIT(ISPA_NO_COLOR_SHIFT)
#define ISPA_DCMP_MASK				GENMASK(24, 22)
#define   ISPA_DCMP_VAL_NEVER			0
#define   ISPA_DCMP_VAL_LESS			1
#define   ISPA_DCMP_VAL_EQUAL			2
#define   ISPA_DCMP_VAL_LEQUAL			3
#define   ISPA_DCMP_VAL_GREATER			4
#define   ISPA_DCMP_VAL_NOTEQUAL		5
#define   ISPA_DCMP_VAL_GEQUAL			6
#define ISPA_PASS_TYPE_MASK			GENMASK(27, 25)
#define   ISPA_PASS_TYPE_VAL_TRANSLUCENT_DISCARD 2
#define   ISPA_PASS_TYPE_VAL_VIEWPORT_GENERATE	3
#define   ISPA_PASS_TYPE_VAL_PUNCH_THROUGH	4
#define   ISPA_PASS_TYPE_VAL_DEPTH_ONLY		5
#define ISPB_CMASK_MASK				GENMASK(7, 4)
#define   ISPB_CMASK_VAL_ALL			0xf
#define ISPB_CMASK_R_SHIFT			7
#define ISPB_CMASK_R_FLAG			BIT(ISPB_CMASK_R_SHIFT)
#define ISPB_CMASK_G_SHIFT			6
#define ISPB_CMASK_G_FLAG			BIT(ISPB_CMASK_G_SHIFT)
#define ISPB_CMASK_B_SHIFT			5
#define ISPB_CMASK_B_FLAG			BIT(ISPB_CMASK_B_SHIFT)
#define ISPB_CMASK_A_SHIFT			4
#define ISPB_CMASK_A_FLAG			BIT(ISPB_CMASK_A_SHIFT)
#define ISPB_DEPTH_BIAS_SHIFT			23
#define ISPB_DEPTH_BIAS_FLAG			BIT(ISPB_DEPTH_BIAS_SHIFT)
#define ISPC_WMASK_MASK				GENMASK(7, 0)
#define ISPC_CMASK_MASK				GENMASK(15, 8)
#define ISPC_ZPASS_MASK				GENMASK(18, 16)
#define ISPC_ZFAIL_MASK				GENMASK(21, 19)
#define ISPC_SFAIL_MASK				GENMASK(24, 22)
#define ISPC_FUNC_MASK				GENMASK(27, 25)
#define   ISPC_OP_VAL_KEEP			0
#define   ISPC_OP_VAL_ZERO			1
#define   ISPC_OP_VAL_REPLACE			2
#define   ISPC_OP_VAL_INCR			3
#define   ISPC_OP_VAL_DECR			4
#define   ISPC_OP_VAL_INVERT			5
#define   ISPC_OP_VAL_INCR_WRAP			6
#define   ISPC_OP_VAL_DECR_WRAP			7
#define   ISPC_FUNC_VAL_VISIBLE_SET		1
#define STENCIL_MAX				0xff
/* o0 as packed BGRA8 (STATE.md "Output select"), its bytes as ISPB's mask names them */
#define O0_B_MASK				GENMASK(7, 0)
#define O0_G_MASK				GENMASK(15, 8)
#define O0_R_MASK				GENMASK(23, 16)
#define O0_A_MASK				GENMASK(31, 24)
/* DOUTI word 0 (PDS.md "DOUTI", sgx_pds.xml #douti) */
#define DOUTI_TC_MASK				GENMASK(4, 0)
#define   DOUTI_TC_VAL_NONE			0
#define DOUTI_PROJ_SHIFT			10
#define DOUTI_PROJ_FLAG				BIT(DOUTI_PROJ_SHIFT)
#define DOUTI_SRC_MASK				GENMASK(16, 11)
#define   DOUTI_SRC_VAL_POSITION		0
#define   DOUTI_SRC_VAL_COLOR			0x20
#define   DOUTI_SRC_VAL_DEPTH_PLANE		0x22
#define DOUTI_CPREC_SHIFT			21
#define DOUTI_CPREC_FLAG			BIT(DOUTI_CPREC_SHIFT)
#define DOUTI_COMPS_MASK			GENMASK(23, 22)
#define DOUTI_ITER_SHIFT			24
#define DOUTI_ITER_FLAG				BIT(DOUTI_ITER_SHIFT)
#define DOUTI_INTERP_MASK			GENMASK(26, 25)
#define   DOUTI_INTERP_VAL_LINEAR		0
#define   DOUTI_INTERP_VAL_FLAT			2
#define DOUTI_PREC1_SHIFT			28
#define DOUTI_PREC1_FLAG			BIT(DOUTI_PREC1_SHIFT)
#define DOUTI_POSITION_COMPS_MAX		4	/* x, y, z, 1/w */
#define DOUTI_COLOR_COMPS			4
#define F16_PAIR_LO_MASK			GENMASK(15, 0)
#define F16_PAIR_HI_MASK			GENMASK(31, 16)
#define F16_PER_REG				2
#define FLAT_VERTEX				2	/* the provoking vertex: the last */
#define CUBE_R_COMP				2
/* the pixel event's inputs (model, see the top) */
#define PE_IN0_X_MASK				GENMASK(8, 0)
#define PE_IN0_Y_MASK				GENMASK(17, 9)
#define PE_IN1_VAL_END_OF_TILE			2
#define PE_IN1_VAL_END_OF_RENDER		4
#define PE_IN0					0
#define PE_IN1					1
/*
 * the SGX535's (sgx535.md, read on a CE4100 board): 16 x 16 tiles; the pixel event's in0 is
 * x | y << 8 in 8-pixel units, in1 b2 marks the range's last tile; the PBE writes half the
 * tile without sideband b2. model: in1 b1 as the SGX545's end of tile, and no separate end
 * of render event (the last tile's carries it)
 */
#define SGX535_TILE_PX				16
#define SGX535_PE_IN0_UNIT_PX			8
#define SGX535_PE_IN0_X_MASK			GENMASK(7, 0)
#define SGX535_PE_IN0_Y_MASK			GENMASK(15, 8)
#define SGX535_PE_IN1_LAST_FLAG			BIT(2)
#define SGX535_PBE_SIDE_FULL_TILE_FLAG		BIT(2)
/* the PBE words (STATE.md "PBE words") */
#define PBE_WORDS				4
#define PBE_W0_X_MASK				GENMASK(15, 0)
#define PBE_W0_Y_MASK				GENMASK(31, 16)
#define PBE_W2_WRITE_SHIFT			15
#define PBE_W2_WRITE_FLAG			BIT(PBE_W2_WRITE_SHIFT)
#define PBE_W2_PITCH_MASK			GENMASK(27, 16)	/* pitch / 2 - 1, in pixels */
#define PBE_W2_ROTATE_MASK			GENMASK(29, 28)
#define PBE_W2_DOWNSCALE_MASK			GENMASK(31, 30)
#define PBE_W3_ADDR_MASK			GENMASK(31, 2)
#define PBE_PITCH_UNIT_PX			2
#define PBE_SIDE_FORMAT_MASK			GENMASK(5, 0)
#define   PBE_SIDE_FORMAT_VAL_BGRA8888		0
#define   PBE_SIDE_FORMAT_VAL_RGBA8888		1
#define   PBE_SIDE_FORMAT_VAL_RGB565		3
#define   PBE_SIDE_FORMAT_VAL_RGBA5551		4	/* stored ARGB1555 */
#define   PBE_SIDE_FORMAT_VAL_RGBA4444		5	/* stored ARGB4444 */
#define PBE_SIDE_TWIDDLED_SHIFT			13
#define PBE_SIDE_TWIDDLED_FLAG			BIT(PBE_SIDE_TWIDDLED_SHIFT)
/* the stored pixel's fields */
#define PX8888_B0_MASK				GENMASK(7, 0)
#define PX8888_B2_MASK				GENMASK(23, 16)
#define PX565_R_MASK				GENMASK(15, 11)
#define PX565_G_MASK				GENMASK(10, 5)
#define PX565_B_MASK				GENMASK(4, 0)
#define PX1555_A_MASK				GENMASK(15, 15)
#define PX1555_R_MASK				GENMASK(14, 10)
#define PX1555_G_MASK				GENMASK(9, 5)
#define PX1555_B_MASK				GENMASK(4, 0)
#define PX4444_A_MASK				GENMASK(15, 12)
#define PX4444_R_MASK				GENMASK(11, 8)
#define PX4444_G_MASK				GENMASK(7, 4)
#define PX4444_B_MASK				GENMASK(3, 0)
#define U8_MAX_VAL				255u
/* the rasterizer (model) */
#define RASTER_SUBPIXELS			16.0
#define RASTER_CENTER				0.5
#define SPAN_MARGIN_PX				1.0
#define QUAD_PX					2
#define QUAD_X_BIT				1u
#define F32_MANTISSA_BITS			23
#define TASK_BUDGET				100000
#define TILE_ROW_PX				SGXEMU_TILE_PX	/* the tile buffer's row stride */
#define TILES_MAX				4096	/* 4096-pixel targets: 128 x 256 tiles */

/* what the rasterizer hands the shading */
struct coverage {
	bool in[SGXEMU_TILE_PIXELS];
	bool killed[SGXEMU_TILE_PIXELS];
	float z[SGXEMU_TILE_PIXELS], rhw[SGXEMU_TILE_PIXELS];
	float w[SGXEMU_TILE_PIXELS][SGXEMU_TA_VERTICES];	/* perspective-correct */
	float b[SGXEMU_TILE_PIXELS][SGXEMU_TA_VERTICES];	/* linear in the window */
	const struct sgxemu_ta_prim *prim;	/* NULL: the background object */
	unsigned int set_base;			/* 1: scene set 0 is the color */
	const float *sets;
	unsigned int bg_w, bg_h;
	bool bg_obj;				/* SGX535: set 0 is bg_uv's plane */
	float bg_uv[2][3];			/* u, v = [0] x + [1] y + [2] */
	bool back;
};

struct sgx545_3d {
	uint32_t kicked;			/* cores whose 0x0428 was written */
	bool scene_set;				/* the unit test's scene stands in for the TA's */
	const struct sgxemu_ta_scene *scene;
	bool pbe_half;				/* the end-of-tile emit's first half came */
	uint32_t pbe[PBE_WORDS];
	bool zls_logged;
	struct coverage c;
	float pend_z[SGXEMU_TILE_PIXELS];
	bool pend[SGXEMU_TILE_PIXELS];
	uint32_t sa[128];			/* the pixel tasks' secondaries (the EDM's are its own) */
	bool use_held;				/* SGX535: a transfer ran, no USE reset since */
	uint32_t held;				/* SGX535: transfer kicks waiting for that reset */
};

static bool sgx535(const struct sgxemu *e)
{
	return e->p->family == SGXEMU_FAMILY_SGX535;
}

static unsigned int tile_w(const struct sgxemu *e)
{
	return sgx535(e) ? SGX535_TILE_PX : SGX545_TILE_W_PX;
}

static unsigned int tile_h(const struct sgxemu *e)
{
	return sgx535(e) ? SGX535_TILE_PX : SGX545_TILE_H_PX;
}

static struct sgx545_3d *state(struct sgxemu *e)
{
	if (!e->r545) {
		e->r545 = calloc(1, sizeof(*e->r545));
		if (!e->r545)
			sgxemu_fail(e, "3D: out of memory");
	}
	return e->r545;
}

static uint32_t rd32(struct sgxemu *e, unsigned int core, uint32_t va, bool *ok)
{
	uint32_t v = 0;

	if (sgxemu_mmu_read(e, core, SGXEMU_REQ_3D, SGX545_BIF_REQ_ISP_SHIFT, va, &v, sizeof(v)))
		*ok = false;
	return v;
}

static float f32(uint32_t u)
{
	float f;

	memcpy(&f, &u, sizeof(f));
	return f;
}

static uint32_t reg(struct sgxemu *e, unsigned int core, uint32_t off)
{
	return e->core[core].w[off / 4];
}

static uint32_t pds_addr(struct sgxemu *e, unsigned int core, uint32_t state_word)
{
	return reg(e, core, SGX545_CR_PDS_EXEC_BASE) +
	       FIELD_GET(PDS_STATE_OFFSET_MASK, state_word) * PDS_STATE_UNIT_BYTES;
}

static bool depth_test(unsigned int cmp, float z, float d)
{
	switch (cmp) {
	case ISPA_DCMP_VAL_NEVER: return false;
	case ISPA_DCMP_VAL_LESS: return z < d;
	case ISPA_DCMP_VAL_EQUAL: return z == d;
	case ISPA_DCMP_VAL_LEQUAL: return z <= d;
	case ISPA_DCMP_VAL_GREATER: return z > d;
	case ISPA_DCMP_VAL_NOTEQUAL: return z != d;
	case ISPA_DCMP_VAL_GEQUAL: return z >= d;
	}
	return true;
}

static bool stencil_test(unsigned int cmp, uint32_t ref, uint32_t v, uint32_t mask)
{
	return depth_test(cmp, (float)(ref & mask), (float)(v & mask));
}

static uint8_t stencil_op(unsigned int op, uint8_t v, uint32_t ref, uint32_t wmask)
{
	uint32_t r = v;

	switch (op) {
	case ISPC_OP_VAL_KEEP: return v;
	case ISPC_OP_VAL_ZERO: r = 0; break;
	case ISPC_OP_VAL_REPLACE: r = ref; break;
	case ISPC_OP_VAL_INCR: r = v < STENCIL_MAX ? v + 1u : STENCIL_MAX; break;
	case ISPC_OP_VAL_DECR: r = v ? v - 1u : 0; break;
	case ISPC_OP_VAL_INVERT: r = ~(uint32_t)v; break;
	case ISPC_OP_VAL_INCR_WRAP: r = v + 1u; break;
	case ISPC_OP_VAL_DECR_WRAP: r = v - 1u; break;
	}
	return (uint8_t)((v & ~wmask) | (r & wmask));
}

/* one float32 step at @z */
static float f32_step(float z)
{
	if (z == 0.0f || !isfinite(z))
		return ldexpf(1.0f, -126 - F32_MANTISSA_BITS);
	return ldexpf(1.0f, ilogbf(z) - F32_MANTISSA_BITS);
}

/* ISPB's color mask as o0's bytes */
static uint32_t cmask_bytes(uint32_t ispb)
{
	uint32_t m = 0;

	m |= (ispb & ISPB_CMASK_R_FLAG) ? O0_R_MASK : 0;
	m |= (ispb & ISPB_CMASK_G_FLAG) ? O0_G_MASK : 0;
	m |= (ispb & ISPB_CMASK_B_FLAG) ? O0_B_MASK : 0;
	m |= (ispb & ISPB_CMASK_A_FLAG) ? O0_A_MASK : 0;
	return m;
}

/* ---- iteration --------------------------------------------------------------- */

static float pixel_x(const struct sgxemu_tile *tile, unsigned int i)
{
	return (float)(tile->x0 + i % TILE_ROW_PX) + (float)RASTER_CENTER;
}

static float pixel_y(const struct sgxemu_tile *tile, unsigned int i)
{
	return (float)(tile->y0 + i / TILE_ROW_PX) + (float)RASTER_CENTER;
}

/* scene set @set's component @k at pixel @i, interpolated as @mode says */
static float interp(const struct sgxemu_tile *tile, const struct coverage *c, unsigned int i,
		    unsigned int set, unsigned int k, unsigned int mode)
{
	float v = 0.0f;

	if (!c->prim) {
		/* the background's set 0 (model, see the top) */
		if (set)
			return 0.0f;
		if (c->bg_obj && k < 2)
			return c->bg_uv[k][0] * pixel_x(tile, i) + c->bg_uv[k][1] * pixel_y(tile, i) +
			       c->bg_uv[k][2];
		switch (k) {
		case 0: return c->bg_w ? pixel_x(tile, i) / (float)c->bg_w : 0.0f;
		case 1: return c->bg_h ? pixel_y(tile, i) / (float)c->bg_h : 0.0f;
		case 3: return 1.0f;
		}
		return 0.0f;
	}
	if (mode == DOUTI_INTERP_VAL_FLAT)
		return c->sets[((size_t)FLAT_VERTEX * c->prim->nsets + set) * SGXEMU_TA_SET_COMPS +
			       k];
	for (unsigned int j = 0; j < SGXEMU_TA_VERTICES; j++)
		v += (mode == DOUTI_INTERP_VAL_LINEAR ? c->b[i][j] : c->w[i][j]) *
		     c->sets[((size_t)j * c->prim->nsets + set) * SGXEMU_TA_SET_COMPS + k];
	return v;
}

static bool has_set(const struct coverage *c, unsigned int set)
{
	return c->prim ? set < c->prim->nsets : true;
}

/* a sample's coordinate at pixel @i with its quad's derivatives */
static void sample_coord(const struct sgxemu_tile *tile, const struct coverage *c, unsigned int i,
			 unsigned int set, bool proj, bool cube, struct sgxemu_tex_coord *tc)
{
	unsigned int q[4] = { i, i ^ QUAD_X_BIT, i ^ TILE_ROW_PX, 0 };
	unsigned int last = c->prim ? c->prim->set_comps[set] : 2;
	float cc[3][SGXEMU_CUBE_DIR_COMPS];

	memset(tc, 0, sizeof(*tc));
	/* the quad's pixel, its x neighbor and its y neighbor */
	for (unsigned int n = 0; n < 3; n++) {
		float d = 1.0f;

		if (proj && last >= 2 && last <= SGXEMU_TA_SET_COMPS)
			d = interp(tile, c, q[n], set, last - 1, 3);
		for (unsigned int k = 0; k < SGXEMU_CUBE_DIR_COMPS; k++) {
			cc[n][k] = interp(tile, c, q[n], set, k, 3);
			if (d != 0.0f && !cube)
				cc[n][k] /= d;
		}
	}
	tc->u = cc[0][0];
	tc->v = cc[0][1];
	tc->r = cc[0][CUBE_R_COMP];
	tc->derivs = true;
	/* q[1] and q[2] differ from @i in x and y; signs follow the quad's order */
	tc->dudx = (cc[1][0] - cc[0][0]) * ((i & QUAD_X_BIT) ? -1.0f : 1.0f);
	tc->dvdx = (cc[1][1] - cc[0][1]) * ((i & QUAD_X_BIT) ? -1.0f : 1.0f);
	tc->dudy = (cc[2][0] - cc[0][0]) * ((i & TILE_ROW_PX) ? -1.0f : 1.0f);
	tc->dvdy = (cc[2][1] - cc[0][1]) * ((i & TILE_ROW_PX) ? -1.0f : 1.0f);
	if (cube) {
		unsigned int q00 = i & ~(QUAD_X_BIT | TILE_ROW_PX);

		tc->cube = true;
		tc->quad_dirs = true;
		for (unsigned int k = 0; k < SGXEMU_CUBE_DIR_COMPS; k++) {
			tc->dir00[k] = interp(tile, c, q00, set, k, 3);
			tc->dir10[k] = interp(tile, c, q00 | QUAD_X_BIT, set, k, 3);
			tc->dir01[k] = interp(tile, c, q00 | TILE_ROW_PX, set, k, 3);
		}
	}
}

/* an iterating DOUTI's values at pixel @i, its source as PDS.md "DOUTI" gives it */
static bool iter_values(struct sgxemu *e, const struct sgxemu_tile *tile, const struct coverage *c,
			unsigned int i, uint32_t word, float v[SGXEMU_TA_SET_COMPS])
{
	unsigned int src = FIELD_GET(DOUTI_SRC_MASK, word);
	unsigned int mode = FIELD_GET(DOUTI_INTERP_MASK, word), set;

	if (src == DOUTI_SRC_VAL_POSITION) {
		v[0] = pixel_x(tile, i);
		v[1] = pixel_y(tile, i);
		v[2] = c->prim ? c->z[i] : 0.0f;
		v[3] = c->prim ? c->rhw[i] : 1.0f;
		return true;
	}
	if (src == DOUTI_SRC_VAL_COLOR) {
		if (!c->prim)
			return true;	/* the background's color: 0 (model) */
		set = 0;
	} else if (src >= 1 && src <= SGXEMU_TA_SETS_MAX) {
		set = src - 1 + c->set_base;
	} else {
		sgxemu_fail(e, "3D: DOUTI source 0x%x is not modeled", src);
		return false;
	}
	if (!has_set(c, set)) {
		sgxemu_fail(e, "3D: a DOUTI of set %u, the object has %u", set, c->prim->nsets);
		return false;
	}
	for (unsigned int k = 0; k < SGXEMU_TA_SET_COMPS; k++)
		v[k] = interp(tile, c, i, set, k, mode);
	return true;
}

/* the values into pa at *@at: the color packed, F16 pairs (b28) or F32 */
static bool iter_put(uint32_t word, const float v[SGXEMU_TA_SET_COMPS],
		     uint32_t pa[SGXEMU_PDS_ATTRS], unsigned int *at)
{
	unsigned int comps = FIELD_GET(DOUTI_COMPS_MASK, word) + 1;

	if (comps > SGXEMU_TA_SET_COMPS)
		return false;
	if (FIELD_GET(DOUTI_SRC_MASK, word) == DOUTI_SRC_VAL_COLOR && !(word & DOUTI_CPREC_FLAG)) {
		/* one register, packed BGRA8 */
		const float s[DOUTI_COLOR_COMPS] = { v[2], v[1], v[0], v[3] };
		const uint32_t m[DOUTI_COLOR_COMPS] = {
			O0_B_MASK, O0_G_MASK, O0_R_MASK, O0_A_MASK
		};
		uint32_t p = 0;

		for (unsigned int k = 0; k < DOUTI_COLOR_COMPS; k++) {
			float x = s[k] < 0.0f ? 0.0f : s[k] > 1.0f ? 1.0f : s[k];

			p |= FIELD_PREP(m[k], (uint32_t)lrintf(x * (float)U8_MAX_VAL));
		}
		if (*at >= SGXEMU_PDS_ATTRS)
			return false;
		pa[(*at)++] = p;
		return true;
	}
	if (word & DOUTI_PREC1_FLAG) {
		for (unsigned int k = 0; k < comps; k += F16_PER_REG) {
			uint32_t hi = k + 1 < comps ? sgxemu_tex545_f16(v[k + 1]) : 0;

			if (*at >= SGXEMU_PDS_ATTRS)
				return false;
			pa[(*at)++] = FIELD_PREP(F16_PAIR_LO_MASK, sgxemu_tex545_f16(v[k])) |
				      FIELD_PREP(F16_PAIR_HI_MASK, hi);
		}
		return true;
	}
	if (*at + comps > SGXEMU_PDS_ATTRS)
		return false;
	for (unsigned int k = 0; k < comps; k++)
		memcpy(&pa[(*at)++], &v[k], sizeof(uint32_t));
	return true;
}

/* a sampling DOUTI's texel at pixel @i into pa at *@at */
static bool sample_put(struct sgxemu *e, const struct sgxemu_tile *tile, const struct coverage *c,
		       unsigned int i, uint32_t word, const uint32_t words[SGXEMU_PDS_DOUTT_WORDS],
		       uint32_t pa[SGXEMU_PDS_ATTRS], unsigned int *at)
{
	unsigned int set = FIELD_GET(DOUTI_TC_MASK, word) - 1 + c->set_base, regs;
	struct sgxemu_tex_coord tc;
	float ch[SGXEMU_TEX_CHANNELS];

	if (!has_set(c, set)) {
		sgxemu_fail(e, "3D: a sample at set %u, the object has %u", set, c->prim->nsets);
		return false;
	}
	sample_coord(tile, c, i, set, word & DOUTI_PROJ_FLAG, sgxemu_tex545_cube(words), &tc);
	if (sgxemu_tex545_sample(e, tile->core, words, &tc, ch))
		return false;
	regs = sgxemu_tex545_ret_regs(words);
	if (*at + regs > SGXEMU_PDS_ATTRS) {
		sgxemu_fail(e, "3D: the DOUTIs fill more than %u registers", SGXEMU_PDS_ATTRS);
		return false;
	}
	sgxemu_tex545_put(words, ch, regs, &pa[*at]);
	*at += regs;
	return true;
}

/*
 * The SGX535's sample DOUTI (the SGX530's form, docs/log 2026-12-07-1400): b0-3 the
 * coordinate set (15 none), b8 a sample, b12-15 the USE issue (15 none). Its DOUTT is
 * T0 T1 T2: T1 b29-31 the type (3 linear: (w-1) << 12 | (h-1), rows of the width rounded
 * up to 32; 0 twiddled: log2 w << 16 | log2 h), b24-28 the format; T2 the address. T0's
 * filters at b10 and b12. The texel lands raw in pa.
 */
#define SGX535_DOUTI_SET_MASK			GENMASK(3, 0)
#define   SGX535_DOUTI_SET_VAL_NONE		15
#define SGX535_DOUTI_SAMPLE_FLAG		BIT(8)
#define SGX535_DOUTI_ISSUE_MASK			GENMASK(15, 12)
#define   SGX535_DOUTI_ISSUE_VAL_NONE		15
#define SGX535_T0_FILTER_MASK			(BIT(10) | BIT(12))
#define SGX535_T1_TYPE_MASK			GENMASK(31, 29)
#define   SGX535_T1_TYPE_VAL_TWIDDLED		0
#define   SGX535_T1_TYPE_VAL_LINEAR		3
#define SGX535_T1_FMT_MASK			GENMASK(28, 24)
#define   SGX535_T1_FMT_VAL_BGRA8888		0x0c
#define SGX535_T1_LIN_W_MASK			GENMASK(23, 12)
#define SGX535_T1_LIN_H_MASK			GENMASK(11, 0)
#define SGX535_T1_TW_LOG2W_MASK			GENMASK(19, 16)
#define SGX535_T1_TW_LOG2H_MASK			GENMASK(3, 0)
#define SGX535_LINEAR_ROW_ALIGN_PX		32

static bool sample535(struct sgxemu *e, const struct sgxemu_tile *tile, const struct coverage *c,
		      unsigned int i, unsigned int set, const uint32_t t[SGXEMU_PDS_DOUTT_WORDS],
		      uint32_t pa[SGXEMU_PDS_ATTRS], unsigned int *at)
{
	unsigned int type = FIELD_GET(SGX535_T1_TYPE_MASK, t[1]), w, h, x, y;
	float u, v;
	uint32_t off, px;

	if (FIELD_GET(SGX535_T1_FMT_MASK, t[1]) != SGX535_T1_FMT_VAL_BGRA8888 ||
	    (t[0] & SGX535_T0_FILTER_MASK)) {
		sgxemu_fail(e, "3D: SGX535 texture T0 0x%08x T1 0x%08x: only nearest BGRA8888 is modeled",
			    t[0], t[1]);
		return false;
	}
	if (type == SGX535_T1_TYPE_VAL_LINEAR) {
		w = FIELD_GET(SGX535_T1_LIN_W_MASK, t[1]) + 1;
		h = FIELD_GET(SGX535_T1_LIN_H_MASK, t[1]) + 1;
	} else if (type == SGX535_T1_TYPE_VAL_TWIDDLED) {
		w = 1u << FIELD_GET(SGX535_T1_TW_LOG2W_MASK, t[1]);
		h = 1u << FIELD_GET(SGX535_T1_TW_LOG2H_MASK, t[1]);
	} else {
		sgxemu_fail(e, "3D: SGX535 texture type %u is not modeled", type);
		return false;
	}
	/* model: clamped, nearest */
	u = interp(tile, c, i, set, 0, DOUTI_INTERP_VAL_LINEAR) * (float)w;
	v = interp(tile, c, i, set, 1, DOUTI_INTERP_VAL_LINEAR) * (float)h;
	x = u <= 0.0f ? 0 : u >= (float)w ? w - 1 : (unsigned int)u;
	y = v <= 0.0f ? 0 : v >= (float)h ? h - 1 : (unsigned int)v;
	off = type == SGX535_T1_TYPE_VAL_LINEAR ?
	      y * ((w + SGX535_LINEAR_ROW_ALIGN_PX - 1) & ~(SGX535_LINEAR_ROW_ALIGN_PX - 1)) + x :
	      sgxemu_tex545_twiddle(x, y, w, h);
	if (sgxemu_mmu_read(e, tile->core, SGXEMU_REQ_3D, SGX545_BIF_REQ_ISP_SHIFT,
			    t[2] + off * sizeof(px), &px, sizeof(px))) {
		sgxemu_fail(e, "3D: the texel at 0x%08x faulted", t[2] + off * (uint32_t)sizeof(px));
		return false;
	}
	if (*at >= SGXEMU_PDS_ATTRS)
		return false;
	pa[(*at)++] = px;
	return true;
}

static bool iterate535(struct sgxemu *e, const struct sgxemu_tile *tile,
		       const struct sgxemu_pds_out *prim, const struct coverage *c, unsigned int i,
		       uint32_t pa[SGXEMU_PDS_ATTRS], unsigned int *npa)
{
	unsigned int at = *npa, samples = 0;

	for (unsigned int d = 0; d < prim->ndouti; d++) {
		uint32_t word = prim->douti[d].word;
		unsigned int set = FIELD_GET(SGX535_DOUTI_SET_MASK, word);

		if (FIELD_GET(SGX535_DOUTI_ISSUE_MASK, word) != SGX535_DOUTI_ISSUE_VAL_NONE) {
			sgxemu_fail(e, "3D: SGX535 DOUTI 0x%08x: an iteration to the USE is not modeled",
				    word);
			return false;
		}
		if (!(word & SGX535_DOUTI_SAMPLE_FLAG) || set == SGX535_DOUTI_SET_VAL_NONE)
			continue;
		if (samples >= prim->ndoutt) {
			sgxemu_fail(e, "3D: a sampling DOUTI with no DOUTT for it");
			return false;
		}
		if (!has_set(c, set + c->set_base)) {
			sgxemu_fail(e, "3D: an SGX535 sample of set %u", set);
			return false;
		}
		if (!sample535(e, tile, c, i, set + c->set_base, prim->doutt[samples++], pa, &at))
			return false;
	}
	*npa = at;
	return true;
}

/* the primary's DOUTIs at pixel @i into @pa from *@npa on */
static bool iterate(struct sgxemu *e, const struct sgxemu_tile *tile,
		    const struct sgxemu_pds_out *prim, const struct coverage *c, unsigned int i,
		    uint32_t pa[SGXEMU_PDS_ATTRS], unsigned int *npa)
{
	unsigned int at = *npa, samples = 0;

	if (sgx535(e))
		return iterate535(e, tile, prim, c, i, pa, npa);
	for (unsigned int d = 0; d < prim->ndouti; d++) {
		uint32_t word = prim->douti[d].word;
		float v[SGXEMU_TA_SET_COMPS] = { 0.0f, 0.0f, 0.0f, 1.0f };

		if (word & DOUTI_ITER_FLAG) {
			if (!iter_values(e, tile, c, i, word, v))
				return false;
			if (!iter_put(word, v, pa, &at)) {
				sgxemu_fail(e, "3D: the DOUTIs fill more than %u registers",
					    SGXEMU_PDS_ATTRS);
				return false;
			}
		}
		if (FIELD_GET(DOUTI_TC_MASK, word) == DOUTI_TC_VAL_NONE)
			continue;
		if (samples >= prim->ndoutt) {
			sgxemu_fail(e, "3D: a sampling DOUTI with no DOUTT for it");
			return false;
		}
		if (!sample_put(e, tile, c, i, word, prim->doutt[samples++], pa, &at))
			return false;
	}
	*npa = at;
	return true;
}

/* ---- shading ----------------------------------------------------------------- */

/* a task on its own (a secondary's, the end of tile's): false if it stopped */
static bool run_task(struct sgxemu *e, struct sgxemu_tile *tile, uint32_t w0, const uint32_t *pa,
		     unsigned int npa)
{
	static struct sgxemu_task t;
	struct sgxemu_pixel pix = { .tile = tile, .px = -1, .py = -1 };

	if (!sgxemu_pds_doutu_reaches(e, w0))
		return false;
	memset(&t, 0, sizeof(t));
	sgxemu_usse1_task_init(&t);
	t.core = tile->core;
	t.pix = &pix;
	t.pc = sgxemu_pds545_doutu_pc(e, tile->core, w0);
	t.code_base = sgxemu_pds545_doutu_base(e, tile->core, w0);
	if (npa)
		memcpy(t.pa, pa,
		       (npa < SGXEMU_PDS_ATTRS ? npa : SGXEMU_PDS_ATTRS) * sizeof(uint32_t));
	return sgxemu_usse_run(e, &t, TASK_BUDGET) && !t.failed;
}

/*
 * The pixel tasks of the 2 x 2 quad at (@qx, @qy), a step at a time together so an smp's
 * derivatives can read its neighbors' coordinates; uncovered pixels run as helpers and
 * write nothing. False when the iteration failed.
 */
static bool shade_quad(struct sgxemu *e, struct sgxemu_tile *tile,
		       const struct sgxemu_pds_out *prim, struct coverage *c, uint32_t ispb,
		       unsigned int qx, unsigned int qy)
{
	static struct sgxemu_task t[SGXEMU_QUAD_TASKS];
	struct sgxemu_pixel pix[SGXEMU_QUAD_TASKS];
	struct sgxemu_quad q;
	bool running[SGXEMU_QUAD_TASKS] = { false };
	unsigned int i[SGXEMU_QUAD_TASKS], live = 0;
	uint64_t budget = (uint64_t)TASK_BUDGET * SGXEMU_QUAD_TASKS;
	uint32_t pc = sgxemu_pds545_doutu_pc(e, tile->core, prim->doutu[0]);
	uint32_t base = sgxemu_pds545_doutu_base(e, tile->core, prim->doutu[0]);
	uint32_t keep = ~cmask_bytes(ispb);
	bool any = false;

	if (!(c->prim && (c->prim->ispa & ISPA_ISPB_FLAG)) ||
	    FIELD_GET(ISPB_CMASK_MASK, ispb) == ISPB_CMASK_VAL_ALL)
		keep = 0;
	for (unsigned int k = 0; k < SGXEMU_QUAD_TASKS; k++) {
		i[k] = (qy + ((k & SGXEMU_QUAD_Y_FLAG) ? 1 : 0)) * TILE_ROW_PX + qx +
		       ((k & SGXEMU_QUAD_X_FLAG) ? 1 : 0);
		any |= c->in[i[k]];
	}
	if (!any)
		return true;
	if (!sgxemu_pds_doutu_reaches(e, prim->doutu[0]))
		return false;
	memset(&q, 0, sizeof(q));
	for (unsigned int k = 0; k < SGXEMU_QUAD_TASKS; k++) {
		unsigned int npa = prim->npa;

		memset(&t[k], 0, sizeof(t[k]));
		sgxemu_usse1_task_init(&t[k]);
		memcpy(t[k].pa, prim->pa, sizeof(prim->pa));
		if (prim->ndouti && !iterate(e, tile, prim, c, i[k], t[k].pa, &npa))
			return false;
		pix[k] = (struct sgxemu_pixel){ .tile = tile, .px = (int)(i[k] % TILE_ROW_PX),
						.py = (int)(i[k] / TILE_ROW_PX) };
		t[k].core = tile->core;
		t[k].pix = &pix[k];
		t[k].pc = pc;
		t[k].code_base = base;
		t[k].quad = &q;
		t[k].clockwise = c->back;
		t[k].quad_idx = k;
		memcpy(t[k].o, tile->o[i[k]], sizeof(tile->o[i[k]]));
		q.t[k] = &t[k];
		q.covered[k] = c->in[i[k]];
		running[k] = true;
		live++;
		if (c->in[i[k]])
			e->stats.pixel_tasks++;
	}
	/* the code cache runs the quad's private stretches a task at a time (usse2_jit.c) */
	if (e->jit)
		sgxemu_jit_quad(e, q.t, running, &live, &budget);
	while (live) {
		for (unsigned int k = 0; k < SGXEMU_QUAD_TASKS; k++) {
			if (!running[k])
				continue;
			if (!budget) {
				sgxemu_fail(e, "3D task stopped at 0x%08x: ran past its budget",
					    t[k].pc);
				t[k].failed = true;
			} else {
				budget--;
				if (sgxemu_usse_task_step(e, &t[k]) == SGXEMU_TASK_STEP_RUNNING)
					continue;
			}
			running[k] = false;
			live--;
		}
	}
	for (unsigned int k = 0; k < SGXEMU_QUAD_TASKS; k++) {
		uint32_t *o = tile->o[i[k]];

		if (!c->in[i[k]])
			continue;
		c->killed[i[k]] = t[k].killed;
		if (t[k].failed || t[k].killed)
			continue;
		t[k].o[0] = (o[0] & keep) | (t[k].o[0] & ~keep);
		memcpy(o, t[k].o, sizeof(tile->o[i[k]]));
	}
	return true;
}

/* an object's programs over the pixels @c covers: the secondary once, then a task a pixel */
static void shade(struct sgxemu *e, struct sgxemu_tile *tile, const uint32_t pds[OBJ_PDS_WORDS],
		  struct coverage *c, uint32_t ispb)
{
	static struct sgxemu_pds_out sec, prim;

	if (pds[BG_SECONDARY_WORD]) {
		uint32_t sw = pds[BG_SECONDARY_WORD];

		if (sgxemu_pds545_run(e, tile->core, pds_addr(e, tile->core, sw),
				      FIELD_GET(PDS_STATE_ROWS_MASK, sw), NULL,
				      SGXEMU_PDS545_SECONDARY, &sec))
			return;
		if (sec.launched && !run_task(e, tile, sec.doutu[0], NULL, 0))
			return;
	}
	if (sgxemu_pds545_run(e, tile->core, pds_addr(e, tile->core, pds[BG_PRIMARY_WORD]),
			      FIELD_GET(PDS_STATE_ROWS_MASK, pds[BG_PRIMARY_WORD]), NULL,
			      SGXEMU_PDS545_PRIMARY, &prim) || !prim.launched)
		return;
	c->set_base = 0;
	for (unsigned int d = 0; c->prim && d < prim.ndouti; d++)
		if ((prim.douti[d].word & DOUTI_ITER_FLAG) &&
		    FIELD_GET(DOUTI_SRC_MASK, prim.douti[d].word) == DOUTI_SRC_VAL_COLOR)
			c->set_base = 1;
	for (unsigned int y = 0; y < tile_h(e); y += QUAD_PX)
		for (unsigned int x = 0; x < tile_w(e); x += QUAD_PX)
			if (!shade_quad(e, tile, &prim, c, ispb, x, y))
				return;
}

/* the SGX535's object form: the box its vertices span and its (u, v) plane */
static bool bg535_object(struct sgxemu *e, struct coverage *c, const uint32_t bg[BG_WORDS])
{
	float x[3], y[3], uv[2][3], det, wmax = 0.0f, hmax = 0.0f;

	for (unsigned int n = 0; n < 3; n++) {
		uint32_t vw = bg[BG535_VERTEX_WORD + BG535_VERTEX_STRIDE * n];

		x[n] = ((float)FIELD_GET(BG535_VERTEX_X_MASK, vw) - BG535_VERTEX_ORIGIN) /
		       BG535_VERTEX_SUBPIXELS;
		y[n] = ((float)FIELD_GET(BG535_VERTEX_Y_MASK, vw) - BG535_VERTEX_ORIGIN) /
		       BG535_VERTEX_SUBPIXELS;
		for (unsigned int k = 0; k < 2; k++)
			memcpy(&uv[k][n], &bg[BG535_UV_WORD + 2 * n + k], sizeof(float));
		wmax = x[n] > wmax ? x[n] : wmax;
		hmax = y[n] > hmax ? y[n] : hmax;
	}
	det = (x[1] - x[0]) * (y[2] - y[0]) - (x[2] - x[0]) * (y[1] - y[0]);
	if (det == 0.0f) {
		sgxemu_fail(e, "3D: the SGX535 background object's vertices are in a line");
		return false;
	}
	for (unsigned int k = 0; k < 2; k++) {
		float du1 = uv[k][1] - uv[k][0], du2 = uv[k][2] - uv[k][0];

		c->bg_uv[k][0] = (du1 * (y[2] - y[0]) - du2 * (y[1] - y[0])) / det;
		c->bg_uv[k][1] = (du2 * (x[1] - x[0]) - du1 * (x[2] - x[0])) / det;
		c->bg_uv[k][2] = uv[k][0] - c->bg_uv[k][0] * x[0] - c->bg_uv[k][1] * y[0];
	}
	c->bg_w = (unsigned int)wmax;
	c->bg_h = (unsigned int)hmax;
	return true;
}

static void background(struct sgxemu *e, struct sgx545_3d *st, struct sgxemu_tile *tile,
		       uint32_t block)
{
	struct coverage *c = &st->c;
	uint32_t bg[BG_WORDS];
	bool ok = true;

	for (unsigned int i = 0; i < BG_WORDS; i++)
		bg[i] = rd32(e, tile->core, block + 4 * i, &ok);
	if (!ok) {
		sgxemu_fail(e, "3D: the background block at 0x%08x faulted", block);
		return;
	}
	c->prim = NULL;
	c->sets = NULL;
	c->back = false;
	c->bg_w = FIELD_GET(BG_WIDTH_MASK, bg[BG_WIDTH_WORD]) - BG_SIZE_BIAS_PX;
	c->bg_h = FIELD_GET(BG_HEIGHT_MASK, bg[BG_HEIGHT_WORD]) - BG_SIZE_BIAS_PX;
	c->bg_obj = sgx535(e) && bg[BG535_FORM_WORD] == BG535_FORM_VAL_OBJECT;
	if (c->bg_obj && !bg535_object(e, c, bg))
		return;
	memset(c->in, 0, sizeof(c->in));
	memset(c->killed, 0, sizeof(c->killed));
	for (unsigned int y = 0; y < tile_h(e); y++)
		for (unsigned int x = 0; x < tile_w(e); x++)
			c->in[y * TILE_ROW_PX + x] = tile->x0 + x < c->bg_w &&
						     tile->y0 + y < c->bg_h;
	shade(e, tile, bg, c, 0);
}

/* ---- rasterizing ------------------------------------------------------------- */

static double snap(float v)
{
	return nearbyint((double)v * RASTER_SUBPIXELS) / RASTER_SUBPIXELS;
}

static double edge(const double a[2], const double b[2], double px, double py)
{
	return (b[0] - a[0]) * (py - a[1]) - (b[1] - a[1]) * (px - a[0]);
}

/* the top-left rule in memory's coordinates (y down) */
static bool edge_in(double v, const double a[2], const double b[2])
{
	double dx = b[0] - a[0], dy = b[1] - a[1];

	if (v > 0.0)
		return true;
	return v == 0.0 && ((dy == 0.0 && dx > 0.0) || dy < 0.0);
}

static void pixel_weights(struct coverage *c, const struct sgxemu_tile *tile,
			  const struct sgxemu_ta_vtx in[SGXEMU_TA_VERTICES],
			  const double v[SGXEMU_TA_VERTICES][2],
			  const unsigned int order[SGXEMU_TA_VERTICES], double area, unsigned int i)
{
	double cx = (double)pixel_x(tile, i), cy = (double)pixel_y(tile, i);
	const double *p0 = v[order[0]], *p1 = v[order[1]], *p2 = v[order[2]];
	double e0 = edge(p1, p2, cx, cy), e1 = edge(p2, p0, cx, cy), e2 = edge(p0, p1, cx, cy);
	double zd;
	float sum = 0.0f;

	c->b[i][order[0]] = (float)(e0 / area);
	c->b[i][order[1]] = (float)(e1 / area);
	c->b[i][order[2]] = (float)(e2 / area);
	/* the depth plane exactly, rounded once */
	zd = e0 / area * in[order[0]].z + e1 / area * in[order[1]].z + e2 / area * in[order[2]].z;
	c->z[i] = (float)zd;
	for (unsigned int k = 0; k < SGXEMU_TA_VERTICES; k++)
		sum += c->b[i][k] * in[k].rhw;
	for (unsigned int k = 0; k < SGXEMU_TA_VERTICES; k++)
		c->w[i][k] = sum != 0.0f ? c->b[i][k] * in[k].rhw / sum : c->b[i][k];
	c->rhw[i] = sum;
}

/* the tile's pixels [*lo, *hi) along @axis whose centers can lie in the triangle's box */
static void tile_span(const double v[SGXEMU_TA_VERTICES][2], unsigned int axis, double origin,
		      unsigned int n, unsigned int *lo, unsigned int *hi)
{
	double a = fmin(fmin(v[0][axis], v[1][axis]), v[2][axis]);
	double b = fmax(fmax(v[0][axis], v[1][axis]), v[2][axis]);
	double first = floor(a - origin - RASTER_CENTER) - SPAN_MARGIN_PX;
	double last = floor(b - origin - RASTER_CENTER) + SPAN_MARGIN_PX;

	*lo = 0;
	*hi = n;
	if (!(first <= last))
		return;
	if (first > 0.0)
		*lo = first >= n ? n : (unsigned int)first;
	if (last < n - 1)
		*hi = last < 0.0 ? 0 : (unsigned int)last + 1;
}

static void triangle(struct sgxemu *e, struct sgx545_3d *st, struct sgxemu_tile *tile,
		     const struct sgxemu_ta_prim *p, const float *sets)
{
	struct coverage *c = &st->c;
	uint32_t ispa = p->ispa, ispb = (p->ispa & ISPA_ISPB_FLAG) ? p->ispb : 0, ispc = p->ispc;
	unsigned int pass = FIELD_GET(ISPA_PASS_TYPE_MASK, ispa);
	bool vis_gen = pass == ISPA_PASS_TYPE_VAL_VIEWPORT_GENERATE;
	bool punch = pass == ISPA_PASS_TYPE_VAL_PUNCH_THROUGH ||
		     pass == ISPA_PASS_TYPE_VAL_TRANSLUCENT_DISCARD;
	bool no_color = (ispa & ISPA_NO_COLOR_FLAG) || pass == ISPA_PASS_TYPE_VAL_DEPTH_ONLY;
	bool sten = (ispa & ISPA_ISPC_FLAG) && !vis_gen;
	uint32_t sref = FIELD_GET(ISPA_SREF_MASK, ispa);
	uint32_t swmask = FIELD_GET(ISPC_WMASK_MASK, ispc);
	uint32_t scmask = FIELD_GET(ISPC_CMASK_MASK, ispc);
	unsigned int sfunc = FIELD_GET(ISPC_FUNC_MASK, ispc), cmp = FIELD_GET(ISPA_DCMP_MASK, ispa);
	unsigned int order[SGXEMU_TA_VERTICES] = { 0, 1, 2 };
	unsigned int bx0, bx1, by0, by1;
	double v[SGXEMU_TA_VERTICES][2], area;
	float slope = 0.0f, factor = 0.0f;
	int units = 0;
	bool any = false;

	for (unsigned int k = 0; k < SGXEMU_TA_VERTICES; k++) {
		v[k][0] = snap(p->v[k].x);
		v[k][1] = snap(p->v[k].y);
	}
	area = edge(v[0], v[1], v[2][0], v[2][1]);
	if (area == 0.0)
		return;
	if (ispb & ISPB_DEPTH_BIAS_FLAG) {
		double ex1 = v[1][0] - v[0][0], ey1 = v[1][1] - v[0][1];
		double ex2 = v[2][0] - v[0][0], ey2 = v[2][1] - v[0][1];
		double ez1 = p->v[1].z - p->v[0].z, ez2 = p->v[2].z - p->v[0].z;
		double det = ex1 * ey2 - ex2 * ey1;

		slope = (float)fmax(fabs((ez1 * ey2 - ez2 * ey1) / det),
				    fabs((ex1 * ez2 - ex2 * ez1) / det));
		units = (int)reg(e, tile->core, SGX545_CR_DEPTH_BIAS_UNITS);
		factor = f32(reg(e, tile->core, SGX545_CR_DEPTH_BIAS_FACTOR));
	}
	if (area < 0.0) {
		order[1] = 2;
		order[2] = 1;
		area = -area;
	}
	c->prim = p;
	c->sets = sets;
	c->back = p->back;
	memset(c->in, 0, sizeof(c->in));
	memset(c->killed, 0, sizeof(c->killed));
	memset(st->pend, 0, sizeof(st->pend));
	tile_span(v, 0, tile->x0, tile_w(e), &bx0, &bx1);
	tile_span(v, 1, tile->y0, tile_h(e), &by0, &by1);
	for (unsigned int y = by0; y < by1; y++)
		for (unsigned int x = bx0; x < bx1; x++) {
			unsigned int i = y * TILE_ROW_PX + x;
			double cx = (double)pixel_x(tile, i), cy = (double)pixel_y(tile, i);
			const double *p0 = v[order[0]], *p1 = v[order[1]], *p2 = v[order[2]];
			double e0 = edge(p1, p2, cx, cy), e1 = edge(p2, p0, cx, cy);
			double e2 = edge(p0, p1, cx, cy);
			float zz;

			if (!edge_in(e0, p1, p2) || !edge_in(e1, p2, p0) || !edge_in(e2, p0, p1))
				continue;
			pixel_weights(c, tile, p->v, v, order, area, i);
			zz = c->z[i];
			if (ispb & ISPB_DEPTH_BIAS_FLAG)
				zz += factor * slope + (float)units * f32_step(zz);
			if (vis_gen) {
				tile->visible[i] = sfunc == ISPC_FUNC_VAL_VISIBLE_SET;
				continue;
			}
			if (!tile->visible[i])
				continue;
			if (sten && !stencil_test(sfunc, sref, tile->stencil[i], scmask)) {
				tile->stencil[i] = stencil_op(FIELD_GET(ISPC_SFAIL_MASK, ispc),
							      tile->stencil[i], sref, swmask);
				continue;
			}
			if (!depth_test(cmp, zz, tile->depth[i])) {
				if (sten)
					tile->stencil[i] =
						stencil_op(FIELD_GET(ISPC_ZFAIL_MASK, ispc),
							   tile->stencil[i], sref, swmask);
				continue;
			}
			if (punch) {
				st->pend[i] = true;
				st->pend_z[i] = zz;
				c->in[i] = true;
				any = true;
				continue;
			}
			if (sten)
				tile->stencil[i] = stencil_op(FIELD_GET(ISPC_ZPASS_MASK, ispc),
							      tile->stencil[i], sref, swmask);
			if (!(ispa & ISPA_DWRITE_OFF_FLAG))
				tile->depth[i] = zz;
			if (no_color)
				continue;
			c->in[i] = true;
			any = true;
		}
	if (!any)
		return;
	/* every pixel of a covered quad gets its weights: helpers and derivatives read them */
	for (unsigned int y = 0; y < tile_h(e); y += QUAD_PX)
		for (unsigned int x = 0; x < tile_w(e); x += QUAD_PX) {
			unsigned int q0 = y * TILE_ROW_PX + x;

			if (!(c->in[q0] || c->in[q0 + 1] || c->in[q0 + TILE_ROW_PX] ||
			      c->in[q0 + TILE_ROW_PX + 1]))
				continue;
			pixel_weights(c, tile, p->v, v, order, area, q0);
			pixel_weights(c, tile, p->v, v, order, area, q0 + 1);
			pixel_weights(c, tile, p->v, v, order, area, q0 + TILE_ROW_PX);
			pixel_weights(c, tile, p->v, v, order, area, q0 + TILE_ROW_PX + 1);
		}
	shade(e, tile, p->pds, c, ispb);
	if (!punch)
		return;
	for (unsigned int i = 0; i < SGXEMU_TILE_PIXELS; i++) {
		if (!st->pend[i] || c->killed[i])
			continue;
		if (sten)
			tile->stencil[i] = stencil_op(FIELD_GET(ISPC_ZPASS_MASK, ispc),
						      tile->stencil[i], sref, swmask);
		if (!(ispa & ISPA_DWRITE_OFF_FLAG))
			tile->depth[i] = st->pend_z[i];
	}
}

static void scene_triangles(struct sgxemu *e, struct sgx545_3d *st, struct sgxemu_tile *tile,
			    const struct sgxemu_ta_scene *sc)
{
	/* the scene's boxes are in square tiles; a 16-row tile lies in one of them */
	unsigned int tx = tile->x0 / SGXEMU_TILE_PX, ty = tile->y0 / SGXEMU_TILE_PX;

	for (size_t n = 0; n < sc->n; n++) {
		const struct sgxemu_ta_prim *p = &sc->prim[n];

		if (tx < p->tx0 || tx > p->tx1 || ty < p->ty0 || ty > p->ty1)
			continue;
		triangle(e, st, tile, p, sc->pool + p->sets);
	}
}

/* ---- tiles and renders ------------------------------------------------------- */

static void pixel_event(struct sgxemu *e, struct sgx545_3d *st, struct sgxemu_tile *tile,
			uint32_t in1, bool last)
{
	static struct sgxemu_pds_out out;
	uint32_t in[SGX545_PDS_INPUTS] = { 0 };
	unsigned int core = tile->core;

	if (sgx535(e)) {
		in[PE_IN0] = FIELD_PREP(SGX535_PE_IN0_X_MASK, tile->x0 / SGX535_PE_IN0_UNIT_PX) |
			     FIELD_PREP(SGX535_PE_IN0_Y_MASK, tile->y0 / SGX535_PE_IN0_UNIT_PX);
		in1 |= last ? SGX535_PE_IN1_LAST_FLAG : 0;
	} else if (in1 == PE_IN1_VAL_END_OF_TILE) {
		in[PE_IN0] = FIELD_PREP(PE_IN0_X_MASK, tile->x0 / SGX545_TILE_W_PX) |
			     FIELD_PREP(PE_IN0_Y_MASK, tile->y0 / SGX545_TILE_H_PX);
	}
	in[PE_IN1] = in1;
	sgxemu_logf(e, SGXEMU_TRACE_TASKS_FLAG, "3D: pixel event in0 0x%08x in1 0x%08x",
		    in[PE_IN0], in[PE_IN1]);
	if (sgxemu_pds545_run(e, core, reg(e, core, SGX545_CR_PIXEL_EVENT_PDS),
			      reg(e, core, SGX545_CR_PIXEL_EVENT_ROWS), in, SGXEMU_PDS545_PRIMARY,
			      &out))
		return;
	st->pbe_half = false;
	if (out.launched)
		run_task(e, tile, out.doutu[0], out.pa, out.npa);
}

static void one_tile(struct sgxemu *e, struct sgx545_3d *st, struct sgxemu_tile *tile,
		     unsigned int core, unsigned int tx, unsigned int ty,
		     const struct sgxemu_ta_scene *sc, bool last)
{
	float bg_depth = f32(reg(e, core, SGX545_CR_ISP_BG_DEPTH));
	uint32_t bgo = reg(e, core, SGX545_CR_ISP_BG_OBJECT);

	memset(tile->o, 0, sizeof(tile->o));
	memset(tile->stencil, 0, sizeof(tile->stencil));
	memset(tile->visible, 1, sizeof(tile->visible));
	for (unsigned int i = 0; i < SGXEMU_TILE_PIXELS; i++)
		tile->depth[i] = bg_depth;
	tile->core = core;
	tile->x0 = tx * tile_w(e);
	tile->y0 = ty * tile_h(e);
	if (bgo & SGX545_CR_ISP_BG_OBJECT_ON_FLAG)
		background(e, st, tile, reg(e, core, SGX_CR_BIF_3D_REQ_BASE) +
				FIELD_GET(SGX545_CR_ISP_BG_OBJECT_BLOCK_MASK, bgo) *
				SGX545_BG_OBJECT_BLOCK_UNIT_BYTES);
	if (sc)
		scene_triangles(e, st, tile, sc);
	pixel_event(e, st, tile, PE_IN1_VAL_END_OF_TILE, last);
	e->stats.tiles++;
}

static void render_core(struct sgxemu *e, struct sgx545_3d *st, unsigned int core,
			const struct sgxemu_ta_scene *sc)
{
	struct sgxemu_tile *tile = e->tile;
	unsigned int fx, fy, lx, ly, n = 0;
	uint32_t zls = reg(e, core, SGX545_CR_ZLS_CTL);

	if (reg(e, core, SGX545_CR_3D_RENDER_TYPE) == SGX545_CR_3D_RENDER_TYPE_VAL_TRANSFER) {
		uint32_t f = reg(e, core, SGX545_CR_3D_FIRST_TILE);
		uint32_t l = reg(e, core, SGX545_CR_3D_LAST_TILE);

		fx = FIELD_GET(SGX545_3D_TILE_X_MASK, f);
		fy = FIELD_GET(SGX545_3D_TILE_Y_MASK, f);
		lx = FIELD_GET(SGX545_3D_TILE_X_MASK, l);
		ly = FIELD_GET(SGX545_3D_TILE_Y_MASK, l);
	} else {
		uint32_t s = reg(e, core, SGX545_CR_TE_SCREEN);

		fx = fy = 0;
		lx = FIELD_GET(SGX545_CR_TE_SCREEN_X_MASK, s);
		ly = FIELD_GET(SGX545_CR_TE_SCREEN_Y_MASK, s);
	}
	if ((zls & (SGX545_CR_ZLS_CTL_LOAD_B1_FLAG | SGX545_CR_ZLS_CTL_STORE_B2_FLAG)) &&
	    !st->zls_logged) {
		sgxemu_logf(e, SGXEMU_TRACE_TASKS_FLAG,
			    "3D: ZLS control 0x%08x: the ZLS is not modeled", zls);
		st->zls_logged = true;
	}
	for (unsigned int ty = fy; ty <= ly; ty++)
		for (unsigned int tx = fx; tx <= lx; tx++) {
			if (n++ >= TILES_MAX) {
				sgxemu_fail(e, "3D: more than %u tiles (%u..%u x %u..%u)",
					    TILES_MAX, fx, lx, fy, ly);
				return;
			}
			/* the SGX535: a one-tile range never sets in1 b2 (sgx535.md) */
			one_tile(e, st, tile, core, tx, ty, sc,
				 tx == lx && ty == ly && (fx != lx || fy != ly));
		}
	if (n && !sgx535(e))
		pixel_event(e, st, tile, PE_IN1_VAL_END_OF_RENDER, true);
}

bool sgxemu_3d545_write(struct sgxemu *e, unsigned int core, uint32_t off, uint32_t v)
{
	struct sgx545_3d *st;

	if (off != SGX545_CR_3D_KICK)
		return false;
	e->core[core].w[off / 4] = v;
	st = state(e);
	if (st)
		st->kicked |= BIT(core);
	sgxemu_logf(e, SGXEMU_TRACE_TASKS_FLAG, "3D kick 0x%08x on core %u", v, core);
	return true;
}

/* a SOFT_RESET of the USE: a held transfer starts */
void sgxemu_3d545_use_reset(struct sgxemu *e)
{
	struct sgx545_3d *st = e->r545;

	if (!st)
		return;
	st->use_held = false;
	st->kicked |= st->held;
	st->held = 0;
}

bool sgxemu_3d545_pending(const struct sgxemu *e)
{
	return e->r545 && e->r545->kicked;
}

void sgxemu_3d545_run(struct sgxemu *e)
{
	struct sgx545_3d *st = e->r545;
	uint32_t kicked, edm_sa[128];

	if (!st)
		return;
	kicked = st->kicked;
	st->kicked = 0;
	for (unsigned int c = 0; c < e->p->cores; c++) {
		const struct sgxemu_ta_scene *sc = NULL;
		bool transfer = reg(e, c, SGX545_CR_3D_RENDER_TYPE) ==
				SGX545_CR_3D_RENDER_TYPE_VAL_TRANSFER;

		if (!(kicked & BIT(c)))
			continue;
		if (c) {
			sgxemu_fail(e, "3D: a kick on core %u: one core is modeled", c);
			continue;
		}
		/* hardware (SGX535): after a transfer the next one's pixel tasks wait for a
		 * SOFT_RESET USE pulse */
		if (sgx535(e) && transfer && st->use_held) {
			sgxemu_logf(e, SGXEMU_TRACE_TASKS_FLAG,
				    "3D: the transfer waits: no USE soft reset since the last one");
			st->held |= BIT(c);
			continue;
		}
		if (!transfer) {
			sc = st->scene_set ? st->scene : sgxemu_ta545_scene(e);
			if (sc && !st->scene_set && !sc->closed)
				sc = NULL;
		}
		e->stats.renders++;
		/* model: the pixel PDS's secondaries are the 3D's own; the core's sa stays the
		 * EDM's (its control block's address), as the TA keeps them (sgx545_ta.c) */
		memcpy(edm_sa, e->sa[0], sizeof(edm_sa));
		memcpy(e->sa[0], st->sa, sizeof(st->sa));
		render_core(e, st, c, sc);
		st->use_held = sgx535(e) && transfer;
		memcpy(st->sa, e->sa[0], sizeof(st->sa));
		memcpy(e->sa[0], edm_sa, sizeof(edm_sa));
		/* the scene's pages go back before the end is raised, so a task the end starts
		 * sees both (as sgx544_3d.c) */
		if (sc && reg(e, c, SGX545_CR_DPM_PAGE_RELEASE))
			sgxemu_raise(e, c, SGX_CR_EVENT_STATUS,
				     SGX_CR_EVENT_STATUS_DPM_COMMIT_FLAG);
		sgxemu_raise(e, c, SGX_CR_EVENT_STATUS,
			     SGX_CR_EVENT_STATUS_PIXELBE_END_RENDER_FLAG);
		if (sc && !st->scene_set)
			sgxemu_ta545_drawn(e);
	}
}

/* ---- the PBE ----------------------------------------------------------------- */

static uint32_t chan(uint32_t o0, uint32_t mask, uint32_t to_mask)
{
	uint32_t v = FIELD_GET(mask, o0), max = FIELD_GET(to_mask, to_mask);

	return FIELD_PREP(to_mask, (v * max + U8_MAX_VAL / 2) / U8_MAX_VAL);
}

/* o0 as format @fmt stores it; false for a format not modeled */
static bool pbe_pixel(uint32_t o0, unsigned int fmt, uint32_t *px)
{
	switch (fmt) {
	case PBE_SIDE_FORMAT_VAL_BGRA8888:
		*px = o0;
		return true;
	case PBE_SIDE_FORMAT_VAL_RGBA8888:
		*px = (o0 & ~(PX8888_B0_MASK | PX8888_B2_MASK)) |
		      FIELD_PREP(PX8888_B0_MASK, FIELD_GET(O0_R_MASK, o0)) |
		      FIELD_PREP(PX8888_B2_MASK, FIELD_GET(O0_B_MASK, o0));
		return true;
	case PBE_SIDE_FORMAT_VAL_RGB565:
		*px = chan(o0, O0_R_MASK, PX565_R_MASK) | chan(o0, O0_G_MASK, PX565_G_MASK) |
		      chan(o0, O0_B_MASK, PX565_B_MASK);
		return true;
	case PBE_SIDE_FORMAT_VAL_RGBA5551:
		*px = chan(o0, O0_A_MASK, PX1555_A_MASK) | chan(o0, O0_R_MASK, PX1555_R_MASK) |
		      chan(o0, O0_G_MASK, PX1555_G_MASK) | chan(o0, O0_B_MASK, PX1555_B_MASK);
		return true;
	case PBE_SIDE_FORMAT_VAL_RGBA4444:
		*px = chan(o0, O0_A_MASK, PX4444_A_MASK) | chan(o0, O0_R_MASK, PX4444_R_MASK) |
		      chan(o0, O0_G_MASK, PX4444_G_MASK) | chan(o0, O0_B_MASK, PX4444_B_MASK);
		return true;
	}
	return false;
}

static bool pbe_store(struct sgxemu *e, struct sgxemu_tile *tile, const uint32_t pbe[PBE_WORDS],
		      uint32_t side)
{
	unsigned int xmin = FIELD_GET(PBE_W0_X_MASK, pbe[0]);
	unsigned int ymin = FIELD_GET(PBE_W0_Y_MASK, pbe[0]);
	unsigned int xmax = FIELD_GET(PBE_W0_X_MASK, pbe[1]);
	unsigned int ymax = FIELD_GET(PBE_W0_Y_MASK, pbe[1]);
	unsigned int pitch = (FIELD_GET(PBE_W2_PITCH_MASK, pbe[2]) + 1) * PBE_PITCH_UNIT_PX;
	/* SGX535: b2 is the full-tile flag, not a format bit (board: sideband 0x004 = 8888) */
	unsigned int fmt = FIELD_GET(PBE_SIDE_FORMAT_MASK & ~(sgx535(e) ?
					SGX535_PBE_SIDE_FULL_TILE_FLAG : 0), side), bpp;
	uint32_t addr = pbe[3] & PBE_W3_ADDR_MASK, dummy;
	bool twiddled = side & PBE_SIDE_TWIDDLED_FLAG;

	sgxemu_logf(e, SGXEMU_TRACE_TASKS_FLAG,
		    "PBE: tile %u,%u words %08x %08x %08x %08x sideband 0x%08x", tile->x0, tile->y0,
		    pbe[0], pbe[1], pbe[2], pbe[3], side);
	/* b15 clear writes nothing (STATE.md "PBE words") */
	if (!(pbe[2] & PBE_W2_WRITE_FLAG))
		return true;
	if (e->p->family == SGXEMU_FAMILY_SGX535 && !(side & SGX535_PBE_SIDE_FULL_TILE_FLAG))
		sgxemu_logf(e, SGXEMU_TRACE_TASKS_FLAG,
			    "PBE: sideband b2 clear: the SGX535 writes half the tile (not modeled)");
	if (pbe[2] & (PBE_W2_ROTATE_MASK | PBE_W2_DOWNSCALE_MASK)) {
		sgxemu_fail(e, "3D: a rotated or downscaled PBE store (0x%08x) is not modeled",
			    pbe[2]);
		return false;
	}
	if (!pbe_pixel(0, fmt, &dummy)) {
		sgxemu_fail(e, "3D: PBE format %u is not modeled", fmt);
		return false;
	}
	bpp = fmt <= PBE_SIDE_FORMAT_VAL_RGBA8888 ? 4 : 2;
	for (unsigned int y = 0; y < tile_h(e); y++) {
		uint8_t row[SGX545_TILE_W_PX * 4];
		unsigned int py = tile->y0 + y, first = 0, n = 0;

		if (py < ymin || py > ymax)
			continue;
		for (unsigned int x = 0; x < tile_w(e); x++) {
			unsigned int px = tile->x0 + x;
			uint32_t v;

			if (px < xmin || px > xmax)
				continue;
			pbe_pixel(tile->o[y * TILE_ROW_PX + x][0], fmt, &v);
			if (twiddled) {
				uint32_t at = sgxemu_tex545_twiddle(px, py, xmax + 1, ymax + 1);

				at = addr + at * bpp;

				if (sgxemu_mmu_write(e, tile->core, SGXEMU_REQ_3D,
						     SGX545_BIF_REQ_ISP_SHIFT, at, &v, bpp))
					goto fault;
				continue;
			}
			if (!n)
				first = px;
			memcpy(row + n * bpp, &v, bpp);
			n++;
		}
		if (n && sgxemu_mmu_write(e, tile->core, SGXEMU_REQ_3D, SGX545_BIF_REQ_ISP_SHIFT,
					  addr + (py * pitch + first) * bpp, row, n * bpp))
			goto fault;
	}
	e->stored = true;
	e->store_va = addr;
	e->store_w = xmax + 1;
	e->store_h = ymax + 1;
	e->store_pitch = pitch;
	tile->stores++;
	return true;
fault:
	sgxemu_fail(e, "3D: the PBE's store to 0x%08x faulted", addr);
	return true;
}

bool sgxemu_3d545_emit(struct sgxemu *e, struct sgxemu_task *t, const struct usse1_emit *em)
{
	struct sgx545_3d *st = e->r545;
	struct sgxemu_tile *tile = t->pix ? t->pix->tile : NULL;
	uint32_t v0, v1;

	if (!st || !tile) {
		sgxemu_fail(e, "emit.t0 at 0x%08x outside a 3D task", t->pc);
		return false;
	}
	if (!usse1_read(e, t, &em->s0, USSE1_SLOT_SRC0, 0, &v0) ||
	    !usse1_read(e, t, &em->s1, USSE1_SLOT_SRC1, 0, &v1)) {
		sgxemu_fail(e, "emit.t0 at 0x%08x: a source the model can't read", t->pc);
		return false;
	}
	if (!em->end) {
		st->pbe[0] = v0;
		st->pbe[1] = v1;
		st->pbe_half = true;
		return true;
	}
	if (!st->pbe_half) {
		tile->render_ended = true;
		return true;
	}
	st->pbe[2] = v0;
	st->pbe[3] = v1;
	st->pbe_half = false;
	return pbe_store(e, tile, st->pbe, em->imm);
}

void sgxemu_3d545_free(struct sgxemu *e)
{
	free(e->r545);
	e->r545 = NULL;
}

void sgxemu_3d545_set_scene(struct sgxemu *e, const struct sgxemu_ta_scene *sc)
{
	struct sgx545_3d *st = state(e);

	if (!st)
		return;
	st->scene_set = sc != NULL;
	st->scene = sc;
}
