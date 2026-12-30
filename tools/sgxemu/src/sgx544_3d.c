// SPDX-License-Identifier: MIT
/* Copyright © 2026 Andrew Haines */

/*
 * The SGX544's 3D: what a kick of 0x0428 does with the registers a 3D-only
 * render's command left (sgxemu_hw.h, "The SGX544 3D"). For each tile it walks
 * it runs the background object over the tile, then the objects of the tile's
 * control stream, then the pixel-event program, whose end-of-tile task emits
 * the tile to the pixel back end (PBE). After the last tile the pixel event
 * runs once more for the end of the render, and EVENT_STATUS b18 is raised.
 *
 * Sources: docs/porting/cores/sgx544-a31.md ("End of tile", the rounds of the
 * TA bring-up), mesa/src/gallium/winsys/sgx/drm/sgx544_words.h (the words our
 * driver writes and the hardware ran), drm/powervr_sgx/pvrsgx_transfer.c.
 * model (G), where the docs are silent:
 *  - a tile's end runs the pixel event with condition A (cc 3) set, the end
 *    of the render with neither; condition B (cc 4) is never set;
 *  - an end-of-tile event's in0 is as emulator probes 8 and 9 read it (PE_IN0_*);
 *    the end of render's in0 is 0 (not read), and in1 is 0 (probe 9 read 0);
 *  - the end-of-tile emit (emit.t0 with lo b21-25 = 25) reads r0-r5, the end
 *    of render's (9) nothing;
 *  - core 0 walks 0x0408 and every other core the master's 0x0510; a transfer
 *    (render type 3) is all core 0's;
 *  - an object is the driver's host-written one (sgx544_object()): ISP words
 *    A, B, C, the vertex format, the sets word, then x/y and z for three
 *    vertices; its PDS words and TSP words are the nine words before the ISP
 *    words the stream points at;
 *  - the registers a pixel task sees are its own (the window's r/pa overlap,
 *    sgx544-a31.md "The temps count and the r/pa overlap", is not modeled).
 */
#include <float.h>
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pixel.h"
#include "usse2_jit.h"

/* the background block (sgx544_words.h SGX544_BG_*) */
#define BG_WORDS			24
#define BG_SECONDARY_WORD		0
#define BG_PCTL_WORD			1
#define BG_PRIMARY_WORD			2
#define BG_WIDTH_WORD			18
#define BG_WIDTH_MASK			GENMASK(31, 16)
#define BG_HEIGHT_WORD			20
#define BG_HEIGHT_MASK			GENMASK(23, 8)
#define BG_SIZE_BIAS_PX			0x1000
/* a PDS state word: the address in 16-byte units, b27-31 the data words over 4 */
#define PDS_STATE_ADDR_MASK		GENMASK(26, 0)
#define PDS_STATE_ADDR_UNIT_BYTES	16
#define PDS_STATE_DATA_MASK		GENMASK(31, 27)
#define PDS_STATE_DATA_UNIT_WORDS	4
/*
 * The pixel control word (an object's or the background's second PDS word). C (2026-12-11,
 * A31): b13 sets address bit 31 of the primary program's fetch, b14 the secondary's, so
 * programs can live from 0x80000000 up while the state word holds only b0-26 << 4.
 */
#define PCTL_PRIMARY_ADDR_B31_SHIFT	13
#define PCTL_PRIMARY_ADDR_B31_FLAG	BIT(PCTL_PRIMARY_ADDR_B31_SHIFT)
#define PCTL_SECONDARY_ADDR_B31_SHIFT	14
#define PCTL_SECONDARY_ADDR_B31_FLAG	BIT(PCTL_SECONDARY_ADDR_B31_SHIFT)
#define PDS_ADDR_B31_SHIFT		31
#define PDS_ADDR_B31_FLAG		BIT(PDS_ADDR_B31_SHIFT)
/* the region array (sgx544_words.h SGX544_RGN_*) */
#define RGN_ENTRY_WORDS			3
#define RGN_W0_Y_MASK			GENMASK(7, 0)
#define RGN_W0_OUTSIDE_SHIFT		9
#define RGN_W0_OUTSIDE_FLAG		BIT(RGN_W0_OUTSIDE_SHIFT)
#define RGN_W0_X_MASK			GENMASK(23, 16)
#define RGN_W0_B28_SHIFT		28
#define RGN_W0_B28_FLAG			BIT(RGN_W0_B28_SHIFT)
#define RGN_W0_B31_SHIFT		31
#define RGN_W0_B31_FLAG			BIT(RGN_W0_B31_SHIFT)
#define RGN_W0_LAST_FLAGS		(RGN_W0_B28_FLAG | RGN_W0_B31_FLAG)
#define RGN_W1_WORD			1
#define RGN_COORD_PX			16
/* the largest array: the region headers' 8-bit coordinates' 4096 pixels a side, 128 tiles (a 3072 x
 * 3072 target's, sgx544_words.h SGX544_RGN_ENTRIES_MAX, is 96 a side; sgx544-a31.md, "Render
 * targets past 2048") */
#define RGN_SIDE_TILES_MAX		128
#define RGN_ENTRIES_MAX			(RGN_SIDE_TILES_MAX * RGN_SIDE_TILES_MAX)
/* the control stream */
#define STREAM_RAW_TERMINATE		0xc0000000u
#define STREAM_PTR_B26_SHIFT		26
#define STREAM_PTR_B26_FLAG		BIT(STREAM_PTR_B26_SHIFT)
#define STREAM_PTR_DWORDS_MASK		GENMASK(25, 0)
#define STREAM_PTR_TOP_MASK		GENMASK(31, 27)
#define STREAM_WORDS_MAX		4096
/* the object (sgx544_object()) */
#define OBJ_PDS_WORDS			3
#define OBJ_TSP_WORDS			2
#define OBJ_VERTICES			3
#define OBJ_BEFORE_ISP_WORDS		(OBJ_PDS_WORDS + OBJ_TSP_WORDS * OBJ_VERTICES)
#define OBJ_ISP_A			0
#define OBJ_VTX_FIRST			5	/* after ISP A, B, C, the format and the sets word */
#define OBJ_VTX_WORDS			2
#define OBJ_WORDS			(OBJ_BEFORE_ISP_WORDS + OBJ_VTX_FIRST + OBJ_VTX_WORDS * OBJ_VERTICES)
#define OBJ_VTX_X_MASK			GENMASK(31, 16)
#define OBJ_VTX_Y_MASK			GENMASK(15, 0)
#define OBJ_VTX_BIAS			0x4000
#define OBJ_VTX_SUBPIXELS		16.0f
#define ISPA_DCMP_MASK			GENMASK(24, 22)
#define   ISPA_DCMP_VAL_NEVER		0
#define   ISPA_DCMP_VAL_LESS		1
#define   ISPA_DCMP_VAL_EQUAL		2
#define   ISPA_DCMP_VAL_LEQUAL		3
#define   ISPA_DCMP_VAL_GREATER		4
#define   ISPA_DCMP_VAL_NOTEQUAL	5
#define   ISPA_DCMP_VAL_GEQUAL		6
#define   ISPA_DCMP_VAL_ALWAYS		7
#define ISPA_DWRITE_OFF_SHIFT		20
#define ISPA_DWRITE_OFF_FLAG		BIT(ISPA_DWRITE_OFF_SHIFT)
#define ISPA_NO_COLOR_SHIFT		21
#define ISPA_NO_COLOR_FLAG		BIT(ISPA_NO_COLOR_SHIFT)
/*
 * The stencil (sgx544_words.h SGX544_ISPA_* and SGX544_ISPC_*, the SGX545's layout): ISP A
 * b0-7 the reference and b8 the C word on; ISP C the write and compare masks, the three ops
 * and the compare in GL's order. model: GL's stencil test, then the depth test, each op as
 * GL defines it.
 */
#define ISPA_SREF_MASK			GENMASK(7, 0)
#define ISPA_ISPC_SHIFT			8
#define ISPA_ISPC_FLAG			BIT(ISPA_ISPC_SHIFT)
#define ISPC_WMASK_MASK			GENMASK(7, 0)
#define ISPC_CMASK_MASK			GENMASK(15, 8)
#define ISPC_ZPASS_MASK			GENMASK(18, 16)
#define ISPC_ZFAIL_MASK			GENMASK(21, 19)
#define ISPC_SFAIL_MASK			GENMASK(24, 22)
#define ISPC_FUNC_MASK			GENMASK(27, 25)
#define   ISPC_OP_VAL_KEEP		0
#define   ISPC_OP_VAL_ZERO		1
#define   ISPC_OP_VAL_REPLACE		2
#define   ISPC_OP_VAL_INCR		3
#define   ISPC_OP_VAL_DECR		4
#define   ISPC_OP_VAL_INVERT		5
#define   ISPC_OP_VAL_INCR_WRAP		6
#define   ISPC_OP_VAL_DECR_WRAP		7
#define STENCIL_MAX			0xff
/*
 * The visible bits (sgx544_words.h SGX544_ISPA_PASS_TYPE_VAL_VIEWPORT_GENERATE): a pass-type-3
 * object writes the bit under it and nothing else, ISP C b25-27 1 setting it and 0 resetting
 * it; a pixel whose bit is clear is not drawn. Every bit is set when a render starts (model:
 * when each tile starts, as the model renders a tile at a time).
 */
/*
 * The polygon offset (sgx544-a31.md "Spec answers", Q3; sgx544_words.h SGX544_ISPB_*): ISP B
 * b16-20 the units and b21-25 the factor, signed 5-bit whole numbers. A unit is
 * 2^(DEPTH_BIAS's signed low byte + 23) float32 steps at the pixel's depth (hardware). model:
 * the factor scales GL's maximum depth slope, max(|dz/dx|, |dz/dy|), a pixel.
 */
#define ISPB_UNITS_MASK			GENMASK(20, 16)
#define ISPB_FACTOR_MASK		GENMASK(25, 21)
#define ISPB_OFFSET_BITS		5
#define DEPTH_BIAS_LOG2_BITS		8
#define DEPTH_BIAS_LOG2_VAL_STEP	(-23)	/* one float32 step */
#define F32_MANTISSA_BITS		23
#define ISPA_PASS_TYPE_MASK		GENMASK(27, 25)
#define   ISPA_PASS_TYPE_VAL_OPAQUE	0
#define   ISPA_PASS_TYPE_VAL_VIEWPORT_GENERATE 3
#define   ISPA_PASS_TYPE_VAL_PUNCH_THROUGH 4	/* a discarding draw: shade, then write depth */
/*
 * The SGX530's depth-feedback pass type (usse2-isa.md "Writing pixel depth"). On the A31 a
 * depthf in a discarding program's atst8 slot writes its pa float as the pixel's depth under
 * pass type 5 and pass type 4 alike, and under pass type 0 writes none (hardware, 2026-12-27,
 * sgx544-a31.md "Several color targets on the A31", D1). model: pass type 5 shades, then
 * writes depth, as pass type 4 does; only depthf and a kill that kept every pixel were run
 * under it. Pass types 1, 2, 6 and 7 with a depthf were not run; the model writes none there.
 */
#define   ISPA_PASS_TYPE_VAL_DEPTH_FEEDBACK 5
#define   ISPC_FUNC_VAL_VISIBLE_RESET	0
#define   ISPC_FUNC_VAL_VISIBLE_SET	1
/*
 * An occlusion query's draw (sgx544_words.h SGX544_ISPA_VIS_* and SGX544_ISPB_VIS_INDEX_MASK;
 * sgxemu_hw.h SGX544_CR_VIS_RESULTS_BASE): ISP A b14 the test, b18 its set op, ISP B b0-11
 * the result word's index. The word gets 1 when a sample passes the depth and stencil
 * tests, never a count. model: a punch-through draw's samples are not counted (measured
 * on the SGX545, not on this core: sgx_state.c's queries comment).
 */
#define ISPA_VIS_TEST_SHIFT		14
#define ISPA_VIS_TEST_FLAG		BIT(ISPA_VIS_TEST_SHIFT)
#define ISPB_VIS_INDEX_MASK		GENMASK(11, 0)
#define VIS_RESULT_PASSED_VAL		1u
/* the end-of-tile task's registers (sgx544_words.h SGX544_EOT_*) */
#define EOT_R0_CHAN_MASK		GENMASK(23, 20)
#define   EOT_R0_CHAN_VAL_DIRECT	0
#define   EOT_R0_CHAN_VAL_ROTL8		3
#define EOT_CHAN_ROTL8_BITS		8
#define EOT_R2_HALF_PITCH_MASK		GENMASK(15, 0)
#define EOT_PITCH_UNIT_PX		2
#define EOT_R5_WIDTH_MASK		GENMASK(11, 0)
#define EOT_R5_HEIGHT_MASK		GENMASK(23, 12)
/*
 * Several PBE emits in one end-of-tile task (hardware, A31 rev 1.1.5, 2026-12-27,
 * sgx544-a31.md "Several color targets on the A31"): each emit takes its own r0-r5, so each
 * target its own format; every emit stores o0, whatever r3 holds; r5 b31 is set on every emit
 * but the last. Without b31 on an emit that another follows, each tile gets only one of them
 * and the GPU stays wedged until a reset; with an even number of emits a tile (2, 4, 6) the
 * render never finishes, and an empty emit (r4 1, r5 0) at the end pads the count to odd.
 * model: both hangs are reported as errors (sgxemu_fail()) and the stores are made as asked;
 * the render finishes.
 */
#define EOT_R5_CHAIN_SHIFT		31
#define EOT_R5_CHAIN_FLAG		BIT(EOT_R5_CHAIN_SHIFT)
#define EOT_EMITS_ODD_MASK		1u
#define EOT_REG_CTL			0
#define EOT_REG_DST			1
#define EOT_REG_PITCH			2
#define EOT_REG_EXTENT			5
#define EOT_REG_EMPTY			4
/*
 * The empty emit (sgx544_words.h SGX544_STORE2_*): r4 1 and r5 0, which stores no color. A 1 x 1
 * target's own emit has r5 0 too (its width and height less one) and r4 0, and its pixel is
 * stored (hardware: the A31, S4 and Fire pass dEQP's fragment executor cases, which draw into
 * 1 x 1 targets, shaders.builtin_variable.*, census 2026-12-29)
 */
#define EOT_R4_VAL_EMPTY		1
#define PBE_BYTES_PER_PX		4
/* the emit's unit, lo b21-25 (sgx544_words.h SGX544_EMIT_LO_*) */
#define EMIT_L_VAL_PBE			25
#define EMIT_L_VAL_END_OF_RENDER	9
#define EMIT_L_RESOLVE_SHIFT		1	/* lo b22: average four samples */
#define EMIT_L_RESOLVE_FLAG		BIT(EMIT_L_RESOLVE_SHIFT)
/*
 * An end-of-tile event's in0 (our own emulator probes 8 and 9 on the tablet, 2026-12-23; copies of
 * 32 x 32, 64 x 64 and 128 x 128 on the A31's two cores). The tile's position is in 16-pixel
 * units, so a 32-pixel tile's is even: x in b0-7 and y in b8-15. The 128 x 128 copy read
 * 0, 2, 4 and 6 in both bytes, and its events came in rising order, with b8-15 the slower,
 * so b8-15 is y if the tiles run in rows (probable). b16 was set on the render's last tile
 * alone: 32 x 32 0x00030000, 64 x 64 0x00030202, 128 x 128 0x00030606. b17 was set on every
 * event. A region render's last tile is taken as each core's last region (a guess).
 */
#define PE_IN0_X_MASK			GENMASK(7, 0)
#define PE_IN0_Y_MASK			GENMASK(15, 8)
#define PE_IN0_LAST_TILE_SHIFT		16
#define PE_IN0_LAST_TILE_FLAG		BIT(PE_IN0_LAST_TILE_SHIFT)
#define PE_IN0_END_OF_TILE_SHIFT	17
#define PE_IN0_END_OF_TILE_FLAG		BIT(PE_IN0_END_OF_TILE_SHIFT)
#define PE_IN0_POS_UNIT_PX		16
/* the DOUTI's data word (sgx544_words.h SGX544_DOUTI_*) */
#define DOUTI_SAMPLE_MASK		GENMASK(3, 0)
#define   DOUTI_SAMPLE_VAL_NONE		15
#define DOUTI_SET_MASK			GENMASK(15, 12)
#define   DOUTI_SET_VAL_NONE		15	/* a sample's word that iterates nothing */
/* a sampling DOUTI's coordinate kind (sgx544_words.h SGX544_DOUTS_KIND_*) */
#define DOUTI_KIND_MASK			GENMASK(9, 8)
#define   DOUTI_KIND_VAL_PLAIN		1
#define   DOUTI_KIND_VAL_PROJECTIVE	2
#define   DOUTI_KIND_VAL_CUBE		3
#define CUBE_R_COMP			2	/* a cube sample's set: x, y, then z */
/* a merged DOUTI's iterated set as F16 (sgx544_words.h SGX544_DOUTS_ITER_F16_FLAG) */
#define DOUTI_ITER_F16_MASK		GENMASK(29, 29)
/* a DOUTT's return form (its MOVS b4-5; sgx544_words.h: the F16 and F32 words) */
#define DOUTT_RET_VAL_U8		0
#define DOUTT_RET_VAL_F16		2
#define DOUTT_RET_VAL_F32		3
/* a quad's x neighbor: the pixel index's bit 0 */
#define QUAD_X_BIT			1u
#define QUAD_PX				2	/* a quad's side */
/* the set that is the pixel's position, the compiler's gl_FragCoord set: x and y at pixel
 * centers in the target's row order (sgx_frame544.h, SGX544_LOAD_POS_SET; the background
 * load iterates it). Its z and 1/w are PDS.md's on the SGX545, not seen on the SGX544. */
#define DOUTI_SET_VAL_POSITION		13
#define DOUTI_POSITION_COMPS_MAX	4	/* x, y, z, 1/w (docs/PDS.md "DOUTI") */
#define DOUTI_POSITION_Z		2
#define DOUTI_POSITION_RHW		3
#define PIXEL_CENTER			0.5f
#define DOUTI_COMPS_MASK		GENMASK(23, 22)
#define DOUTI_LAST_SHIFT		25
#define DOUTI_LAST_FLAG			BIT(DOUTI_LAST_SHIFT)
/*
 * a sampling DOUTI's last-word bit is b11 (sgx544_words.h SGX544_DOUTS_LAST_FLAG), not b25,
 * which every sampling word the driver writes has set. The PDS's two-sample form (A31
 * 2026-12-28) clears b11 alone in its first word, which
 * iterates a varying and samples: the second DOUTI, sampling alone, still runs, its texel
 * after the first's (clearing b25 too reset the GPU)
 */
#define DOUTS_LAST_SHIFT		11
#define DOUTS_LAST_FLAG			BIT(DOUTS_LAST_SHIFT)
/* the rasterizer (model): positions snapped to 1/16 pixel, sampled at the pixel center */
#define RASTER_SUBPIXELS		16.0
#define RASTER_CENTER			0.5
#define SPAN_MARGIN_PX			1.0	/* tile_span()'s pixels past the box, for safety */
/* instructions a 3D task may run before the model calls it a runaway */
#define TASK_BUDGET			16000000

static uint32_t rd32(struct sgxemu *e, unsigned int core, uint32_t va, bool *ok)
{
	uint8_t b[4];

	if (sgxemu_mmu_read(e, core, SGXEMU_REQ_3D, SGX544_BIF_REQ_ISP_SHIFT, va, b, sizeof(b))) {
		*ok = false;
		return 0;
	}
	return (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
}

static float f32(uint32_t u)
{
	float f;

	memcpy(&f, &u, sizeof(f));
	return f;
}

static uint32_t pds_addr(uint32_t state)
{
	return FIELD_GET(PDS_STATE_ADDR_MASK, state) * PDS_STATE_ADDR_UNIT_BYTES;
}

/* a pixel program's address: the state word's, plus bit 31 when @pctl has @b31_flag */
static uint32_t pixel_pds_addr(uint32_t state, uint32_t pctl, uint32_t b31_flag)
{
	return pds_addr(state) | ((pctl & b31_flag) ? PDS_ADDR_B31_FLAG : 0);
}

/* the data words a state word gives, or -1 (then pds.c's heuristic) */
static int pds_data(uint32_t state)
{
	unsigned int n = FIELD_GET(PDS_STATE_DATA_MASK, state);

	return n ? (int)(n * PDS_STATE_DATA_UNIT_WORDS) : -1;
}

static uint32_t rotr(uint32_t v, unsigned int r)
{
	return v >> r | v << (32 - r);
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

static int sext(uint32_t v, unsigned int bits)
{
	return (int)(v << (32 - bits)) >> (32 - bits);
}

/* One float32 step at @z (its unit in the last place), the polygon offset's unit of 2^0. */
static float f32_step(float z)
{
	if (z == 0.0f || !isfinite(z))
		return ldexpf(1.0f, FLT_MIN_EXP - 1 - F32_MANTISSA_BITS);
	return ldexpf(1.0f, ilogbf(z) - F32_MANTISSA_BITS);
}

/* GL's stencil compare: (ref & mask) against (value & mask) */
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

/* A 3D task's run: false if it stopped (the error is kept, the render goes on). */
static bool run_task(struct sgxemu *e, struct sgxemu_tile *tile, uint32_t w0, int px, int py,
		     const uint32_t *pa, unsigned int npa, bool *killed)
{
	struct sgxemu_pixel pix = { .tile = tile, .px = px, .py = py };
	struct sgxemu_task t;
	unsigned int i = px >= 0 ? (unsigned int)(py * SGXEMU_TILE_PX + px) : 0;

	memset(&t, 0, sizeof(t));
	t.core = tile->core;
	t.pix = &pix;
	t.pc = sgxemu_pds544_doutu_pc(e, tile->core, w0, false);
	t.code_base = sgxemu_pds544_doutu_base(e, tile->core, w0);
	if (npa)
		memcpy(t.pa, pa, (npa < SGXEMU_PDS_ATTRS ? npa : SGXEMU_PDS_ATTRS) * sizeof(uint32_t));
	if (px >= 0)
		memcpy(t.o, tile->o[i], sizeof(tile->o[i]));
	e->stats.pixel_tasks++;
	if (!sgxemu_usse_run(e, &t, TASK_BUDGET))
		return false;
	if (t.killed) {
		/* a discard's atst8 killed the pixel: it writes nothing */
		if (killed)
			*killed = true;
		return true;
	}
	if (px >= 0)
		memcpy(tile->o[i], t.o, sizeof(tile->o[i]));
	return true;
}

/* What the rasterizer hands the shading: the pixels covered, and for a TA triangle the
 * perspective-correct weights of its vertices at each. */
struct coverage {
	bool in[SGXEMU_TILE_PIXELS];
	bool killed[SGXEMU_TILE_PIXELS];	/* set by shade(): a discard killed the pixel */
	/* a pixel shaded only for whether its discard kills it: its color is not written */
	bool kill_only[SGXEMU_TILE_PIXELS];
	/* set by shade(): the pixel's depthf ran, and the depth it gave (usse2.c USSE_DEPTHF_*) */
	bool depth_out[SGXEMU_TILE_PIXELS];
	float out_z[SGXEMU_TILE_PIXELS];
	/* the window z and 1/w at each pixel, linear across the window (the position set) */
	float z[SGXEMU_TILE_PIXELS], rhw[SGXEMU_TILE_PIXELS];
	float w[SGXEMU_TILE_PIXELS][SGXEMU_TA_VERTICES];
	const struct sgxemu_ta_prim *prim;	/* NULL: no sets to iterate */
	const float *sets;
};

/*
 * Set @set's component @k at pixel @i: the first vertex's value and the other two's
 * differences from it, weighted. A value the same at all three vertices is that value
 * exactly at every pixel (hardware, A31 rev 1.1.5, 2026-12-28: a constant F32 color iterated
 * across a quad and stored as a word, dEQP-VK.pipeline.monolithic.bind_buffers_2.*; the
 * weighted sum of the three values was one ulp off). model: the sum's other roundings.
 * An infinity at all three vertices is not a constant: the differences are NaN, and the pixel
 * reads 0x7fffffff (hardware, A31, 2026-12-28: a flat +inf F32 varying, its value the same at
 * every vertex, came back as 0x7fffffff in a float32 color store, dEQP-VK.spirv_assembly.
 * instruction.graphics.16bit_storage.input_output_float_16_to_32.scalar0_vert).
 * model: that NaN for every NaN the iteration gives.
 * A point's sets are its one vertex's values, an infinity included (hardware, S4 and A31,
 * 2026-12-29: dEQP-GLES3 builtin_functions.precision.*.mediump_fragment.vec4, whose executor draws
 * a 1-px point a value, read ±inf from a flat vec4 iterated as one F32 set and passed, where this
 * NaN failed 4 cases a function). model: no plane at all, the value as it is.
 */
#define ITER_NAN_BITS		0x7fffffffu

static float interp(const struct coverage *c, unsigned int i, unsigned int set, unsigned int k)
{
	const float *s = &c->sets[(size_t)set * SGXEMU_TA_SET_COMPS + k];
	const size_t step = (size_t)c->prim->nsets * SGXEMU_TA_SET_COMPS;
	float v = s[0];

	if (c->prim->point)
		return v;
	for (unsigned int j = 1; j < SGXEMU_TA_VERTICES; j++)
		v += c->w[i][j] * (s[j * step] - s[0]);
	if (isnan(v)) {
		const uint32_t nan_bits = ITER_NAN_BITS;

		memcpy(&v, &nan_bits, sizeof(v));
	}
	return v;
}

/* a set's two components at pixel @i, with their derivatives over its 2 x 2 quad */
/*
 * A PDS sample's coordinate a step below the iterated value (a marked guess, superopt8
 * 2026-12-28): on the A31 a LINEAR PDS sample at a position exactly on one of the filter's
 * 1/64-texel steps takes the step below it (32 lines at k/32 texel, 48 at j/256, glmark2
 * terrain_overlay's blue 88 at half a texel), 1/4096 texel past the step the step itself (17
 * lines), while a dependent read (smp) of the same coordinate from a register takes the step
 * itself, as the model's floor does. So the coordinate the PDS hands the sampler is a little
 * under the value: modeled as one F32 step toward minus infinity. SGXEMU_SAMPLE_EXACT=1: the value
 * as iterated (the model before).
 */
static float sample_nudge(float x)
{
	static int exact = -1;

	if (exact < 0) {
		const char *v = getenv("SGXEMU_SAMPLE_EXACT");

		exact = v && atoi(v) != 0;
	}
	return exact ? x : nextafterf(x, -INFINITY);
}

static void sample_coord(const struct coverage *c, unsigned int i, unsigned int set,
			 struct sgxemu_tex_coord *tc)
{
	unsigned int x0 = i & ~QUAD_X_BIT, x1 = i | QUAD_X_BIT;
	unsigned int y0 = i & ~(unsigned int)SGXEMU_TILE_PX, y1 = i | SGXEMU_TILE_PX;

	memset(tc, 0, sizeof(*tc));
	tc->u = sample_nudge(interp(c, i, set, 0));
	tc->v = sample_nudge(interp(c, i, set, 1));
	tc->derivs = true;
	tc->dudx = interp(c, x1, set, 0) - interp(c, x0, set, 0);
	tc->dvdx = interp(c, x1, set, 1) - interp(c, x0, set, 1);
	tc->dudy = interp(c, y1, set, 0) - interp(c, y0, set, 0);
	tc->dvdy = interp(c, y1, set, 1) - interp(c, y0, set, 1);
}

/* the same for a cube read: the set's first three components are the direction */
static void sample_coord_cube(const struct coverage *c, unsigned int i, unsigned int set,
			      struct sgxemu_tex_coord *tc)
{
	unsigned int x0 = i & ~QUAD_X_BIT, x1 = i | QUAD_X_BIT;
	unsigned int y0 = i & ~(unsigned int)SGXEMU_TILE_PX, y1 = i | SGXEMU_TILE_PX;

	sample_coord(c, i, set, tc);
	tc->cube = true;
	tc->r = interp(c, i, set, CUBE_R_COMP);
	tc->drdx = interp(c, x1, set, CUBE_R_COMP) - interp(c, x0, set, CUBE_R_COMP);
	tc->drdy = interp(c, y1, set, CUBE_R_COMP) - interp(c, y0, set, CUBE_R_COMP);
	tc->quad_dirs = true;
	for (unsigned int k = 0; k < SGXEMU_CUBE_DIR_COMPS; k++) {
		unsigned int q00 = i & ~(QUAD_X_BIT | (unsigned int)SGXEMU_TILE_PX);

		tc->dir00[k] = interp(c, q00, set, k);
		tc->dir10[k] = interp(c, q00 | QUAD_X_BIT, set, k);
		tc->dir01[k] = interp(c, q00 | SGXEMU_TILE_PX, set, k);
	}
}

/* The primary's DOUTIs at pixel @i into @pa after @npa: each iterates its set into the
 * registers after the last, and a sampling one puts its texel after those. */
static bool iterate(struct sgxemu *e, const struct sgxemu_tile *tile, const struct sgxemu_pds_out *prim,
		    const struct coverage *c, unsigned int i, uint32_t pa[SGXEMU_PDS_ATTRS], unsigned int *npa)
{
	unsigned int at = *npa, samples = 0;

	for (unsigned int d = 0; d < prim->ndouti; d++) {
		uint32_t word = prim->douti[d].word;
		unsigned int sampled = FIELD_GET(DOUTI_SAMPLE_MASK, word);
		unsigned int set = FIELD_GET(DOUTI_SET_MASK, word);
		unsigned int comps = FIELD_GET(DOUTI_COMPS_MASK, word) + 1;
		unsigned int regs = prim->douti[d].regs + 1;
		bool samples_too = sampled != DOUTI_SAMPLE_VAL_NONE;
		bool iterates = !samples_too || set != DOUTI_SET_VAL_NONE;

		if (iterates && samples_too && FIELD_GET(DOUTI_ITER_F16_MASK, word)) {
			sgxemu_fail(e, "3D: a merged sample's F16 iteration is not modeled yet");
			return false;
		}
		if (iterates && set == DOUTI_SET_VAL_POSITION && at + regs <= SGXEMU_PDS_ATTRS) {
			/* model: z and 1/w as the depth test and the iteration take them,
			 * linear across the window (the PDS notes' source 0; not measured) */
			float xy[DOUTI_POSITION_COMPS_MAX] = {
				(float)(tile->x0 + i % SGXEMU_TILE_PX) + PIXEL_CENTER,
				(float)(tile->y0 + i / SGXEMU_TILE_PX) + PIXEL_CENTER,
				c->prim ? c->z[i] : 0.0f,
				c->prim ? c->rhw[i] : 1.0f,
			};

			if (comps > DOUTI_POSITION_COMPS_MAX) {
				sgxemu_fail(e, "3D: a position set of %u components", comps);
				return false;
			}
			for (unsigned int k = 0; k < comps && k < regs; k++)
				memcpy(&pa[at + k], &xy[k], sizeof(uint32_t));
			at += regs;
		} else if (iterates) {
			if (!c->prim || set >= c->prim->nsets || at + regs > SGXEMU_PDS_ATTRS) {
				sgxemu_fail(e, "3D: a DOUTI of set %u, the object has %u", set,
					    c->prim ? c->prim->nsets : 0);
				return false;
			}
			for (unsigned int k = 0; k < comps && k < regs; k++) {
				float v = interp(c, i, set, k);

				memcpy(&pa[at + k], &v, sizeof(uint32_t));
			}
			at += regs;
		}
		if (samples_too) {
			struct sgxemu_tex_coord tc;
			float ch[SGXEMU_TEX_CHANNELS];
			unsigned int kind = FIELD_GET(DOUTI_KIND_MASK, word), tregs;

			if (samples >= prim->ndoutt) {
				sgxemu_fail(e, "3D: a sampling DOUTI with no DOUTT after it");
				return false;
			}
			if (kind != DOUTI_KIND_VAL_PLAIN && kind != DOUTI_KIND_VAL_CUBE) {
				sgxemu_fail(e, "3D: a projective sample is not modeled yet");
				return false;
			}
			switch (prim->doutt_ret[samples]) {
			case DOUTT_RET_VAL_U8:
				tregs = SGXEMU_TEX_RET_U8_REGS;
				break;
			case DOUTT_RET_VAL_F16:
				tregs = SGXEMU_TEX_RET_F16_REGS;
				break;
			case DOUTT_RET_VAL_F32:
				tregs = SGXEMU_TEX_RET_F32_REGS;
				break;
			default:
				sgxemu_fail(e, "3D: a DOUTT's return form %u is not known", prim->doutt_ret[samples]);
				return false;
			}
			/* the texel's registers: the merged word's b6-7, a plain sample's b4-5 */
			if ((iterates ? prim->douti[d].texel_regs : prim->douti[d].regs) + 1 != tregs ||
			    at + tregs > SGXEMU_PDS_ATTRS) {
				sgxemu_fail(e, "3D: a sample's %u texel registers do not fit its return form",
					    (iterates ? prim->douti[d].texel_regs : prim->douti[d].regs) + 1);
				return false;
			}
			if (!c->prim || sampled >= c->prim->nsets) {
				sgxemu_fail(e, "3D: a sample at set %u, the object has %u", sampled,
					    c->prim ? c->prim->nsets : 0);
				return false;
			}
			if (kind == DOUTI_KIND_VAL_CUBE)
				sample_coord_cube(c, i, sampled, &tc);
			else
				sample_coord(c, i, sampled, &tc);
			if (sgxemu_tex544_sample(e, tile->core, prim->doutt[samples], &tc, ch))
				return false;
			sgxemu_tex544_put(prim->doutt[samples], ch, tregs, &pa[at]);
			at += tregs;
			samples++;
		}
		if (word & (samples_too ? DOUTS_LAST_FLAG : DOUTI_LAST_FLAG))
			break;
	}
	*npa = at;
	return true;
}

/*
 * A shade's pixel tasks as they begin, and what they all share: the program's first
 * instruction and the code base, read once a shade (no task writes the registers they come
 * from). Its task is all zeros but for its pa; @pa_lines are the lines of that pa not zero.
 */
struct shade_start {
	struct sgxemu_task t;		/* every task's registers before its iteration */
	uint32_t pa_lines;		/* SGXEMU_TASK_DIRTY_PA_* */
	uint32_t pc, code_base;
};

/* SGXEMU_TASK_CHECK=1: each task_reset() is compared with a whole copy, and aborts on a difference */
static bool task_check(void)
{
	static int on = -1;

	if (on < 0) {
		const char *v = getenv("SGXEMU_TASK_CHECK");

		on = v && atoi(v) > 0;
	}
	return on;
}

/* the dirty bits of pa @lo up to @hi */
static uint32_t pa_lines(unsigned int lo, unsigned int hi)
{
	uint32_t m = 0;

	for (unsigned int l = lo / SGXEMU_TASK_LINE_REGS; l * SGXEMU_TASK_LINE_REGS < hi; l++)
		m |= sgxemu_task_dirty_pa(l * SGXEMU_TASK_LINE_REGS);
	return lo < hi ? m : 0;
}

/*
 * Task @t as @s begins it. A task is the start it was made from but for the lines it wrote
 * (its dirty bits), and every start is all zeros but for its pa: so a task made last from a
 * start whose pa had @t_lines differs from @s only in its dirty lines, @t_lines, @s's own and
 * the fields that are not registers, and only those are copied. Its kept outputs (o0-o3) are left: the caller copies the tile's
 * in; the others are @s's again when the last task wrote any.
 */
_Static_assert(SGXEMU_TASK_KEPT_OUTPUTS == SGXEMU_PIXEL_OUTPUTS, "a task resets the outputs a pixel does not keep");
static void task_reset(struct sgxemu_task *t, uint32_t *t_lines, const struct shade_start *s)
{
	const struct sgxemu_task *from = &s->t;
	uint32_t dirty = t->dirty | *t_lines | s->pa_lines;

	*t_lines = s->pa_lines;
	memcpy(t, from, offsetof(struct sgxemu_task, r));
	memcpy(t->i, from->i, sizeof(t->i));
	memcpy(t->p, from->p, sizeof(*t) - offsetof(struct sgxemu_task, p));
	for (unsigned int l = 0; dirty & (SGXEMU_TASK_DIRTY_R_MASK | SGXEMU_TASK_DIRTY_PA_MASK); l++) {
		unsigned int at = l * SGXEMU_TASK_LINE_REGS;
		uint32_t rb = BIT(SGXEMU_TASK_DIRTY_R_SHIFT + l), pb = BIT(SGXEMU_TASK_DIRTY_PA_SHIFT + l);

		if (dirty & rb)
			memcpy(&t->r[at], &from->r[at], SGXEMU_TASK_LINE_REGS * sizeof(uint32_t));
		if (dirty & pb)
			memcpy(&t->pa[at], &from->pa[at], SGXEMU_TASK_LINE_REGS * sizeof(uint32_t));
		dirty &= ~(rb | pb);
	}
	if (dirty & SGXEMU_TASK_DIRTY_IV_FLAG)
		memcpy(t->iv, from->iv, sizeof(t->iv));
	if (dirty & SGXEMU_TASK_DIRTY_OHI_FLAG)
		memcpy(&t->o[SGXEMU_TASK_KEPT_OUTPUTS], &from->o[SGXEMU_TASK_KEPT_OUTPUTS],
		       sizeof(t->o) - SGXEMU_TASK_KEPT_OUTPUTS * sizeof(t->o[0]));
	if (task_check()) {
		static struct sgxemu_task whole;

		whole = *from;
		memcpy(whole.o, t->o, SGXEMU_TASK_KEPT_OUTPUTS * sizeof(whole.o[0]));
		if (memcmp(&whole, t, sizeof(whole))) {
			fprintf(stderr, "sgxemu: SGXEMU_TASK_CHECK: a pixel task's reset differs from a whole copy\n");
			abort();
		}
	}
}

/* An object's programs over the pixels @c covers: the secondary once, then the primary's task a pixel. */
/*
 * The pixel tasks of the 2 x 2 quad at (@qx, @qy), a step at a time together so that a
 * sample's derivatives can take its neighbors' coordinates. The quad's uncovered pixels run
 * as helpers: they write nothing. @start is each task as it begins, its attributes not yet
 * iterated. False when the primary's iteration failed.
 */
static bool shade_quad(struct sgxemu *e, struct sgxemu_tile *tile, const struct sgxemu_pds_out *prim,
		       const struct shade_start *start, struct coverage *c, unsigned int qx,
		       unsigned int qy)
{
	static struct sgxemu_task t[SGXEMU_QUAD_TASKS];	/* (large: the model is single-threaded) */
	/* the pa lines of the start each was made from last (zero-initialized, as a start but its pa) */
	static uint32_t t_lines[SGXEMU_QUAD_TASKS];
	static struct sgxemu_lead lead;
	struct sgxemu_pixel pix[SGXEMU_QUAD_TASKS];
	struct sgxemu_quad q;
	bool running[SGXEMU_QUAD_TASKS] = { false };
	unsigned int i[SGXEMU_QUAD_TASKS], live = 0;
	uint64_t budget = (uint64_t)TASK_BUDGET * SGXEMU_QUAD_TASKS;
	bool any = false;

	for (unsigned int k = 0; k < SGXEMU_QUAD_TASKS; k++) {
		i[k] = (qy + (k & SGXEMU_QUAD_Y_FLAG ? 1 : 0)) * SGXEMU_TILE_PX + qx +
		       (k & SGXEMU_QUAD_X_FLAG ? 1 : 0);
		any |= c->in[i[k]];
	}
	if (!any)
		return true;
	memset(&q, 0, sizeof(q));
	q.serial = ++e->quad_serial;
	lead.n = 0;
	for (unsigned int k = 0; k < SGXEMU_QUAD_TASKS; k++) {
		unsigned int npa = prim->npa;

		task_reset(&t[k], &t_lines[k], start);
		if (prim->ndouti && !iterate(e, tile, prim, c, i[k], t[k].pa, &npa))
			return false;
		t[k].dirty |= pa_lines(prim->npa, npa);
		pix[k] = (struct sgxemu_pixel){ .tile = tile, .px = (int)(i[k] % SGXEMU_TILE_PX),
						.py = (int)(i[k] / SGXEMU_TILE_PX) };
		t[k].core = tile->core;
		t[k].pix = &pix[k];
		t[k].pc = start->pc;
		t[k].code_base = start->code_base;
		t[k].quad = &q;
		t[k].clockwise = c->prim && c->prim->back;
		t[k].quad_idx = k;
		t[k].lead = &lead;
		t[k].leads = !k;
		t[k].decision = 0;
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
				sgxemu_fail(e, "3D task stopped at 0x%08x: ran past the instruction budget",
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
		if (!c->in[i[k]]) {
			sgxemu_time_helper(e, &t[k]);
			continue;
		}
		sgxemu_time_pixel(e, i[k], &t[k]);
		c->killed[i[k]] = t[k].killed;
		c->depth_out[i[k]] = !t[k].failed && t[k].depth_out;
		c->out_z[i[k]] = f32(t[k].depth_raw);
		if (!t[k].failed && !t[k].killed && !c->kill_only[i[k]])
			memcpy(tile->o[i[k]], t[k].o, sizeof(tile->o[i[k]]));
	}
	return true;
}

/* the DOUTIs of @prim that sample */
static unsigned int sampling_doutis(const struct sgxemu_pds_out *prim)
{
	unsigned int n = 0;

	for (unsigned int d = 0; d < prim->ndouti; d++)
		if (FIELD_GET(DOUTI_SAMPLE_MASK, prim->douti[d].word) != DOUTI_SAMPLE_VAL_NONE)
			n++;
	return n;
}

static void shade(struct sgxemu *e, struct sgxemu_tile *tile, const uint32_t pds[OBJ_PDS_WORDS],
		  struct coverage *c, unsigned int pass, bool background)
{
	struct sgxemu_pds_out sec, prim;
	static struct shade_start start;

	if (pds[BG_SECONDARY_WORD]) {
		if (sgxemu_pds544_run(e, tile->core, pixel_pds_addr(pds[BG_SECONDARY_WORD],
								     pds[BG_PCTL_WORD],
								     PCTL_SECONDARY_ADDR_B31_FLAG),
				      pds_data(pds[BG_SECONDARY_WORD]), NULL, 0, SGXEMU_PDS544_SECONDARY,
				      &sec))
			return;
		if (sec.launched)
			run_task(e, tile, sec.doutu[0], -1, -1, NULL, 0, NULL);
	}
	if (sgxemu_pds544_run(e, tile->core, pixel_pds_addr(pds[BG_PRIMARY_WORD],
							     pds[BG_PCTL_WORD],
							     PCTL_PRIMARY_ADDR_B31_FLAG),
			      pds_data(pds[BG_PRIMARY_WORD]), NULL, 0, SGXEMU_PDS544_PRIMARY, &prim) ||
	    !prim.launched)
		return;
	memset(&start.t, 0, sizeof(start.t));
	memcpy(start.t.pa, prim.pa, sizeof(prim.pa));
	start.pa_lines = 0;
	for (unsigned int n = 0; n < SGXEMU_PDS_ATTRS; n++)
		if (prim.pa[n])
			start.pa_lines |= sgxemu_task_dirty_pa(n);
	start.pc = sgxemu_pds544_doutu_pc(e, tile->core, prim.doutu[0], false);
	start.code_base = sgxemu_pds544_doutu_base(e, tile->core, prim.doutu[0]);
	sgxemu_time_shade(e, pass, background, pds[BG_PCTL_WORD], prim.ndouti, sampling_doutis(&prim),
			  start.pc);
	for (unsigned int y = 0; y < SGXEMU_TILE_PX; y += QUAD_PX)
		for (unsigned int x = 0; x < SGXEMU_TILE_PX; x += QUAD_PX)
			if (!shade_quad(e, tile, &prim, &start, c, x, y)) {
				sgxemu_time_shade_end(e);
				return;
			}
	sgxemu_time_shade_end(e);
}

static void background(struct sgxemu *e, struct sgxemu_tile *tile, uint32_t block)
{
	static struct coverage c;	/* (large: one render at a time, the model is single-threaded) */
	uint32_t bg[BG_WORDS];
	bool ok = true;
	unsigned int w, h;

	for (unsigned int i = 0; i < BG_WORDS; i++)
		bg[i] = rd32(e, tile->core, block + 4 * i, &ok);
	if (!ok) {
		sgxemu_fail(e, "3D: the background block at 0x%08x faulted", block);
		return;
	}
	w = FIELD_GET(BG_WIDTH_MASK, bg[BG_WIDTH_WORD]) - BG_SIZE_BIAS_PX;
	h = FIELD_GET(BG_HEIGHT_MASK, bg[BG_HEIGHT_WORD]) - BG_SIZE_BIAS_PX;
	c.prim = NULL;
	for (unsigned int y = 0; y < SGXEMU_TILE_PX; y++)
		for (unsigned int x = 0; x < SGXEMU_TILE_PX; x++)
			c.in[y * SGXEMU_TILE_PX + x] = x < tile->px && y < tile->px &&
						       tile->x0 + x < w && tile->y0 + y < h;
	shade(e, tile, bg, &c, ISPA_PASS_TYPE_VAL_OPAQUE, true);
	/* at 4x the background's color is every sample's (model) */
	if (tile->ms)
		for (unsigned int si = 0; si < SGXEMU_TILE_PIXELS; si++) {
			unsigned int i = si / SGXEMU_TILE_PX / SGXEMU_MS_SPLIT * SGXEMU_TILE_PX +
					 si % SGXEMU_TILE_PX / SGXEMU_MS_SPLIT;

			if (c.in[i])
				tile->so[si] = tile->o[i][0];
		}
}

/* a position snapped to the rasterizer's grid (model: 1/16 pixel, the host objects' unit) */
static double snap(float v)
{
	return nearbyint((double)v * RASTER_SUBPIXELS) / RASTER_SUBPIXELS;
}

/* The edge a -> b at p; with the triangle wound so its area is positive, the inside is >= 0. */
static double edge(const double a[2], const double b[2], double px, double py)
{
	return (b[0] - a[0]) * (py - a[1]) - (b[1] - a[1]) * (px - a[0]);
}

/* model: the top-left rule in memory's coordinates (y down): a pixel center on a top edge
 * (level, running right) or a left edge (running up) is in, on any other edge out */
static bool edge_in(double v, const double a[2], const double b[2])
{
	double dx = b[0] - a[0], dy = b[1] - a[1];

	if (v > 0.0)
		return true;
	return v == 0.0 && ((dy == 0.0 && dx > 0.0) || dy < 0.0);
}

/* the first (top left) pixel of pixel @i's quad */
static unsigned int quad_first(unsigned int i)
{
	unsigned int x = i % SGXEMU_TILE_PX, y = i / SGXEMU_TILE_PX;

	return (y - y % QUAD_PX) * SGXEMU_TILE_PX + x - x % QUAD_PX;
}

/* model: the depth plane evaluated exactly and rounded once, so a plane of equal depths
 * gives that depth at every pixel; e0-e2 are the pixel center's edges against order's
 * vertices, as pixel_weights() makes them
 */
static void pixel_depth(struct coverage *c, const struct sgxemu_ta_vtx in[OBJ_VERTICES],
			const unsigned int order[OBJ_VERTICES], double area, unsigned int i,
			double e0, double e1, double e2)
{
	double zd = 0.0;

	for (unsigned int k = 0; k < OBJ_VERTICES; k++)
		zd += (k == order[0] ? e0 : k == order[1] ? e1 : e2) / area * in[k].z;
	c->z[i] = (float)zd;
}

/*
 * Pixel @i's perspective-correct weights, window z and 1/w in @c, for the triangle @v
 * (snapped, wound by @order to a positive @area) with vertices @in. triangle() asks only
 * for the pixels a covered quad holds: the others are never read.
 */
static void pixel_weights(struct coverage *c, const struct sgxemu_tile *tile,
			  const struct sgxemu_ta_vtx in[OBJ_VERTICES],
			  const double v[OBJ_VERTICES][2], const unsigned int order[OBJ_VERTICES],
			  double area, unsigned int i)
{
	unsigned int x = i % SGXEMU_TILE_PX, y = i / SGXEMU_TILE_PX;
	double cx = (double)(tile->x0 + x) + RASTER_CENTER, cy = (double)(tile->y0 + y) + RASTER_CENTER;
	const double *p0 = v[order[0]], *p1 = v[order[1]], *p2 = v[order[2]];
	double e0 = edge(p1, p2, cx, cy), e1 = edge(p2, p0, cx, cy), e2 = edge(p0, p1, cx, cy);
	float b[OBJ_VERTICES], sum = 0.0f;

	b[order[0]] = (float)(e0 / area);
	b[order[1]] = (float)(e1 / area);
	b[order[2]] = (float)(e2 / area);
	pixel_depth(c, in, order, area, i, e0, e1, e2);
	for (unsigned int k = 0; k < OBJ_VERTICES; k++)
		sum += b[k] * in[k].rhw;
	for (unsigned int k = 0; k < OBJ_VERTICES; k++)
		c->w[i][k] = sum != 0.0f ? b[k] * in[k].rhw / sum : b[k];
	c->rhw[i] = sum;
}

/*
 * The tile's pixels [*lo, *hi) along @axis whose centers can lie inside the triangle @v:
 * those in its bounding box, and one more each side. A center outside the box is outside
 * every edge test's inside, so the rest are never covered.
 */
static void tile_span(const double v[OBJ_VERTICES][2], unsigned int axis, double origin,
		      unsigned int *lo, unsigned int *hi)
{
	double a = fmin(fmin(v[0][axis], v[1][axis]), v[2][axis]);
	double b = fmax(fmax(v[0][axis], v[1][axis]), v[2][axis]);
	double first = floor(a - origin - RASTER_CENTER) - SPAN_MARGIN_PX;
	double last = floor(b - origin - RASTER_CENTER) + SPAN_MARGIN_PX;

	*lo = 0;
	*hi = SGXEMU_TILE_PX;
	/* NaN or no box: every pixel, as the edge tests decide */
	if (!(first <= last))
		return;
	if (first > 0.0)
		*lo = first >= SGXEMU_TILE_PX ? SGXEMU_TILE_PX : (unsigned int)first;
	if (last < SGXEMU_TILE_PX - 1)
		*hi = last < 0.0 ? 0 : (unsigned int)last + 1;
}

/*
 * A 4x render's sample @k of the tile's pixel (@x, @y): its index in the tile's grid of samples
 * (struct sgxemu_tile), and its place in the pixel from the 3D's sample positions, byte k of
 * SGX544_CR_3D_SAMPLE_POS. Sample k sits at (2 x + k % 2, 2 y + k / 2) of the grid, and at
 * 0xeaa26e26's (6, 2), (14, 6), (2, 10), (10, 14) sixteenths, Vulkan's standard 4x positions in
 * Vulkan's order (hardware, A31, 2026-12-29: sgx544-a31.md "What a 4x render stores without the
 * resolve, and the 4x ZLS buffer", a 4x depth ramp read raw from ZLS). One sample: the pixel
 * itself, at its center.
 */
static unsigned int ms_index(unsigned int x, unsigned int y, unsigned int k)
{
	return (SGXEMU_MS_SPLIT * y + k / SGXEMU_MS_SPLIT) * SGXEMU_TILE_PX + SGXEMU_MS_SPLIT * x +
	       k % SGXEMU_MS_SPLIT;
}

static void ms_pos(const struct sgxemu *e, const struct sgxemu_tile *tile, unsigned int k,
		   double *dx, double *dy)
{
	uint32_t b = e->core[tile->core].w[SGX544_CR_3D_SAMPLE_POS / 4] >> (k * SGX544_SAMPLE_POS_BITS);

	*dx = FIELD_GET(SGX544_SAMPLE_POS_X_MASK, b) / (double)SGX544_SAMPLE_POS_UNIT;
	*dy = FIELD_GET(SGX544_SAMPLE_POS_Y_MASK, b) / (double)SGX544_SAMPLE_POS_UNIT;
}

/* An occlusion query's draw had a sample pass: its result word to 1 (ISPA_VIS_TEST_FLAG). */
static void vis_result(struct sgxemu *e, struct sgxemu_tile *tile, uint32_t ispb)
{
	uint32_t va = e->core[tile->core].w[SGX544_CR_VIS_RESULTS_BASE / 4] +
		      FIELD_GET(ISPB_VIS_INDEX_MASK, ispb) * (uint32_t)sizeof(uint32_t);
	uint32_t one = VIS_RESULT_PASSED_VAL;

	if (sgxemu_mmu_write(e, tile->core, SGXEMU_REQ_3D, SGX544_BIF_REQ_ISP_SHIFT, va, &one, sizeof(one)))
		sgxemu_fail(e, "3D: the occlusion-query result at 0x%08x faulted", va);
}

/*
 * One triangle over the tile: coverage, the depth test and write, then the
 * object's programs. @prim gives a TA triangle's sets (NULL for a host object).
 */
static void triangle(struct sgxemu *e, struct sgxemu_tile *tile, const struct sgxemu_ta_vtx in[3],
		     uint32_t ispa, uint32_t ispb, uint32_t ispc, const uint32_t pds[OBJ_PDS_WORDS],
		     const struct sgxemu_ta_prim *prim, const float *sets)
{
	int units = sext(FIELD_GET(ISPB_UNITS_MASK, ispb), ISPB_OFFSET_BITS);
	int factor = sext(FIELD_GET(ISPB_FACTOR_MASK, ispb), ISPB_OFFSET_BITS);
	int unit_log2 = sext(FIELD_GET(SGX544_DEPTH_BIAS_LOG2_MASK,
				       e->core[tile->core].w[SGX544_CR_DEPTH_BIAS / 4]),
			     DEPTH_BIAS_LOG2_BITS) - DEPTH_BIAS_LOG2_VAL_STEP;
	float slope = 0.0f;
	bool vis_gen = FIELD_GET(ISPA_PASS_TYPE_MASK, ispa) == ISPA_PASS_TYPE_VAL_VIEWPORT_GENERATE;
	/* model: a punch-through or depth-feedback draw's depth and stencil pass updates wait
	 * for the pixel task, and a pixel its discard killed makes none (a punch-through draw's
	 * depth and stencil tests themselves run first, with the interpolated depth, as for an
	 * opaque draw). A pixel whose depthf ran writes its depth (hardware,
	 * ISPA_PASS_TYPE_VAL_DEPTH_FEEDBACK), as it is: no polygon offset. A depth-feedback draw's
	 * depth test is the depth the pixel's depthf gave (hardware, A31 rev 1.1.5, 2026-12-28:
	 * a quad at z 0 whose program writes 0.2, GREATER over a clear of 0.1, writes 0.2,
	 * dEQP-VK.renderpasses.renderpass1.depth_stencil_write_conditions.depth_*); model: the
	 * test waits for the pixel task, its stencil ops with it, and a pixel with no depthf is
	 * tested with its interpolated depth. A depth-feedback draw's stencil fail update waits
	 * for the pixel task too: a pixel its discard killed makes none (hardware, A31 rev 1.1.5,
	 * 2026-12-28: a depth-feedback program that discards every pixel, stencil test failing,
	 * fail op increment, leaves the stencil as it was,
	 * dEQP-VK.fragment_operations.early_fragment.discard_no_early_fragment_tests_stencil);
	 * model: a punch-through draw's the same, and its depth fail update;
	 * model: the program runs for such a pixel, only to learn whether it is killed (its color
	 * is not written), and the fail update is made when it is not */
	bool feedback = FIELD_GET(ISPA_PASS_TYPE_MASK, ispa) == ISPA_PASS_TYPE_VAL_DEPTH_FEEDBACK;
	bool punch = FIELD_GET(ISPA_PASS_TYPE_MASK, ispa) == ISPA_PASS_TYPE_VAL_PUNCH_THROUGH || feedback;
	/* (per sample at 4x, as the tile's depth: struct sgxemu_tile) */
	static float pend_z[SGXEMU_TILE_PIXELS];
	static bool pend[SGXEMU_TILE_PIXELS];
	/* a 4x render's samples whose color this draw writes (o0 of their pixel, after the shade) */
	static bool cw[SGXEMU_TILE_PIXELS];
	const unsigned int samples = tile->ms ? SGXEMU_MS_SAMPLES : 1;
	/* a punch-through or depth-feedback pixel's fail update waiting for the pixel task: its
	 * ISPC op field + 1 */
	static unsigned int pend_fail[SGXEMU_TILE_PIXELS];
	bool sten = (ispa & ISPA_ISPC_FLAG) && !vis_gen;
	uint32_t sref = FIELD_GET(ISPA_SREF_MASK, ispa);
	uint32_t swmask = FIELD_GET(ISPC_WMASK_MASK, ispc), scmask = FIELD_GET(ISPC_CMASK_MASK, ispc);
	unsigned int sfunc = FIELD_GET(ISPC_FUNC_MASK, ispc);
	static struct coverage c;
	double v[OBJ_VERTICES][2], area;
	unsigned int order[OBJ_VERTICES] = { 0, 1, 2 };
	unsigned int cmp = FIELD_GET(ISPA_DCMP_MASK, ispa);
	unsigned int bx0, bx1, by0, by1;
	bool any = false;
	bool vis_passed = false;

	sgxemu_time_object(e);
	/*
	 * A31 2026-12-28: a depth-feedback object with no color write (ISPA b21) writes no depth:
	 * no pixel task runs for it, so its depthf never writes, and the interpolated depth is not
	 * written either (a CTS depth-only render, gl_FragDepth 1/255 and 1.0 over a clear of 1/255,
	 * read back the clear everywhere; with b21 clear the same draw writes its depths).
	 * model (a guess, not looked at): its stencil updates and visibility are none either
	 */
	if (feedback && (ispa & ISPA_NO_COLOR_FLAG))
		return;
	for (unsigned int k = 0; k < OBJ_VERTICES; k++) {
		v[k][0] = snap(in[k].x);
		v[k][1] = snap(in[k].y);
	}
	area = edge(v[0], v[1], v[2][0], v[2][1]);
	if (area == 0.0)
		return;
	if (factor) {
		double ex1 = v[1][0] - v[0][0], ey1 = v[1][1] - v[0][1];
		double ex2 = v[2][0] - v[0][0], ey2 = v[2][1] - v[0][1];
		double ez1 = in[1].z - in[0].z, ez2 = in[2].z - in[0].z;
		double det = ex1 * ey2 - ex2 * ey1;
		double dzdx = (ez1 * ey2 - ez2 * ey1) / det, dzdy = (ex1 * ez2 - ex2 * ez1) / det;

		slope = (float)fmax(fabs(dzdx), fabs(dzdy));
	}
	if (area < 0.0) {
		/* the same triangle wound the other way, so the inside is positive */
		order[1] = 2;
		order[2] = 1;
		area = -area;
	}
	c.prim = prim;
	c.sets = sets;
	memset(c.in, 0, sizeof(c.in));
	memset(c.depth_out, 0, sizeof(c.depth_out));
	memset(pend, 0, sizeof(pend));
	memset(pend_fail, 0, sizeof(pend_fail));
	memset(c.kill_only, 0, sizeof(c.kill_only));
	if (tile->ms)
		memset(cw, 0, sizeof(cw));
	tile_span(v, 0, tile->x0, &bx0, &bx1);
	tile_span(v, 1, tile->y0, &by0, &by1);
	if (bx1 > tile->px)
		bx1 = tile->px;
	if (by1 > tile->px)
		by1 = tile->px;
	for (unsigned int y = by0; y < by1; y++)
		for (unsigned int x = bx0; x < bx1; x++)
		for (unsigned int k = 0; k < samples; k++) {
			double sx = RASTER_CENTER, sy = RASTER_CENTER;

			if (tile->ms)
				ms_pos(e, tile, k, &sx, &sy);
			double cx = (double)(tile->x0 + x) + sx, cy = (double)(tile->y0 + y) + sy;
			const double *p0 = v[order[0]], *p1 = v[order[1]], *p2 = v[order[2]];
			double e0 = edge(p1, p2, cx, cy), e1 = edge(p2, p0, cx, cy), e2 = edge(p0, p1, cx, cy);
			/* the pixel (its program, coverage), and the sample (depth, stencil) */
			unsigned int i = y * SGXEMU_TILE_PX + x, si = tile->ms ? ms_index(x, y, k) : i;
			float zz;

			if (!edge_in(e0, p1, p2) || !edge_in(e1, p2, p0) || !edge_in(e2, p0, p1))
				continue;
			pixel_depth(&c, in, order, area, i, e0, e1, e2);
			zz = c.z[i];
			if (units || factor)
				zz += (float)factor * slope + (float)units * ldexpf(f32_step(zz), unit_log2);
			if (vis_gen) {
				tile->visible[si] = sfunc == ISPC_FUNC_VAL_VISIBLE_SET;
				continue;
			}
			if (!tile->visible[si])
				continue;
			if (sten && !stencil_test(sfunc, sref, tile->stencil[si], scmask)) {
				if (punch) {
					pend_fail[si] = FIELD_GET(ISPC_SFAIL_MASK, ispc) + 1;
					c.in[i] = c.kill_only[i] = any = true;
					continue;
				}
				tile->stencil[si] = stencil_op(FIELD_GET(ISPC_SFAIL_MASK, ispc),
							      tile->stencil[si], sref, swmask);
				continue;
			}
			if (!feedback && !depth_test(cmp, zz, tile->depth[si])) {
				if (sten && punch) {
					pend_fail[si] = FIELD_GET(ISPC_ZFAIL_MASK, ispc) + 1;
					c.in[i] = c.kill_only[i] = any = true;
					continue;
				}
				if (sten)
					tile->stencil[si] = stencil_op(FIELD_GET(ISPC_ZFAIL_MASK, ispc),
								      tile->stencil[si], sref, swmask);
				continue;
			}
			if (punch) {
				pend[si] = true;
				pend_z[si] = zz;
				c.in[i] = true;
				any = true;
				continue;
			}
			vis_passed = true;
			if (sten)
				tile->stencil[si] = stencil_op(FIELD_GET(ISPC_ZPASS_MASK, ispc),
							      tile->stencil[si], sref, swmask);
			if (!(ispa & ISPA_DWRITE_OFF_FLAG))
				tile->depth[si] = zz;
			if (ispa & ISPA_NO_COLOR_FLAG)
				continue;
			c.in[i] = true;
			cw[si] = true;
			any = true;
		}
	if (vis_passed && (ispa & ISPA_VIS_TEST_FLAG))
		vis_result(e, tile, ispb);
	/*
	 * the weights only where a task reads them, every pixel of a quad with one shaded (its
	 * derivatives take its neighbors'): the same values the pixel would have had
	 */
	for (unsigned int i = 0; any && i < SGXEMU_TILE_PIXELS; i++) {
		unsigned int qi = quad_first(i);

		if ((c.in[qi] || c.in[qi + 1] || c.in[qi + SGXEMU_TILE_PX] ||
				    c.in[qi + SGXEMU_TILE_PX + 1]))
			pixel_weights(&c, tile, in, v, order, area, i);
	}
	/* a depth-feedback pixel's color as it was, put back when the depth its depthf gave fails
	 * the test (hardware: dEQP-GLES3 shaders.fragdepth.compare passes on the A31, the S4 and
	 * the Fire, gl9g, a quad whose program writes 0.5 under LESS over a ramp keeps the ramp's
	 * color where the ramp is nearer; the model wrote the color before the test, gl10g) */
	static uint32_t keep_o[SGXEMU_TILE_PIXELS][SGXEMU_PIXEL_OUTPUTS];

	if (feedback)
		for (unsigned int i = 0; i < SGXEMU_TILE_PIXELS; i++)
			if (pend[i])
				memcpy(keep_o[i], tile->o[i], sizeof(keep_o[i]));
	/*
	 * model (4x): the program runs once a pixel, at its center, and its o0 goes to each sample
	 * of the pixel the draw covered and passed; what it reads of o0 before (a blend in the
	 * program) is the color of the pixel's first such sample. Not looked at on the hardware:
	 * whether a pixel's samples are shaded apart (dEQP's derivatives at 4x pass on the A31, S4
	 * and Fire, as a quad of pixels gives them)
	 */
	if (any && tile->ms)
		for (unsigned int y = 0; y < tile->px; y++)
			for (unsigned int x = 0; x < tile->px; x++)
				for (unsigned int k = 0; k < samples; k++)
					if (cw[ms_index(x, y, k)] || pend[ms_index(x, y, k)]) {
						tile->o[y * SGXEMU_TILE_PX + x][0] = tile->so[ms_index(x, y, k)];
						break;
					}
	if (any)
		shade(e, tile, pds, &c, FIELD_GET(ISPA_PASS_TYPE_MASK, ispa), false);
	if (punch) {
		for (unsigned int y = 0; y < tile->px; y++)
			for (unsigned int x = 0; x < tile->px; x++)
				for (unsigned int k = 0; k < samples; k++) {
					unsigned int i = y * SGXEMU_TILE_PX + x, si = tile->ms ? ms_index(x, y, k) : i;
					float z = c.depth_out[i] ? c.out_z[i] : pend_z[si];

					if (pend_fail[si] && !c.killed[i])
						tile->stencil[si] = stencil_op(pend_fail[si] - 1, tile->stencil[si],
									       sref, swmask);
					if (!pend[si] || c.killed[i])
						continue;
					if (feedback && !depth_test(cmp, z, tile->depth[si])) {
						if (!tile->ms)
							memcpy(tile->o[i], keep_o[i], sizeof(tile->o[i]));
						if (sten)
							tile->stencil[si] = stencil_op(FIELD_GET(ISPC_ZFAIL_MASK, ispc),
										       tile->stencil[si], sref, swmask);
						continue;
					}
					vis_passed = true;
					cw[si] = true;
					if (sten)
						tile->stencil[si] = stencil_op(FIELD_GET(ISPC_ZPASS_MASK, ispc),
									       tile->stencil[si], sref, swmask);
					if (!(ispa & ISPA_DWRITE_OFF_FLAG))
						tile->depth[si] = z;
				}
	}
	if (any && tile->ms)
		for (unsigned int si = 0; si < SGXEMU_TILE_PIXELS; si++)
			if (cw[si])
				tile->so[si] = tile->o[(si / SGXEMU_TILE_PX / SGXEMU_MS_SPLIT) * SGXEMU_TILE_PX +
						       si % SGXEMU_TILE_PX / SGXEMU_MS_SPLIT][0];
	if (!punch)
		return;
	/* (tablet: a discarding draw that leaves pixels reads as visible) */
	if (vis_passed && (ispa & ISPA_VIS_TEST_FLAG))
		vis_result(e, tile, ispb);
}

/* A host-written object (sgx544_object()): its ISP words, then the triangle in 16ths. */
static void object(struct sgxemu *e, struct sgxemu_tile *tile, uint32_t isp_va)
{
	uint32_t w[OBJ_WORDS];
	uint32_t base = isp_va - OBJ_BEFORE_ISP_WORDS * 4;
	const uint32_t *isp = w + OBJ_BEFORE_ISP_WORDS;
	struct sgxemu_ta_vtx v[OBJ_VERTICES];
	bool ok = true;

	for (unsigned int i = 0; i < OBJ_WORDS; i++)
		w[i] = rd32(e, tile->core, base + 4 * i, &ok);
	if (!ok) {
		sgxemu_fail(e, "3D: the object at 0x%08x faulted", isp_va);
		return;
	}
	for (unsigned int k = 0; k < OBJ_VERTICES; k++) {
		uint32_t xy = isp[OBJ_VTX_FIRST + OBJ_VTX_WORDS * k];

		v[k].x = ((float)FIELD_GET(OBJ_VTX_X_MASK, xy) - OBJ_VTX_BIAS) / OBJ_VTX_SUBPIXELS;
		v[k].y = ((float)FIELD_GET(OBJ_VTX_Y_MASK, xy) - OBJ_VTX_BIAS) / OBJ_VTX_SUBPIXELS;
		v[k].z = f32(isp[OBJ_VTX_FIRST + OBJ_VTX_WORDS * k + 1]);
		v[k].rhw = 1.0f;
	}
	triangle(e, tile, v, isp[OBJ_ISP_A], 0, 0, w, NULL, NULL);
}

/* The TA's triangles in this tile, in the order it binned them. */
static void ta_triangles(struct sgxemu *e, struct sgxemu_tile *tile, const struct sgxemu_ta_scene *sc)
{
	unsigned int tx = tile->x0 / SGXEMU_TILE_PX, ty = tile->y0 / SGXEMU_TILE_PX;

	for (size_t n = 0; n < sc->n; n++) {
		const struct sgxemu_ta_prim *p = &sc->prim[n];

		if (tx < p->tx0 || tx > p->tx1 || ty < p->ty0 || ty > p->ty1)
			continue;
		triangle(e, tile, p->v, p->ispa, p->ispb, p->ispc, p->pds, p, sc->pool + p->sets);
	}
}

static void stream(struct sgxemu *e, struct sgxemu_tile *tile, uint32_t req_base, uint32_t va)
{
	for (unsigned int n = 0; n < STREAM_WORDS_MAX; n++) {
		bool ok = true;
		uint32_t w = rd32(e, tile->core, va + 4 * n, &ok);

		if (!ok) {
			sgxemu_fail(e, "3D: the control stream at 0x%08x faulted", va);
			return;
		}
		if (w == STREAM_RAW_TERMINATE)
			return;
		/* model: a word with b26 and nothing above it points at an object; the rest are skipped */
		if ((w & STREAM_PTR_B26_FLAG) && !(w & STREAM_PTR_TOP_MASK))
			object(e, tile, req_base + 4 * FIELD_GET(STREAM_PTR_DWORDS_MASK, w));
	}
	sgxemu_fail(e, "3D: the control stream at 0x%08x (request base 0x%08x) has no end", va, req_base);
}

static void pixel_event(struct sgxemu *e, struct sgxemu_tile *tile, uint32_t conds,
			unsigned int x0, unsigned int y0, bool last)
{
	const struct sgxemu_bank *b = &e->core[tile->core];
	uint32_t in[2] = { 0, 0 };
	struct sgxemu_pds_out out;

	if (conds & SGXEMU_PDS_COND_PE_A_FLAG)
		in[0] = FIELD_PREP(PE_IN0_X_MASK, x0 / PE_IN0_POS_UNIT_PX) |
			FIELD_PREP(PE_IN0_Y_MASK, y0 / PE_IN0_POS_UNIT_PX) |
			PE_IN0_END_OF_TILE_FLAG | (last ? PE_IN0_LAST_TILE_FLAG : 0);
	if (sgxemu_pds544_run(e, tile->core, b->w[SGX544_CR_PIXEL_EVENT_PDS / 4],
			      (int)(b->w[SGX544_CR_PIXEL_EVENT_ROWS / 4] * 4), in, conds,
			      SGXEMU_PDS544_PRIMARY, &out))
		return;
	if (!out.launched)
		return;
	tile->pbe_emits = 0;
	tile->pbe_chained = false;
	run_task(e, tile, out.doutu[0], -1, -1, out.pa, out.npa, NULL);
	if (tile->pbe_emits && !(tile->pbe_emits & EOT_EMITS_ODD_MASK) && !e->err[0])
		sgxemu_fail(e, "3D: the end-of-tile task of tile (%u, %u) made %u PBE emits: on the A31 "
			    "an even count never finishes the render (pad it with an empty emit, r4 1 "
			    "and r5 0)", x0 / tile->px, y0 / tile->px, tile->pbe_emits);
}

static void tile_begin(struct sgxemu *e, struct sgxemu_tile *tile, unsigned int core,
		       unsigned int x0, unsigned int y0)
{
	float bg_depth = f32(e->core[core].w[SGX544_CR_ISP_BG_DEPTH / 4]);

	memset(tile->o, 0, sizeof(tile->o));
	memset(tile->stencil, 0, sizeof(tile->stencil));
	memset(tile->visible, 1, sizeof(tile->visible));
	for (unsigned int i = 0; i < SGXEMU_TILE_PIXELS; i++)
		tile->depth[i] = bg_depth;
	tile->core = core;
	tile->x0 = x0;
	tile->y0 = y0;
	/* a 4x render: a render over region headers whose sample positions aren't the 1x value */
	tile->ms = e->core[core].w[SGX544_CR_3D_RENDER_TYPE / 4] == SGX544_RENDER_TYPE_VAL_REGIONS &&
		   e->core[core].w[SGX544_CR_3D_SAMPLE_POS / 4] &&
		   e->core[core].w[SGX544_CR_3D_SAMPLE_POS / 4] != SGX544_SAMPLE_POS_1X_VAL;
	tile->px = tile->ms ? SGXEMU_TILE_MS_PX : SGXEMU_TILE_PX;
	memset(tile->so, 0, sizeof(tile->so));
}

/* The ZLS's load (@store false) or store of one tile's depth and stencil planes. */
static void zls(struct sgxemu *e, struct sgxemu_tile *tile, bool store)
{
	const struct sgxemu_bank *b = &e->core[tile->core];
	uint32_t ctl = b->w[SGX544_CR_ZLS_CTL / 4], base = b->w[SGX_CR_BIF_ZLS_REQ_BASE / 4];
	bool depth = ctl & (store ? SGX544_ZLS_CTL_DEPTH_STORE_FLAG : SGX544_ZLS_CTL_DEPTH_LOAD_FLAG);
	bool sten = ctl & (store ? SGX544_ZLS_CTL_STENCIL_STORE_FLAG : SGX544_ZLS_CTL_STENCIL_LOAD_FLAG);
	/* (at 4x the tile's samples: the 1x layout of a target twice as wide and high, hardware, A31,
	 * 2026-12-29, sgx544-a31.md "What a 4x render stores without the resolve, and the 4x ZLS
	 * buffer") */
	uint32_t block = (tile->y0 / tile->px) * (FIELD_GET(SGX544_ZLS_CTL_STRIDE_MASK, ctl) + 1) +
			 tile->x0 / tile->px;
	uint32_t dva = base + b->w[(store ? SGX544_CR_ZLS_DEPTH_STORE : SGX544_CR_ZLS_DEPTH_LOAD) / 4] +
		       block * SGXEMU_TILE_PIXELS * (uint32_t)sizeof(float);
	uint32_t sva = base + (b->w[(store ? SGX544_CR_ZLS_STENCIL_STORE : SGX544_CR_ZLS_STENCIL_LOAD) / 4] &
			       ~SGX544_ZLS_STENCIL_B0_FLAG) +
		       block * SGXEMU_TILE_PIXELS;
	int err = 0;

	sgxemu_time_zls(e, depth, sten);
	if (depth)
		err |= store ? sgxemu_mmu_write(e, tile->core, SGXEMU_REQ_3D, SGX544_BIF_REQ_ISP_SHIFT, dva,
						tile->depth, sizeof(tile->depth))
			     : sgxemu_mmu_read(e, tile->core, SGXEMU_REQ_3D, SGX544_BIF_REQ_ISP_SHIFT, dva,
					       tile->depth, sizeof(tile->depth));
	if (sten)
		err |= store ? sgxemu_mmu_write(e, tile->core, SGXEMU_REQ_3D, SGX544_BIF_REQ_ISP_SHIFT, sva,
						tile->stencil, sizeof(tile->stencil))
			     : sgxemu_mmu_read(e, tile->core, SGXEMU_REQ_3D, SGX544_BIF_REQ_ISP_SHIFT, sva,
					       tile->stencil, sizeof(tile->stencil));
	if (err)
		sgxemu_fail(e, "3D: the ZLS %s at 0x%08x faulted", store ? "store" : "load", dva);
}

static void one_tile(struct sgxemu *e, struct sgxemu_tile *tile, unsigned int core, unsigned int x0,
		     unsigned int y0, uint32_t stream_va, bool last)
{
	const struct sgxemu_bank *b = &e->core[core];
	uint32_t req_base = b->w[SGX_CR_BIF_3D_REQ_BASE / 4];

	tile_begin(e, tile, core, x0, y0);
	sgxemu_time_tile_begin(e, tile);
	zls(e, tile, false);
	if (b->w[SGX544_CR_ISP_BGOBJ / 4] & SGX544_ISP_BGOBJ_ON_FLAG)
		background(e, tile, req_base + FIELD_GET(SGX544_BG_OBJECT_BLOCK_MASK,
							 b->w[SGX544_CR_ISP_BG_OBJECT / 4]) *
						       SGX544_BG_OBJECT_BLOCK_UNIT_BYTES);
	if (stream_va)
		stream(e, tile, req_base, stream_va);
	if (e->scene_3d)
		ta_triangles(e, tile, e->scene_3d);
	zls(e, tile, true);
	pixel_event(e, tile, SGXEMU_PDS_COND_PE_A_FLAG, x0, y0, last);
	sgxemu_time_tile_end(e, tile);
	e->stats.tiles++;
	e->stats.core_tiles[core]++;
}

/* One core's part of the render: the tiles it walks; true if it walked any. */
static bool render_core(struct sgxemu *e, struct sgxemu_tile *tile, unsigned int core)
{
	const struct sgxemu_bank *b = &e->core[core];
	uint32_t req_base = b->w[SGX_CR_BIF_3D_REQ_BASE / 4];
	bool walked = false;

	if (b->w[SGX544_CR_3D_RENDER_TYPE / 4] == SGX544_RENDER_TYPE_VAL_TRANSFER) {
		uint32_t f = b->w[SGX544_CR_3D_FIRST_TILE / 4], l = b->w[SGX544_CR_3D_LAST_TILE / 4];

		if (core)
			return false;
		for (unsigned int ty = FIELD_GET(SGX544_3D_TILE_Y_MASK, f);
		     ty <= FIELD_GET(SGX544_3D_TILE_Y_MASK, l); ty++)
			for (unsigned int tx = FIELD_GET(SGX544_3D_TILE_X_MASK, f);
			     tx <= FIELD_GET(SGX544_3D_TILE_X_MASK, l); tx++) {
				one_tile(e, tile, core, tx * SGXEMU_TILE_PX, ty * SGXEMU_TILE_PX, 0,
					 tx == FIELD_GET(SGX544_3D_TILE_X_MASK, l) &&
						 ty == FIELD_GET(SGX544_3D_TILE_Y_MASK, l));
				walked = true;
			}
		return walked;
	}
	if (b->w[SGX544_CR_3D_RENDER_TYPE / 4] != SGX544_RENDER_TYPE_VAL_REGIONS) {
		sgxemu_fail(e, "3D: render type %u is not modeled", b->w[SGX544_CR_3D_RENDER_TYPE / 4]);
		return false;
	}
	/*
	 * core 0 walks its ISP region base, each further core a master word of its own from
	 * core 1's 0x0510 up: core 2's 0x0514 (on the GT-I9500, 2026-12-24), then past the
	 * stride (SGX544_CR_RGN_WALK_CORE)
	 */
	uint32_t rgn = core ? e->master.w[SGX544_CR_RGN_WALK_CORE(core) / 4] :
			      b->w[SGX544_CR_ISP_RGN_BASE / 4];

	for (unsigned int i = 0; rgn && i < RGN_ENTRIES_MAX; i++) {
		bool ok = true;
		uint32_t w0 = rd32(e, core, rgn + 4 * RGN_ENTRY_WORDS * i, &ok);
		uint32_t w1 = rd32(e, core, rgn + 4 * (RGN_ENTRY_WORDS * i + RGN_W1_WORD), &ok);

		if (!ok) {
			sgxemu_fail(e, "3D: core %u's region header %u at 0x%08x faulted", core, i, rgn);
			break;
		}
		if (!(w0 & RGN_W0_OUTSIDE_FLAG)) {
			one_tile(e, tile, core, FIELD_GET(RGN_W0_X_MASK, w0) * RGN_COORD_PX,
				 FIELD_GET(RGN_W0_Y_MASK, w0) * RGN_COORD_PX, req_base + w1,
				 (w0 & RGN_W0_LAST_FLAGS) == RGN_W0_LAST_FLAGS);
			walked = true;
		}
		if ((w0 & RGN_W0_LAST_FLAGS) == RGN_W0_LAST_FLAGS)
			break;
	}
	return walked;
}

void sgxemu_3d_kick(struct sgxemu *e, unsigned int core)
{
	e->kick_3d |= BIT(core);
}

bool sgxemu_3d_pending(const struct sgxemu *e)
{
	return e->kick_3d != 0;
}

void sgxemu_3d_run(struct sgxemu *e)
{
	struct sgxemu_tile *tile = e->tile;
	const struct sgxemu_ta_scene *sc = sgxemu_ta_scene(e);

	/*
	 * a render over region headers draws the TA's last closed scene (a transfer none); each
	 * core's kick draws it in that core's tiles, until the next TA kick starts a new scene
	 */
	e->scene_3d = sc && sc->closed &&
		      e->core[0].w[SGX544_CR_3D_RENDER_TYPE / 4] == SGX544_RENDER_TYPE_VAL_REGIONS ? sc : NULL;
	uint32_t kicked = e->kick_3d;
	bool ended = false;
	bool transfer = e->core[0].w[SGX544_CR_3D_RENDER_TYPE / 4] == SGX544_RENDER_TYPE_VAL_TRANSFER;

	uint64_t tiles_before[SGX_MAX_CORES];

	memcpy(tiles_before, e->stats.core_tiles, sizeof(tiles_before));
	for (unsigned int c = 0; c < e->p->cores; c++) {
		if (!(e->kick_3d & BIT(c)))
			continue;
		e->kick_3d &= ~BIT(c);
		e->stats.renders++;
		ended |= render_core(e, tile, c);
	}
	if (e->trace & SGXEMU_TRACE_RENDERS_FLAG) {
		char line[SGXEMU_LOG_BYTES];
		int n = snprintf(line, sizeof(line), "render: cores kicked 0x%x, tiles", kicked);

		for (unsigned int c = 0; c < e->p->cores && n > 0 && (size_t)n < sizeof(line); c++)
			n += snprintf(line + n, sizeof(line) - (size_t)n, " %llu",
				      (unsigned long long)(e->stats.core_tiles[c] - tiles_before[c]));
		sgxemu_logf(e, SGXEMU_TRACE_RENDERS_FLAG, "%s", line);
	}
	/*
	 * One end-of-render pixel event a render, however many cores took part: on the A31's
	 * two cores a 64 x 64 copy runs its end-of-tile task twice and its end-of-render task
	 * once (our own emulator probe 5 on the tablet, 2026-12-23: order A A B every
	 * round). model: it runs on the last core's last tile, after every core's tiles.
	 */
	if (ended)
		pixel_event(e, tile, 0, tile->x0, tile->y0, false);
	sgxemu_time_render_end(e, transfer);
	/* model: a TA scene's pages go back before the end is raised, so a task the end starts
	 * sees both */
	if (e->scene_3d && e->core[0].w[SGX544_CR_DPM_3D_RETURN / 4] != SGX544_CR_DPM_3D_RETURN_KEEP_VAL)
		sgxemu_raise(e, 0, SGX_CR_EVENT_STATUS, SGX_CR_EVENT_STATUS_DPM_COMMIT_FLAG);
	for (unsigned int c = 0; c < e->p->cores; c++)
		if (kicked & BIT(c))
			sgxemu_raise(e, c, SGX_CR_EVENT_STATUS, SGX_CR_EVENT_STATUS_PIXELBE_END_RENDER_FLAG);
	if (e->scene_3d)
		sgxemu_ta_drawn(e);
	e->scene_3d = NULL;
}

/* An end-of-tile task's PBE emit: one after an emit without r5 b31 (EOT_R5_CHAIN_FLAG). */
static void pbe_emit_check(struct sgxemu *e, struct sgxemu_tile *tile, const uint32_t s[SGXEMU_EMIT_REGS])
{
	if (tile->pbe_emits && !tile->pbe_chained && !e->err[0])
		sgxemu_fail(e, "3D: PBE emit %u of tile (%u, %u) follows one without r5 b31: on the "
			    "A31 each tile then gets only one of them and the GPU wedges",
			    tile->pbe_emits + 1, tile->x0 / SGXEMU_TILE_PX, tile->y0 / SGXEMU_TILE_PX);
	tile->pbe_chained = s[EOT_REG_EXTENT] & EOT_R5_CHAIN_FLAG;
	tile->pbe_emits++;
}

/*
 * A 4x tile's pixel (@x, @y) as a resolving emit stores it: each byte the mean of its four
 * samples' bytes, rounded down (capture ms4, docs/STATE.md "Multisampling (4x)": an edge's
 * green at 1/4, 2/4 and 3/4 coverage read 3f, 7f and bf). (Without the resolve pbe_store()
 * stores the samples themselves.)
 */
#define RESOLVE_BYTE_BITS		8
#define RESOLVE_BYTE_MASK		0xffu
#define RESOLVE_WORD_BYTES		4
static uint32_t resolve_px(const struct sgxemu_tile *tile, unsigned int x, unsigned int y)
{
	uint32_t out = 0;

	for (unsigned int b = 0; b < RESOLVE_WORD_BYTES; b++) {
		uint32_t sum = 0;

		for (unsigned int k = 0; k < SGXEMU_MS_SAMPLES; k++)
			sum += tile->so[ms_index(x, y, k)] >> (b * RESOLVE_BYTE_BITS) & RESOLVE_BYTE_MASK;
		out |= (sum / SGXEMU_MS_SAMPLES) << (b * RESOLVE_BYTE_BITS);
	}
	return out;
}

/*
 * The PBE: the tile's o0 to the target, in the format this emit's r0 gives (EOT_R5_CHAIN_FLAG:
 * every emit stores o0, whatever r3 holds). o1 is not a second color of the pixel on the A31
 * (a pixel task's o1 read back the previous render's color); the model keeps o0-o3 per pixel.
 */
static bool pbe_store(struct sgxemu *e, struct sgxemu_tile *tile, const uint32_t s[SGXEMU_EMIT_REGS],
		      bool resolve)
{
	unsigned int pitch = (FIELD_GET(EOT_R2_HALF_PITCH_MASK, s[EOT_REG_PITCH]) + 1) * EOT_PITCH_UNIT_PX;
	unsigned int w = FIELD_GET(EOT_R5_WIDTH_MASK, s[EOT_REG_EXTENT]) + 1;
	unsigned int h = FIELD_GET(EOT_R5_HEIGHT_MASK, s[EOT_REG_EXTENT]) + 1;
	unsigned int chan = FIELD_GET(EOT_R0_CHAN_MASK, s[EOT_REG_CTL]);

	pbe_emit_check(e, tile, s);
	/* the second store task's r4 = 1, r5 = 0 stores no color (sgx544_words.h SGX544_STORE2_*) */
	if (!s[EOT_REG_EXTENT] && s[EOT_REG_EMPTY] == EOT_R4_VAL_EMPTY)
		return true;
	if (chan != EOT_R0_CHAN_VAL_DIRECT && chan != EOT_R0_CHAN_VAL_ROTL8)
		return false;
	/* (on hardware b22 at 1x halves the stored width: sgx544-a31.md, as below; not modeled) */
	if (resolve && !tile->ms) {
		sgxemu_fail(e, "3D: a resolving PBE emit in a render of one sample a pixel is not modeled");
		return true;
	}
	/*
	 * A 4x store without the resolve writes the tile's samples, 32 x 32 texels, at the origin of
	 * the 32-pixel tile it is a quarter of, so the four quarters overwrite each other and the last
	 * one stays (hardware, A31, 2026-12-29: sgx544-a31.md "What a 4x render stores without the
	 * resolve, and the 4x ZLS buffer")
	 */
	if (tile->ms && !resolve) {
		unsigned int ox = tile->x0 - tile->x0 % SGXEMU_TILE_PX, oy = tile->y0 - tile->y0 % SGXEMU_TILE_PX;

		for (unsigned int y = 0; y < SGXEMU_TILE_PX && oy + y < h; y++) {
			uint32_t row[SGXEMU_TILE_PX];
			unsigned int n = 0;

			for (unsigned int x = 0; x < SGXEMU_TILE_PX && ox + x < w; x++, n++) {
				uint32_t v = tile->so[y * SGXEMU_TILE_PX + x];

				row[x] = chan == EOT_R0_CHAN_VAL_ROTL8 ? rotr(v, 32 - EOT_CHAN_ROTL8_BITS) : v;
			}
			if (n && sgxemu_mmu_write(e, tile->core, SGXEMU_REQ_3D, SGX544_BIF_REQ_ISP_SHIFT,
						  s[EOT_REG_DST] + ((oy + y) * pitch + ox) * PBE_BYTES_PER_PX,
						  row, n * PBE_BYTES_PER_PX)) {
				sgxemu_fail(e, "3D: the PBE's store to 0x%08x faulted", s[EOT_REG_DST]);
				return true;
			}
		}
		tile->stores++;
		return true;
	}
	for (unsigned int y = 0; y < tile->px; y++) {
		uint32_t row[SGXEMU_TILE_PX];
		unsigned int n = 0;

		if (tile->y0 + y >= h)
			break;
		if (tile->x0 < w)
			sgxemu_time_store(e, w - tile->x0 < tile->px ? w - tile->x0 : tile->px);
		for (unsigned int x = 0; x < tile->px && tile->x0 + x < w; x++, n++) {
			uint32_t v = tile->ms ? resolve_px(tile, x, y) : tile->o[y * SGXEMU_TILE_PX + x][0];

			/* 3 stores o0 rotated left by 8: the word is that rotation of o0 */
			row[x] = chan == EOT_R0_CHAN_VAL_ROTL8 ? rotr(v, 32 - EOT_CHAN_ROTL8_BITS) : v;
		}
		if (n && sgxemu_mmu_write(e, tile->core, SGXEMU_REQ_3D, SGX544_BIF_REQ_ISP_SHIFT,
					  s[EOT_REG_DST] + ((tile->y0 + y) * pitch + tile->x0) *
								    PBE_BYTES_PER_PX,
					  row, n * PBE_BYTES_PER_PX)) {
			sgxemu_fail(e, "3D: the PBE's store to 0x%08x faulted", s[EOT_REG_DST]);
			return true;
		}
	}
	e->stored = true;
	e->store_va = s[EOT_REG_DST];
	e->store_w = w;
	e->store_h = h;
	e->store_pitch = pitch;
	tile->stores++;
	return true;
}

bool sgxemu_3d_emit(struct sgxemu *e, struct sgxemu_task *t, unsigned int l,
		    const uint32_t s[SGXEMU_EMIT_REGS])
{
	struct sgxemu_tile *tile = t->pix->tile;

	switch (l) {
	case EMIT_L_VAL_PBE:
		return pbe_store(e, tile, s, false);
	case EMIT_L_VAL_PBE | EMIT_L_RESOLVE_FLAG:
		return pbe_store(e, tile, s, true);
	case EMIT_L_VAL_END_OF_RENDER:
		tile->render_ended = true;
		return true;
	}
	return false;
}

int sgxemu_gpu_read(struct sgxemu *e, uint32_t va, void *buf, size_t len)
{
	/* the host may have changed memory since the last entry: the code cache's epoch ends */
	if (e->jit)
		sgxemu_jit_epoch(e);
	return sgxemu_mmu_read(e, 0, SGXEMU_REQ_3D, SGX544_BIF_REQ_ISP_SHIFT, va, buf, len);
}

bool sgxemu_last_store(const struct sgxemu *e, uint32_t *va, uint32_t *width, uint32_t *height,
		       uint32_t *pitch)
{
	if (!e->stored)
		return false;
	*va = e->store_va;
	*width = e->store_w;
	*height = e->store_h;
	*pitch = e->store_pitch;
	return true;
}

int sgxemu_gpu_write(struct sgxemu *e, uint32_t va, const void *buf, size_t len)
{
	if (e->jit)
		sgxemu_jit_epoch(e);
	return sgxemu_mmu_write(e, 0, SGXEMU_REQ_3D, SGX544_BIF_REQ_ISP_SHIFT, va, buf, len);
}
