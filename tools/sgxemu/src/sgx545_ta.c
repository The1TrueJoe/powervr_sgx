// SPDX-License-Identifier: MIT
/* Copyright © 2026 Joseph Telaak */

/*
 * The SGX545's TA, as sgx544_ta.c is the SGX544's: a kick (0x0200) walks the VDM control
 * stream at 0x0238 and bins its triangles into pixel.h's scene, which sgx545_3d.c draws.
 *
 *   state entry (type 2)      its PDS program runs (a DOUTD with b25 loads the secondary
 *                             attributes), then its task; a state task's emit.t1 hands the
 *                             TA the state block in o0 up (STATE.md section 3)
 *   terminate entry (type 3)  its PDS program runs; the scene is closed
 *   draw (type 4)             per index the vertex PDS program fetches the attributes
 *                             (DOUTD) and starts the vertex task; its emits (t3 at the end
 *                             of phase 0, t1 in its last phase) hand the TA the clip
 *                             position (o0-o3), the sets (o4 up), the clip distances and
 *                             the point size
 *   end (type 6)              the kick ends: EVENT_STATUS b13, TA_FINISHED
 *
 * Each triangle is clipped to w >= the W clamp, GL's near and far planes and the user
 * clip planes, divided by w, put through the viewport (or, with MTE b6, taken as window
 * coordinates), culled by MTE b0-1 and binned into the scene tiles its box touches,
 * within the region clip.
 *
 * Sources: docs/STATE.md sections 1-3 and "Field layouts for packing", docs/PDS.md,
 * docs/ISA.md (hw 1f emit), docs/UKERNEL.md (the event bits), ukernel/cores/sgx545/
 * core.usasm (TA_TE: which command word lands in which register), mesa/src/sgx/csbgen/
 * vdm.xml and ta.xml, mesa/src/sgx/pds/sgx_pds.xml, mesa/src/gallium/winsys/sgx/drm/
 * sgx_frame.c and mesa/src/sgx/compiler/usse1/sgx_fixed.c (the programs our driver
 * writes), and sgx544_ta.c, whose clip, cull, fan and bin this file follows.
 *
 * The PDS here is this file's own: pds_sgx544.c reads the SGX544's MOVS (src2 row b12-17,
 * a one-bit out0 select, a DOUT's words as out0, out3, out2) and its own DOUTA selects,
 * where PDS.md's SGX545 MOVS has src2 row b13-17, out0 b11-12 and the words in select
 * order; its S2 operands count words where the SGX545's count halves, its DOUTD register
 * field is b8-15 (b8-21 here) and it has no TST select, ADD, XOR or shifts.
 *
 * model, where those are silent:
 *  - the scene is the model's own form; the region headers and tail pointers are not
 *    written (neither the microkernel nor the host reads them);
 *  - the scene's tiles are pixel.h's (SGXEMU_TILE_PX square), over the screen 0x0248 gives;
 *    the region clip (32 x 16-px tiles) narrows a triangle's box to the scene tiles it
 *    touches;
 *  - each vertex runs as its own task; a draw's shaded vertices are kept by index, so a
 *    vertex program's stores happen once per index in a draw;
 *  - the secondary attributes are the TA's own bank, put in the core's sa for a kick;
 *    a DOUTD with b25 writes them, and a state task sees them as its pa too;
 *  - a state task's emit.t3 hands nothing; the terminate entry's task does not run;
 *  - MTE b6 (the clear's and the pass-type-3 objects' 0x40): window coordinates, no
 *    viewport, clip or cull;
 *  - near and far clipping follow GL (-w <= z <= w); x and y are the 3D's to clip;
 *  - the second ISP group is for the triangles wound counter-clockwise in memory, as
 *    sgx544_ta.c and our driver's two-sided stencil (sgx_draw.c build_stencil) have it;
 *    STATE.md's capture reads the other way; lines and points take it too;
 *  - a line is GL's parallelogram, ISPB b8-15 / 16 pixels across its minor axis.
 */
#include <stdlib.h>
#include <math.h>
#include <string.h>

#include "sgx545.h"

/* the TA's registers: core.usasm's TA_TE table loads the TA command's tail into them
 * (STATE.md section 1, "Tail") before the kick */
#define SGX545_CR_TA_KICK			0x0200	/* core.usasm CR_TA_KICK */
#define   SGX545_TA_KICK_START_SHIFT		0	/* ta.usasm writes 1 */
#define   SGX545_TA_KICK_START_FLAG		BIT(SGX545_TA_KICK_START_SHIFT)
/* cmd+0x244: the last 32-px tile column and 16-px tile row */
#define SGX545_CR_TA_TE_SCREEN			0x0210
#define   SGX545_TA_TE_SCREEN_LAST_X_MASK	GENMASK(11, 0)
/* model: Y's top bit is not known */
#define   SGX545_TA_TE_SCREEN_LAST_Y_MASK	GENMASK(23, 12)
#define SGX545_CR_TA_VDM			0x0238	/* cmd+0x250: the VDM control stream */
#define SGX545_CR_TA_SCREEN			0x0248	/* cmd+0x268: (h - 1) << 16 | (w - 1) */
#define   SGX545_TA_SCREEN_W_MASK		GENMASK(15, 0)
#define   SGX545_TA_SCREEN_H_MASK		GENMASK(31, 16)
#define SGX545_TE_TILE_W			32	/* STATE.md "Screen and tiles" */
#define SGX545_TE_TILE_H			16
/* EVENT_STATUS b13 (UKERNEL.md's register table; event.usasm dispatches 0x2000) */
#define SGX545_EVENT_STATUS_TA_FINISHED_SHIFT	13
#define SGX545_EVENT_STATUS_TA_FINISHED_FLAG	BIT(SGX545_EVENT_STATUS_TA_FINISHED_SHIFT)
/* model: no doc names the TA's or the PDS's BIF requestor bit; the USSE's */
#define TA_BIF_REQ_SHIFT			USSE1_BIF_REQ_USSE_SHIFT

/* the VDM stream (vdm.xml; STATE.md "VDM state-program words", "VDM draw") */
#define VDM_TYPE_MASK				GENMASK(31, 29)
#define   VDM_TYPE_VAL_STATE			2
#define   VDM_TYPE_VAL_TERMINATE		3
#define   VDM_TYPE_VAL_DRAW			4
#define   VDM_TYPE_VAL_END			6
#define VDM_PDS_ADDR_MASK			GENMASK(27, 0)
#define VDM_PDS_ADDR_SHIFT			4
#define VDM_STATE_ROWS_MASK			GENMASK(31, 26)
#define VDM_ENTRY_WORDS				2
#define VDM_DRAW_WORDS				6
#define VDM_DRAW_W0_FAN_SHIFT			28	/* with triangles */
#define VDM_DRAW_W0_FAN_FLAG			BIT(VDM_DRAW_W0_FAN_SHIFT)
#define VDM_DRAW_W0_PRIM_MASK			GENMASK(27, 26)
#define   VDM_PRIM_VAL_TRIANGLES		0
#define   VDM_PRIM_VAL_LINES			1
#define   VDM_PRIM_VAL_POINTS			2
#define   VDM_PRIM_VAL_STRIP			3
#define VDM_DRAW_W0_FAULT_SHIFT			25	/* hardware: the VDM faults at 0 */
#define VDM_DRAW_W0_FAULT_FLAG			BIT(VDM_DRAW_W0_FAULT_SHIFT)
#define VDM_DRAW_W0_ADJ_SHIFT			24	/* GL's adjacency forms */
#define VDM_DRAW_W0_ADJ_FLAG			BIT(VDM_DRAW_W0_ADJ_SHIFT)
#define VDM_DRAW_W0_COUNT_MASK			GENMASK(21, 0)
#define VDM_DRAW_W1_INDEX_ADDR			1
#define VDM_DRAW_W2				2
#define VDM_DRAW_W2_INDEX32_SHIFT		24
#define VDM_DRAW_W2_INDEX32_FLAG		BIT(VDM_DRAW_W2_INDEX32_SHIFT)
#define VDM_DRAW_W2_OFFSET_MASK			GENMASK(23, 0)	/* meaning unconfirmed */
#define VDM_DRAW_W4				4
#define VDM_DRAW_W5				5
#define VDM_DRAW_W5_ROWS_MASK			GENMASK(6, 0)
#define VDM_INDEX16_ADDR_MASK			GENMASK(31, 1)
#define VDM_INDEX32_ADDR_MASK			GENMASK(31, 2)
#define VDM_STREAM_WORDS_MAX			(1u << 22)	/* a runaway stream */
#define INDEX16_BYTES				2
#define INDEX32_BYTES				4
/* the corners a primitive takes from its index-list positions */
#define TRI_ADJ_STRIDE				6	/* drawn from 0, 2, 4 */
#define LINE_ADJ_STRIDE				4	/* drawn from 1, 2 */
#define STRIP_ADJ_MIN				6
#define STRIP_ADJ_LEAD				4

/* the state block (STATE.md section 3; ta.xml STATE_HEADER): the groups in this order */
#define BLK_HDR_ISPA_SHIFT			0
#define BLK_HDR_ISPA_FLAG			BIT(BLK_HDR_ISPA_SHIFT)
#define BLK_HDR_ISPB_SHIFT			1
#define BLK_HDR_ISPB_FLAG			BIT(BLK_HDR_ISPB_SHIFT)
#define BLK_HDR_ISPC_SHIFT			2
#define BLK_HDR_ISPC_FLAG			BIT(BLK_HDR_ISPC_SHIFT)
#define BLK_HDR_ISPA2_SHIFT			3
#define BLK_HDR_ISPA2_FLAG			BIT(BLK_HDR_ISPA2_SHIFT)
#define BLK_HDR_ISPB2_SHIFT			4
#define BLK_HDR_ISPB2_FLAG			BIT(BLK_HDR_ISPB2_SHIFT)
#define BLK_HDR_ISPC2_SHIFT			5
#define BLK_HDR_ISPC2_FLAG			BIT(BLK_HDR_ISPC2_SHIFT)
#define BLK_HDR_PDS_SHIFT			6
#define BLK_HDR_PDS_FLAG			BIT(BLK_HDR_PDS_SHIFT)
#define BLK_HDR_RGN_CLIP_SHIFT			7
#define BLK_HDR_RGN_CLIP_FLAG			BIT(BLK_HDR_RGN_CLIP_SHIFT)
#define BLK_HDR_VIEWPORT_SHIFT			8
#define BLK_HDR_VIEWPORT_FLAG			BIT(BLK_HDR_VIEWPORT_SHIFT)
#define BLK_HDR_ZERO_SHIFT			9
#define BLK_HDR_ZERO_FLAG			BIT(BLK_HDR_ZERO_SHIFT)
#define BLK_HDR_OUTSEL_SHIFT			10
#define BLK_HDR_OUTSEL_FLAG			BIT(BLK_HDR_OUTSEL_SHIFT)
#define BLK_HDR_WCLAMP_SHIFT			11
#define BLK_HDR_WCLAMP_FLAG			BIT(BLK_HDR_WCLAMP_SHIFT)
#define BLK_HDR_MTE_SHIFT			12
#define BLK_HDR_MTE_FLAG			BIT(BLK_HDR_MTE_SHIFT)
#define BLK_HDR_UNKNOWN_SHIFT			13	/* clear in every header seen */
#define BLK_HDR_UNKNOWN_FLAG			BIT(BLK_HDR_UNKNOWN_SHIFT)
#define BLK_HDR_TSP_SHIFT			14
#define BLK_HDR_TSP_FLAG			BIT(BLK_HDR_TSP_SHIFT)
#define BLK_HDR_TSP2_SHIFT			15
#define BLK_HDR_TSP2_FLAG			BIT(BLK_HDR_TSP2_SHIFT)
#define BLK_PDS_WORDS				3	/* secondary, middle word, primary */
#define BLK_RGN_CLIP_WORDS			2
#define BLK_VIEWPORT_WORDS			6
#define ISP_FACES				2
/* ISPA b11: two-sided stencil, set in both groups' ISPA */
#define ISPA_TWO_SIDED_SHIFT			11
#define ISPA_TWO_SIDED_FLAG			BIT(ISPA_TWO_SIDED_SHIFT)
/* ISPB b8-15: the line width x 16 */
#define ISPB_LINE_WIDTH_MASK			GENMASK(15, 8)
#define LINE_WIDTH_UNIT				16.0f
#define LINE_WIDTH_DEFAULT			1.0f	/* model: a word of 0 */
/* the region clip, in 32 x 16-px tiles, inclusive (ta.xml STATE_REGION_CLIP0/1) */
#define RGN0_ENABLE_SHIFT			31	/* clear on the "no clip" words */
#define RGN0_ENABLE_FLAG			BIT(RGN0_ENABLE_SHIFT)
#define RGN_MIN_MASK				GENMASK(30, 16)
#define RGN_MAX_MASK				GENMASK(14, 0)
/* the viewport's six floats */
#define VP_X_OFFSET				0
#define VP_X_SCALE				1
#define VP_Y_OFFSET				2
#define VP_Y_SCALE				3
#define VP_Z_OFFSET				4
#define VP_Z_SCALE				5
/* the output select (ta.xml STATE_OUTSELECT) */
#define OUTSEL_DWORDS_MASK			GENMASK(31, 16)
#define OUTSEL_PSIZE_SHIFT			8	/* the last output is the point size */
#define OUTSEL_PSIZE_FLAG			BIT(OUTSEL_PSIZE_SHIFT)
#define OUTSEL_CLIP_PLANES_MASK			GENMASK(7, 0)	/* after the sets */
#define UCP_MAX					8
/* the MTE word */
#define MTE_CULL_MASK				GENMASK(1, 0)
#define   MTE_CULL_VAL_CW			1
#define   MTE_CULL_VAL_CCW			2
#define MTE_WINDOW_COORDS_SHIFT			6	/* model: the clear's 0x40 */
#define MTE_WINDOW_COORDS_FLAG			BIT(MTE_WINDOW_COORDS_SHIFT)
#define WCLAMP_DEFAULT_RAW			0x3727c5acu	/* 1e-5, every draw's */
/* TSP word 0: 3 bits a set from set 0, 1-3 components or 5 for 4 */
#define TSP_SET_BITS				3
#define TSP_SET_MASK				GENMASK(2, 0)
#define   TSP_SET_VAL_NONE			0
#define   TSP_SET_VAL_1				1
#define   TSP_SET_VAL_2				2
#define   TSP_SET_VAL_3				3
#define   TSP_SET_VAL_4				5
#define POSITION_DWORDS				4
#define QUAD_CORNERS				4
#define LINE_ENDS				2
#define POINT_HALF				0.5f

/* the PDS (sgx_pds.xml; PDS.md "Instruction encoding") */
#define PDS_HALT_RAW				0xaf000000u
#define PDS_PROGRAM_MAX_WORDS			512
#define PDS_ROW_WORDS				4
#define PDS_ROW_DS_WORDS			2
#define PDS_STEP_LIMIT				4096
#define PDS_DS_WORDS				0x40
#define PDS_DATA_DS_WORDS			0x30	/* words 0x30 up are temporaries */
#define PDS_INPUTS				0x80
#define PDS_ATTRS				128
#define PDS_OP_MASK				GENMASK(31, 28)
#define   PDS_OP_VAL_MOVS			0x0
#define   PDS_OP_VAL_MOVS_X2			0x2	/* b29: DOUTD adds word 2 (with b27) */
#define   PDS_OP_VAL_ADD			0x4
#define   PDS_OP_VAL_MUL16			0x6
#define   PDS_OP_VAL_TST			0x8
#define   PDS_OP_VAL_BRA			0x9
#define   PDS_OP_VAL_LOGIC			0xc	/* s 0 OR, 1 AND */
#define   PDS_OP_VAL_XOR			0xd
#define   PDS_OP_VAL_SHIFT			0xf	/* s 0 SHL, 1 SHR */
#define PDS_S_SHIFT				27
#define PDS_S_FLAG				BIT(PDS_S_SHIFT)
#define PDS_CC_MASK				GENMASK(26, 24)
#define   PDS_CC_VAL_P0				0
#define   PDS_CC_VAL_VERTEX			3	/* the vertex fetch's closing DOUTU */
#define   PDS_CC_VAL_ALWAYS			7
#define PDS_MOVS_R1_MASK			GENMASK(23, 18)
#define PDS_MOVS_R2_MASK			GENMASK(17, 13)
#define PDS_MOVS_SW0_MASK			GENMASK(12, 11)
#define PDS_MOVS_SW1_MASK			GENMASK(10, 9)
#define PDS_MOVS_SW2_MASK			GENMASK(8, 7)
#define PDS_MOVS_SW3_MASK			GENMASK(6, 5)
#define PDS_MOVS_DEST_MASK			GENMASK(4, 0)
#define   PDS_DEST_VAL_DOUTD			3
#define   PDS_DEST_VAL_DOUTU			5
#define   PDS_DEST_VAL_DOUTA			6
#define PDS_MOVS_WORDS				4
#define PDS_SEL_HI_SHIFT			0	/* a select's b0: the pair's second word */
#define PDS_SEL_HI_FLAG				BIT(PDS_SEL_HI_SHIFT)
#define PDS_SEL_DS1_SHIFT			1	/* b1: the DS1 pair */
#define PDS_SEL_DS1_FLAG			BIT(PDS_SEL_DS1_SHIFT)
#define PDS_ALU_SRC1_MASK			GENMASK(23, 16)	/* S1 */
#define PDS_ALU_SRC2_MASK			GENMASK(15, 9)	/* S2 */
#define PDS_ALU_DST_MASK			GENMASK(6, 0)	/* U, no inputs */
#define PDS_TST_SRC2_SHIFT			8
#define PDS_TST_SRC2_FLAG			BIT(PDS_TST_SRC2_SHIFT)
#define PDS_BRA_TARGET_MASK			GENMASK(23, 0)
#define PDS_SHIFT_SRC_MASK			GENMASK(23, 16)	/* U */
#define PDS_SHIFT_AMOUNT_MASK			GENMASK(15, 8)
#define PDS_SHIFT_DST_MASK			GENMASK(7, 0)	/* U */
/* S1, S2: b0 picks the high half, the word number above it */
#define PDS_HALF_SHIFT				0
#define PDS_HALF_FLAG				BIT(PDS_HALF_SHIFT)
#define PDS_HALF_BITS				16
#define PDS_HALF_MASK				GENMASK(15, 0)
#define PDS_U_DS1_BASE				0x40
#define PDS_U_INPUT_BASE			0x80
#define PDS_WORD_BITS				32
/* DOUTD's word 1: dwords - 1, the first register, b25 the secondary attributes */
#define PDS_DOUTD_DWORDS_MASK			GENMASK(7, 0)
#define PDS_DOUTD_REG_MASK			GENMASK(21, 8)
#define PDS_DOUTD_SECONDARY_SHIFT		25
#define PDS_DOUTD_SECONDARY_FLAG		BIT(PDS_DOUTD_SECONDARY_SHIFT)
#define PDS_DOUTD_DWORD_BYTES			4
/* DOUTA's word 1: the primary attribute */
#define PDS_DOUTA_REG_MASK			GENMASK(15, 8)
/* DOUTU word 0: code base register, entry in 8-byte units */
#define PDS_DOUTU_W0_BASE_MASK			GENMASK(3, 0)
#define PDS_DOUTU_W0_ENTRY_MASK			GENMASK(21, 4)
#define PDS_DOUTU_WORDS				3

#define TASK_BUDGET				100000
#define TASK_PHASES_MAX				4
#define CLIP_VERTS_MAX				16	/* 3 + a vertex a plane */
#define CLIP_PLANES_FIXED			3	/* W clamp, near, far */
#define SET_DWORDS				(SGXEMU_TA_SETS_MAX * SGXEMU_TA_SET_COMPS)
#define VCACHE_ENTRIES				64

/* the TA's state, as the blocks so far left it (every group is sticky) */
struct ta_state {
	uint32_t ispa[ISP_FACES], ispb[ISP_FACES], ispc[ISP_FACES];
	uint32_t pds[BLK_PDS_WORDS];
	uint32_t rgn[BLK_RGN_CLIP_WORDS];
	float vp[BLK_VIEWPORT_WORDS];
	uint32_t outsel, wclamp, mte, tsp, tsp2;
};

/* a vertex as the vertex task handed it on */
struct ta_vertex {
	float clip[POSITION_DWORDS];
	float set[SET_DWORDS];
	float ucp[UCP_MAX];			/* the clip distances */
	float size;				/* a point's */
};

/* a task the TA started: what its emits handed on */
struct sgxemu_ta_task {
	bool state;				/* a state task: its emit.t1 is the block */
	bool emitted;
	bool last;				/* its emit.t1, the last to the MTE */
	uint32_t o[SGXEMU_USSE_OUTPUTS];	/* a vertex task's outputs at its last emit */
};

struct ta_vcache {
	bool valid;
	uint32_t index;
	struct ta_vertex v;
};

/* a draw's index list and vertex program */
struct ta_draw {
	uint32_t idx_va, pds;
	unsigned int rows;
	bool idx32;
};

struct sgx545_ta {
	struct ta_state st;
	struct sgxemu_ta_scene scene;
	uint32_t kicked;			/* cores whose 0x0200 started a kick */
	uint32_t sa[USSE1_REGS];		/* the TA's secondary attributes */
	struct sgxemu_ta_task *cur;		/* the task running, whose emits are taken */
	unsigned int tiles_x, tiles_y;		/* the screen in scene tiles */
	struct ta_vcache vc[VCACHE_ENTRIES];
};

static float f32(uint32_t u)
{
	float f;

	memcpy(&f, &u, sizeof(f));
	return f;
}

static struct sgx545_ta *ta_get(struct sgxemu *e)
{
	if (!e->ta545) {
		e->ta545 = calloc(1, sizeof(*e->ta545));
		if (e->ta545)
			e->ta545->st.wclamp = WCLAMP_DEFAULT_RAW;
	}
	return e->ta545;
}

void sgxemu_ta545_free(struct sgxemu *e)
{
	if (!e->ta545)
		return;
	free(e->ta545->scene.prim);
	free(e->ta545->scene.pool);
	free(e->ta545);
	e->ta545 = NULL;
}

void sgxemu_ta545_drawn(struct sgxemu *e)
{
	if (e->ta545)
		e->ta545->scene.drawn = true;
}

const struct sgxemu_ta_scene *sgxemu_ta545_scene(const struct sgxemu *e)
{
	return e->ta545 ? &e->ta545->scene : NULL;
}

bool sgxemu_ta545_write(struct sgxemu *e, unsigned int core, uint32_t off, uint32_t v)
{
	struct sgx545_ta *ta;

	if (off != SGX545_CR_TA_KICK)
		return false;
	e->core[core].w[off / 4] = v;
	if (!(v & SGX545_TA_KICK_START_FLAG))
		return true;
	ta = ta_get(e);
	if (!ta) {
		sgxemu_fail(e, "TA: out of memory");
		return true;
	}
	ta->kicked |= BIT(core);
	return true;
}

bool sgxemu_ta545_pending(const struct sgxemu *e)
{
	return e->ta545 && e->ta545->kicked;
}

static bool rd32(struct sgxemu *e, uint32_t va, uint32_t *v)
{
	uint8_t b[4];

	if (sgxemu_mmu_read(e, 0, SGXEMU_REQ_TA, TA_BIF_REQ_SHIFT, va, b, sizeof(b)))
		return false;
	*v = (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
	return true;
}

/* ---- the state block ---------------------------------------------------- */

/* the set sizes word to each set's components; the sets in use */
static unsigned int sets_of(uint32_t tsp, uint8_t comps[SGXEMU_TA_SETS_MAX])
{
	unsigned int n = 0;

	for (unsigned int i = 0; i < SGXEMU_TA_SETS_MAX; i++) {
		unsigned int f = i * TSP_SET_BITS < PDS_WORD_BITS ?
				 (tsp >> (TSP_SET_BITS * i)) & TSP_SET_MASK : TSP_SET_VAL_NONE;

		switch (f) {
		case TSP_SET_VAL_NONE: comps[i] = 0; continue;
		case TSP_SET_VAL_1: comps[i] = 1; break;
		case TSP_SET_VAL_2: comps[i] = 2; break;
		case TSP_SET_VAL_3: comps[i] = 3; break;
		default: comps[i] = SGXEMU_TA_SET_COMPS; break;	/* 5, and model: 4, 6, 7 */
		}
		n = i + 1;
	}
	return n;
}

static unsigned int set_dwords(const struct ta_state *s)
{
	uint8_t comps[SGXEMU_TA_SETS_MAX];
	unsigned int n = sets_of(s->tsp, comps), d = 0;

	for (unsigned int i = 0; i < n; i++)
		d += comps[i];
	return d;
}

/* the vertex outputs per the output select (model: 0 counts the position, sets and planes) */
static unsigned int out_dwords(const struct ta_state *s)
{
	unsigned int n = FIELD_GET(OUTSEL_DWORDS_MASK, s->outsel);

	if (!n)
		n = POSITION_DWORDS + set_dwords(s) +
		    (unsigned int)__builtin_popcount(s->outsel & OUTSEL_CLIP_PLANES_MASK);
	return n < SGXEMU_USSE_OUTPUTS ? n : SGXEMU_USSE_OUTPUTS;
}

static bool block(struct sgxemu *e, struct sgx545_ta *ta, const uint32_t *o, unsigned int n)
{
	struct ta_state *s = &ta->st;
	uint32_t hdr = o[0];
	unsigned int k = 1;

	if (hdr & BLK_HDR_UNKNOWN_FLAG) {
		sgxemu_fail(e, "TA: state block header 0x%08x: b13's group is not known", hdr);
		return false;
	}
#define TAKE() (k < n ? o[k++] : 0)
	if (hdr & BLK_HDR_ISPA_FLAG)
		s->ispa[0] = TAKE();
	if (hdr & BLK_HDR_ISPB_FLAG)
		s->ispb[0] = TAKE();
	if (hdr & BLK_HDR_ISPC_FLAG)
		s->ispc[0] = TAKE();
	if (hdr & BLK_HDR_ISPA2_FLAG)
		s->ispa[1] = TAKE();
	if (hdr & BLK_HDR_ISPB2_FLAG)
		s->ispb[1] = TAKE();
	if (hdr & BLK_HDR_ISPC2_FLAG)
		s->ispc[1] = TAKE();
	if (hdr & BLK_HDR_PDS_FLAG)
		for (unsigned int i = 0; i < BLK_PDS_WORDS; i++)
			s->pds[i] = TAKE();
	if (hdr & BLK_HDR_RGN_CLIP_FLAG)
		for (unsigned int i = 0; i < BLK_RGN_CLIP_WORDS; i++)
			s->rgn[i] = TAKE();
	if (hdr & BLK_HDR_VIEWPORT_FLAG)
		for (unsigned int i = 0; i < BLK_VIEWPORT_WORDS; i++)
			s->vp[i] = f32(TAKE());
	if (hdr & BLK_HDR_ZERO_FLAG)
		(void)TAKE();
	if (hdr & BLK_HDR_OUTSEL_FLAG)
		s->outsel = TAKE();
	if (hdr & BLK_HDR_WCLAMP_FLAG)
		s->wclamp = TAKE();
	if (hdr & BLK_HDR_MTE_FLAG)
		s->mte = TAKE();
	if (hdr & BLK_HDR_TSP_FLAG)
		s->tsp = TAKE();
	if (hdr & BLK_HDR_TSP2_FLAG)
		s->tsp2 = TAKE();
#undef TAKE
	return true;
}

/* ---- the TA's side of an emit -------------------------------------------- */

bool sgxemu_ta545_emit(struct sgxemu *e, struct sgxemu_task *t, const struct usse1_emit *em)
{
	struct sgx545_ta *ta = e->ta545;
	struct sgxemu_ta_task *tt = t->ta;

	if (!ta || !tt || tt != ta->cur) {
		sgxemu_fail(e, "emit.t%u at 0x%08x: not from a task the TA started", em->tgt,
			    t->pc);
		return false;
	}
	/* ISA.md hw 1f: f13 on t1 or t3 locks the TA up */
	if (em->f13) {
		sgxemu_fail(e, "emit.t%u at 0x%08x: f13 locks the TA up, not modeled", em->tgt,
			    t->pc);
		return false;
	}
	if (tt->state) {
		/* the block is in o0 up at its emit.t1 (sgx_fixed.c state_emit);
		 * model: its emit.t3 hands nothing */
		if (em->tgt != 1)
			return true;
		tt->emitted = tt->last = true;
		return block(e, ta, t->o, SGXEMU_USSE_OUTPUTS);
	}
	/* a vertex: each emit sends the outputs again; the last one counts (ISA.md hw 1f) */
	memcpy(tt->o, t->o, sizeof(tt->o));
	tt->emitted = true;
	tt->last |= em->tgt == 1;
	return true;
}

/* ---- the PDS ------------------------------------------------------------- */

struct ta_pds {
	uint32_t ds[2][PDS_DS_WORDS];
	uint32_t in[PDS_INPUTS];
	bool p0;
};

struct ta_pds_out {
	bool launched;
	uint32_t doutu[PDS_DOUTU_WORDS];
	uint32_t pa[PDS_ATTRS];
};

static uint32_t le32(const uint8_t *b)
{
	return (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
}

/* a DS0-side word: DS0 below 0x40, the inputs above (S1's and MOVS src1's numbering) */
static uint32_t ds0_word(const struct ta_pds *s, unsigned int w)
{
	return w < PDS_DS_WORDS ? s->ds[0][w] : s->in[(w - PDS_DS_WORDS) % PDS_INPUTS];
}

static uint32_t u_read(const struct ta_pds *s, unsigned int u)
{
	if (u < PDS_U_DS1_BASE)
		return s->ds[0][u];
	if (u < PDS_U_INPUT_BASE)
		return s->ds[1][u - PDS_U_DS1_BASE];
	return s->in[(u - PDS_U_INPUT_BASE) % PDS_INPUTS];
}

static void u_write(struct ta_pds *s, unsigned int u, uint32_t v)
{
	if (u < PDS_U_DS1_BASE)
		s->ds[0][u] = v;
	else if (u < PDS_U_INPUT_BASE)
		s->ds[1][u - PDS_U_DS1_BASE] = v;
	else
		s->in[(u - PDS_U_INPUT_BASE) % PDS_INPUTS] = v;
}

/* S1 and S2 count 16-bit halves; a 32-bit op reads the whole word (PDS.md: always even) */
static uint32_t s1_word(const struct ta_pds *s, unsigned int f)
{
	return ds0_word(s, f >> 1);
}

static uint32_t s2_word(const struct ta_pds *s, unsigned int f)
{
	return s->ds[1][(f >> 1) % PDS_DS_WORDS];
}

static uint32_t half(uint32_t v, unsigned int f)
{
	return (f & PDS_HALF_FLAG) ? v >> PDS_HALF_BITS : v & PDS_HALF_MASK;
}

/* MOVS select @sel: the DS0 pair @r1 (0x20 up the inputs) or the DS1 pair @r2 */
static uint32_t sel_word(const struct ta_pds *s, unsigned int r1, unsigned int r2, unsigned int sel)
{
	unsigned int hi = (sel & PDS_SEL_HI_FLAG) ? 1 : 0;

	if (sel & PDS_SEL_DS1_FLAG)
		return s->ds[1][(PDS_ROW_DS_WORDS * r2 + hi) % PDS_DS_WORDS];
	return ds0_word(s, PDS_ROW_DS_WORDS * r1 + hi);
}

/* DOUTD: @ctl's dwords from @addr into the task's pa, or with b25 the secondaries */
static int doutd(struct sgxemu *e, uint32_t addr, uint32_t ctl, struct ta_pds_out *out)
{
	unsigned int n = FIELD_GET(PDS_DOUTD_DWORDS_MASK, ctl) + 1;
	unsigned int reg = FIELD_GET(PDS_DOUTD_REG_MASK, ctl);
	bool sec = ctl & PDS_DOUTD_SECONDARY_FLAG;
	uint8_t b[PDS_DOUTD_DWORD_BYTES];

	if (reg + n > PDS_ATTRS) {
		sgxemu_fail(e, "TA PDS: DOUTD of %u dwords to attribute %u", n, reg);
		return -1;
	}
	for (unsigned int i = 0; i < n; i++) {
		if (sgxemu_mmu_read(e, 0, SGXEMU_REQ_TA, TA_BIF_REQ_SHIFT,
				    addr + PDS_DOUTD_DWORD_BYTES * i, b, sizeof(b))) {
			sgxemu_fail(e, "TA PDS: DOUTD from 0x%08x faulted", addr);
			return -1;
		}
		/* model: a state task sees the secondaries as its pa (STATE.md section 3) */
		if (sec)
			e->sa[0][reg + i] = le32(b);
		out->pa[reg + i] = le32(b);
	}
	return 0;
}

static int movs(struct sgxemu *e, struct ta_pds *s, uint32_t i, struct ta_pds_out *out)
{
	unsigned int r1 = FIELD_GET(PDS_MOVS_R1_MASK, i), r2 = FIELD_GET(PDS_MOVS_R2_MASK, i);
	const uint32_t d[PDS_MOVS_WORDS] = {
		sel_word(s, r1, r2, FIELD_GET(PDS_MOVS_SW0_MASK, i)),
		sel_word(s, r1, r2, FIELD_GET(PDS_MOVS_SW1_MASK, i)),
		sel_word(s, r1, r2, FIELD_GET(PDS_MOVS_SW2_MASK, i)),
		sel_word(s, r1, r2, FIELD_GET(PDS_MOVS_SW3_MASK, i)),
	};
	bool x2 = FIELD_GET(PDS_OP_MASK, i) == PDS_OP_VAL_MOVS_X2;

	/* PDS.md: x2 and s27 act as one field; either alone moves the fetch some other way */
	if (x2 != !!(i & PDS_S_FLAG)) {
		sgxemu_fail(e, "TA PDS: MOVS 0x%08x with one of x2 and s27 is not modeled", i);
		return -1;
	}
	switch (FIELD_GET(PDS_MOVS_DEST_MASK, i)) {
	case PDS_DEST_VAL_DOUTD:
		return doutd(e, x2 ? d[0] + d[2] : d[0], d[1], out);
	case PDS_DEST_VAL_DOUTA: {
		unsigned int reg = FIELD_GET(PDS_DOUTA_REG_MASK, d[1]);

		out->pa[reg % PDS_ATTRS] = d[0];
		return 0;
	}
	case PDS_DEST_VAL_DOUTU:
		memcpy(out->doutu, d, sizeof(out->doutu));
		out->launched = true;
		return 0;
	}
	sgxemu_fail(e, "TA PDS: dout%u is not modeled on the TA's side",
		    (unsigned int)FIELD_GET(PDS_MOVS_DEST_MASK, i));
	return -1;
}

/* the words at @addr, a page at a time while mapped; how many, 0 on a fault */
static unsigned int fetch_words(struct sgxemu *e, uint32_t addr, uint32_t *w, unsigned int max)
{
	uint8_t raw[PDS_PROGRAM_MAX_WORDS * 4];
	unsigned int n = 0;

	while (n < max) {
		uint32_t va = addr + 4 * n;
		unsigned int k = (SGX_MMU_PAGE_BYTES - (va & (SGX_MMU_PAGE_BYTES - 1))) / 4;
		uint64_t pa;

		if (k > max - n)
			k = max - n;
		if (n && sgxemu_mmu_translate(e, 0, SGXEMU_REQ_TA, va, false, &pa))
			break;
		if (sgxemu_mmu_read(e, 0, SGXEMU_REQ_TA, TA_BIF_REQ_SHIFT, va, raw + 4 * n, 4 * k))
			break;
		n += k;
	}
	for (unsigned int i = 0; i < n; i++)
		w[i] = le32(raw + 4 * i);
	return n;
}

/* the program at @addr with @rows data rows, its input 0 @in0: 0, or -1 with the error set */
static int pds_run(struct sgxemu *e, uint32_t addr, unsigned int rows, uint32_t in0,
		   struct ta_pds_out *out)
{
	uint32_t w[PDS_PROGRAM_MAX_WORDS];
	struct ta_pds s;
	unsigned int n, start = rows * PDS_ROW_WORDS, pc, steps;

	memset(out, 0, sizeof(*out));
	memset(&s, 0, sizeof(s));
	s.in[0] = in0;		/* the vertex index; in1, the instance, is 0 */
	n = fetch_words(e, addr, w, PDS_PROGRAM_MAX_WORDS);
	if (!n) {
		sgxemu_fail(e, "TA PDS: program fetch at 0x%08x faulted", addr);
		return -1;
	}
	if (start >= n || start > PDS_DATA_DS_WORDS * 2) {
		sgxemu_fail(e, "TA PDS: %u data rows at 0x%08x", rows, addr);
		return -1;
	}
	/* the data segment: rows of DS0 DS0 DS1 DS1 on the SGX545 (PDS.md "Program layout") */
	for (unsigned int i = 0, bank, k; i < start; i++) {
		sgxemu_pds_ds_place(e, i, &bank, &k);
		s.ds[bank][k % PDS_DS_WORDS] = w[i];
	}
	for (pc = start, steps = 0; pc < n && steps < PDS_STEP_LIMIT; steps++) {
		uint32_t i = w[pc++];
		unsigned int op = FIELD_GET(PDS_OP_MASK, i), cc = FIELD_GET(PDS_CC_MASK, i);
		bool sub = i & PDS_S_FLAG;

		if (i == PDS_HALT_RAW)
			return 0;
		if (op == PDS_OP_VAL_BRA) {
			if (cc != PDS_CC_VAL_ALWAYS && cc != PDS_CC_VAL_P0)
				goto bad_cc;
			if (cc == PDS_CC_VAL_ALWAYS || s.p0)
				pc = start + FIELD_GET(PDS_BRA_TARGET_MASK, i);
			continue;
		}
		/* model: the vertex fetch's DOUTU .cc3 always runs (PDS.md: a guess) */
		if (cc == PDS_CC_VAL_VERTEX && op == PDS_OP_VAL_MOVS &&
		    FIELD_GET(PDS_MOVS_DEST_MASK, i) == PDS_DEST_VAL_DOUTU)
			cc = PDS_CC_VAL_ALWAYS;
		if (cc != PDS_CC_VAL_ALWAYS && cc != PDS_CC_VAL_P0)
			goto bad_cc;
		if (cc == PDS_CC_VAL_P0 && !s.p0)
			continue;
		switch (op) {
		case PDS_OP_VAL_MOVS:
		case PDS_OP_VAL_MOVS_X2:
			if (movs(e, &s, i, out))
				return -1;
			break;
		case PDS_OP_VAL_ADD:
		case PDS_OP_VAL_MUL16:
		case PDS_OP_VAL_LOGIC:
		case PDS_OP_VAL_XOR: {
			unsigned int f1 = FIELD_GET(PDS_ALU_SRC1_MASK, i);
			unsigned int f2 = FIELD_GET(PDS_ALU_SRC2_MASK, i);
			uint32_t a = s1_word(&s, f1), b = s2_word(&s, f2), r;

			if (op == PDS_OP_VAL_MUL16 && !sub)
				r = half(a, f1) * half(b, f2);
			else if (op == PDS_OP_VAL_ADD && !sub)
				r = a + b;
			else if (op == PDS_OP_VAL_LOGIC)
				r = sub ? a & b : a | b;
			else if (op == PDS_OP_VAL_XOR && !sub)
				r = a ^ b;
			else {
				sgxemu_fail(e, "TA PDS: op 0x%x s1 (0x%08x) is not modeled", op, i);
				return -1;
			}
			u_write(&s, FIELD_GET(PDS_ALU_DST_MASK, i), r);
			break;
		}
		case PDS_OP_VAL_TST:
			if (i & PDS_TST_SRC2_FLAG)
				s.p0 = !s2_word(&s, FIELD_GET(PDS_ALU_SRC2_MASK, i));
			else
				s.p0 = !s1_word(&s, FIELD_GET(PDS_ALU_SRC1_MASK, i));
			break;
		case PDS_OP_VAL_SHIFT: {
			unsigned int amt = FIELD_GET(PDS_SHIFT_AMOUNT_MASK, i);
			uint32_t v = u_read(&s, FIELD_GET(PDS_SHIFT_SRC_MASK, i));

			v = amt >= PDS_WORD_BITS ? 0 : sub ? v >> amt : v << amt;
			u_write(&s, FIELD_GET(PDS_SHIFT_DST_MASK, i), v);
			break;
		}
		default:
			sgxemu_fail(e, "TA PDS: unknown word 0x%08x at 0x%08x", i,
				    addr + 4 * (pc - 1));
			return -1;
		}
	}
	sgxemu_fail(e, "TA PDS: the program at 0x%08x ran off its end", addr);
	return -1;
bad_cc:
	sgxemu_fail(e, "TA PDS: condition %u at 0x%08x is not modeled",
		    (unsigned int)FIELD_GET(PDS_CC_MASK, w[pc - 1]), addr + 4 * (pc - 1));
	return -1;
}

/* ---- running the TA's programs ------------------------------------------- */

/* A PDS program of the TA, then its task (unless @pds_only); false on a failure. */
static bool program(struct sgxemu *e, struct sgx545_ta *ta, uint32_t addr, unsigned int rows,
		    uint32_t in0, struct sgxemu_ta_task *tt, bool pds_only)
{
	struct ta_pds_out out;
	struct sgxemu_task t;
	bool ok = true;

	if (pds_run(e, addr, rows, in0, &out))
		return false;
	if (pds_only || !out.launched)
		return true;
	if (!sgxemu_pds_doutu_reaches(e, out.doutu[0]))
		return false;
	memset(&t, 0, sizeof(t));
	sgxemu_usse1_task_init(&t);
	t.core = 0;
	t.ta = tt;
	t.code_base = sgxemu_code_base(e, 0, FIELD_GET(PDS_DOUTU_W0_BASE_MASK, out.doutu[0]));
	t.pc = t.code_base + sgxemu_pds_doutu_offset(e, out.doutu[0]);
	memcpy(t.pa, out.pa, sizeof(t.pa));
	e->stats.vertex_tasks++;
	ta->cur = tt;
	/*
	 * A vertex program's phase 0 ends with emit.t3 [end] and names its last phase with
	 * phas.i; that phase sends emit.t1 (sgx_fixed.c VS_EPILOGUE). model: the phases run
	 * back to back in one task.
	 */
	for (unsigned int ph = 0; ph < TASK_PHASES_MAX; ph++) {
		if (!sgxemu_usse_run(e, &t, TASK_BUDGET) || t.failed) {
			ok = false;
			break;
		}
		if (tt->last || !t.has_phase1)
			break;
		t.pc = t.phase1;
		t.has_phase1 = false;
	}
	ta->cur = NULL;
	if (ok)
		sgxemu_time_ta_task(e, &t);
	return ok;
}

/* ---- triangles ----------------------------------------------------------- */

static float lerp(float a, float b, float t)
{
	return a + (b - a) * t;
}

static void vlerp(const struct ta_vertex *a, const struct ta_vertex *b, float t,
		  struct ta_vertex *o)
{
	for (unsigned int i = 0; i < POSITION_DWORDS; i++)
		o->clip[i] = lerp(a->clip[i], b->clip[i], t);
	for (unsigned int i = 0; i < SET_DWORDS; i++)
		o->set[i] = lerp(a->set[i], b->set[i], t);
	for (unsigned int i = 0; i < UCP_MAX; i++)
		o->ucp[i] = lerp(a->ucp[i], b->ucp[i], t);
	o->size = a->size;
}

typedef float (*plane_fn)(const struct ta_vertex *, unsigned int);

static float d_wclamp(const struct ta_vertex *v, unsigned int k)
{
	return v->clip[3];
}

static float d_near(const struct ta_vertex *v, unsigned int k)
{
	return v->clip[2] + v->clip[3];
}

static float d_far(const struct ta_vertex *v, unsigned int k)
{
	return v->clip[3] - v->clip[2];
}

static float d_ucp(const struct ta_vertex *v, unsigned int k)
{
	return v->ucp[k];
}

/* the planes the state clips against: each its distance, the W clamp's less @wc */
struct ta_planes {
	plane_fn fn[CLIP_PLANES_FIXED + UCP_MAX];
	unsigned int arg[CLIP_PLANES_FIXED + UCP_MAX];
	unsigned int n;
	float wc;
};

static float plane_d(const struct ta_planes *pl, unsigned int i, const struct ta_vertex *v)
{
	return pl->fn[i](v, pl->arg[i]) - (pl->fn[i] == d_wclamp ? pl->wc : 0.0f);
}

static void planes_of(const struct ta_state *s, struct ta_planes *pl)
{
	uint32_t ucp = s->outsel & OUTSEL_CLIP_PLANES_MASK;

	pl->n = 0;
	pl->wc = f32(s->wclamp);
	pl->fn[pl->n] = d_wclamp, pl->arg[pl->n++] = 0;
	pl->fn[pl->n] = d_near, pl->arg[pl->n++] = 0;
	pl->fn[pl->n] = d_far, pl->arg[pl->n++] = 0;
	for (unsigned int p = 0; p < UCP_MAX; p++)
		if (ucp & BIT(p))
			pl->fn[pl->n] = d_ucp, pl->arg[pl->n++] = p;
}

/* the polygon @p (@n vertices) clipped to plane @i's d(v) >= 0, into @q; its new count */
static unsigned int clip_plane(const struct ta_planes *pl, unsigned int i,
			       const struct ta_vertex *p, unsigned int n, struct ta_vertex *q)
{
	unsigned int m = 0;

	for (unsigned int k = 0; k < n; k++) {
		const struct ta_vertex *a = &p[k], *b = &p[(k + 1) % n];
		float da = plane_d(pl, i, a), db = plane_d(pl, i, b);

		if (da >= 0.0f && m < CLIP_VERTS_MAX)
			q[m++] = *a;
		/* from the inside end to the outside one, so two triangles that share an edge
		 * get the same point (sgx544_ta.c) */
		if ((da >= 0.0f) != (db >= 0.0f) && m < CLIP_VERTS_MAX) {
			if (da >= 0.0f)
				vlerp(a, b, da / (da - db), &q[m++]);
			else
				vlerp(b, a, db / (db - da), &q[m++]);
		}
	}
	return m;
}

static bool scene_room(struct sgxemu *e, struct sgxemu_ta_scene *s, size_t floats)
{
	if (s->n >= SGXEMU_TA_PRIMS_MAX) {
		sgxemu_fail(e, "TA: more than %u triangles in a scene", SGXEMU_TA_PRIMS_MAX);
		return false;
	}
	if (s->n == s->cap) {
		size_t cap = s->cap ? 2 * s->cap : 1024;
		void *p = realloc(s->prim, cap * sizeof(*s->prim));

		if (!p) {
			sgxemu_fail(e, "TA: out of memory");
			return false;
		}
		s->prim = p;
		s->cap = cap;
	}
	if (s->npool + floats > s->cappool) {
		size_t cap = s->cappool ? 2 * s->cappool : 65536;
		void *p;

		while (cap < s->npool + floats)
			cap *= 2;
		p = realloc(s->pool, cap * sizeof(*s->pool));
		if (!p) {
			sgxemu_fail(e, "TA: out of memory");
			return false;
		}
		s->pool = p;
		s->cappool = cap;
	}
	return true;
}

/* the scene tiles @p touches within the screen and the region clip, or false for none */
static bool bin(const struct sgx545_ta *ta, struct sgxemu_ta_prim *p)
{
	const struct ta_state *s = &ta->st;
	float x0 = p->v[0].x, x1 = x0, y0 = p->v[0].y, y1 = y0;
	float sx0 = 0.0f, sy0 = 0.0f;
	float sx1 = (float)(ta->tiles_x * SGXEMU_TILE_PX);
	float sy1 = (float)(ta->tiles_y * SGXEMU_TILE_PX);

	for (unsigned int k = 1; k < SGXEMU_TA_VERTICES; k++) {
		x0 = p->v[k].x < x0 ? p->v[k].x : x0;
		x1 = p->v[k].x > x1 ? p->v[k].x : x1;
		y0 = p->v[k].y < y0 ? p->v[k].y : y0;
		y1 = p->v[k].y > y1 ? p->v[k].y : y1;
	}
	if (s->rgn[0] & RGN0_ENABLE_FLAG) {
		float rx0 = (float)(FIELD_GET(RGN_MIN_MASK, s->rgn[0]) * SGX545_TE_TILE_W);
		float rx1 = (float)((FIELD_GET(RGN_MAX_MASK, s->rgn[0]) + 1) * SGX545_TE_TILE_W);
		float ry0 = (float)(FIELD_GET(RGN_MIN_MASK, s->rgn[1]) * SGX545_TE_TILE_H);
		float ry1 = (float)((FIELD_GET(RGN_MAX_MASK, s->rgn[1]) + 1) * SGX545_TE_TILE_H);

		sx0 = rx0 > sx0 ? rx0 : sx0;
		sy0 = ry0 > sy0 ? ry0 : sy0;
		sx1 = rx1 < sx1 ? rx1 : sx1;
		sy1 = ry1 < sy1 ? ry1 : sy1;
	}
	x0 = x0 > sx0 ? x0 : sx0;
	y0 = y0 > sy0 ? y0 : sy0;
	x1 = x1 < sx1 - 1.0f ? x1 : sx1 - 1.0f;
	y1 = y1 < sy1 - 1.0f ? y1 : sy1 - 1.0f;
	if (!(x0 <= x1 && y0 <= y1) || x1 < 0.0f || y1 < 0.0f)
		return false;
	p->tx0 = (unsigned int)x0 / SGXEMU_TILE_PX;
	p->ty0 = (unsigned int)y0 / SGXEMU_TILE_PX;
	p->tx1 = (unsigned int)x1 / SGXEMU_TILE_PX;
	p->ty1 = (unsigned int)y1 / SGXEMU_TILE_PX;
	return true;
}

/* a vertex's window position, depth and 1/w (window-coordinate state: as given) */
static struct sgxemu_ta_vtx project(const struct ta_state *s, const struct ta_vertex *v)
{
	const float *c = v->clip;
	struct sgxemu_ta_vtx w;

	if (s->mte & MTE_WINDOW_COORDS_FLAG)
		return (struct sgxemu_ta_vtx){ c[0], c[1], c[2], 1.0f };
	w.rhw = 1.0f / c[3];
	w.x = c[0] * w.rhw * s->vp[VP_X_SCALE] + s->vp[VP_X_OFFSET];
	w.y = c[1] * w.rhw * s->vp[VP_Y_SCALE] + s->vp[VP_Y_OFFSET];
	w.z = c[2] * w.rhw * s->vp[VP_Z_SCALE] + s->vp[VP_Z_OFFSET];
	return w;
}

/* a set of @comps components from @at, as pixel.h keeps it: missing ones 0, w 1 */
static void put_set(float *out, const struct ta_vertex *v, unsigned int at, unsigned int comps)
{
	for (unsigned int c = 0; c < SGXEMU_TA_SET_COMPS; c++) {
		if (c < comps && at + c < SET_DWORDS)
			out[c] = v->set[at + c];
		else
			out[c] = c == SGXEMU_TA_SET_COMPS - 1 ? 1.0f : 0.0f;
	}
}

/* The polygon @a (window positions @w, @n vertices) as a fan of triangles in the scene. */
static bool fan(struct sgxemu *e, struct sgx545_ta *ta, const struct ta_vertex *a,
		const struct sgxemu_ta_vtx *w, unsigned int n, bool back)
{
	struct ta_state *s = &ta->st;
	uint8_t comps[SGXEMU_TA_SETS_MAX];
	unsigned int nsets = sets_of(s->tsp, comps);
	bool two = s->ispa[0] & ISPA_TWO_SIDED_FLAG;

	for (unsigned int k = 1; k + 1 < n; k++) {
		struct sgxemu_ta_scene *sc = &ta->scene;
		const unsigned int idx[SGXEMU_TA_VERTICES] = { 0, k, k + 1 };
		const size_t floats = (size_t)SGXEMU_TA_VERTICES * nsets * SGXEMU_TA_SET_COMPS;
		struct sgxemu_ta_prim *p;
		unsigned int face;

		if (!scene_room(e, sc, floats))
			return false;
		p = &sc->prim[sc->n];
		memset(p, 0, sizeof(*p));
		p->back = back;
		/* the second group for the counter-clockwise ones in memory (see the top) */
		face = two && !back ? 1 : 0;
		p->ispa = s->ispa[face];
		p->ispb = s->ispb[face];
		p->ispc = s->ispc[face];
		memcpy(p->pds, s->pds, sizeof(p->pds));
		p->nsets = nsets;
		memcpy(p->set_comps, comps, sizeof(comps));
		p->sets = sc->npool;
		for (unsigned int j = 0; j < SGXEMU_TA_VERTICES; j++) {
			const struct ta_vertex *v = &a[idx[j]];
			unsigned int at = 0;

			p->v[j] = w[idx[j]];
			/* the sets in order, each as wide as its size (o4 up, not padded) */
			for (unsigned int si = 0; si < nsets; si++) {
				float *out = &sc->pool[sc->npool + ((size_t)j * nsets + si) *
								   SGXEMU_TA_SET_COMPS];

				put_set(out, v, at, comps[si]);
				at += comps[si];
			}
		}
		if (!bin(ta, p))
			continue;
		sc->npool += floats;
		sc->n++;
		e->stats.ta_triangles++;
		sgxemu_time_ta_triangle(e, (p->tx1 - p->tx0 + 1) * (p->ty1 - p->ty0 + 1));
	}
	return true;
}

static bool triangle(struct sgxemu *e, struct sgx545_ta *ta, const struct ta_vertex *in)
{
	struct ta_state *s = &ta->st;
	struct ta_vertex buf[2][CLIP_VERTS_MAX], *a = buf[0], *b = buf[1];
	struct sgxemu_ta_vtx w[CLIP_VERTS_MAX];
	bool window = s->mte & MTE_WINDOW_COORDS_FLAG;
	unsigned int n = SGXEMU_TA_VERTICES, cull = FIELD_GET(MTE_CULL_MASK, s->mte);
	float area;

	memcpy(a, in, SGXEMU_TA_VERTICES * sizeof(*a));
	if (!window) {
		struct ta_planes pl;

		planes_of(s, &pl);
		for (unsigned int i = 0; i < pl.n && n >= SGXEMU_TA_VERTICES; i++) {
			struct ta_vertex *t = a;

			n = clip_plane(&pl, i, a, n, b);
			a = b;
			b = t;
		}
	}
	if (n < SGXEMU_TA_VERTICES)
		return true;
	for (unsigned int k = 0; k < n; k++)
		w[k] = project(s, &a[k]);
	/* the winding in memory (y down): positive area is clockwise there */
	area = (w[1].x - w[0].x) * (w[2].y - w[0].y) - (w[2].x - w[0].x) * (w[1].y - w[0].y);
	if (area == 0.0f || area != area)
		return true;
	if (!window && ((cull == MTE_CULL_VAL_CW && area > 0.0f) ||
			(cull == MTE_CULL_VAL_CCW && area < 0.0f)))
		return true;
	return fan(e, ta, a, w, n, area > 0.0f);
}

/* the width the line's ISPB gives, in pixels */
static float line_width(const struct ta_state *s)
{
	bool two = s->ispa[0] & ISPA_TWO_SIDED_FLAG;
	unsigned int f = FIELD_GET(ISPB_LINE_WIDTH_MASK, s->ispb[two ? 1 : 0]);

	return f ? (float)f / LINE_WIDTH_UNIT : LINE_WIDTH_DEFAULT;
}

/*
 * A line (STATE.md "Lines and points"): the segment clipped to the planes, then GL's
 * parallelogram, the width across the minor axis; each end's sets at its two corners.
 * Lines are front-facing and not culled.
 */
static bool line(struct sgxemu *e, struct sgx545_ta *ta, const struct ta_vertex *in)
{
	struct ta_state *s = &ta->st;
	struct ta_vertex a[LINE_ENDS] = { in[0], in[1] }, q[QUAD_CORNERS];
	struct sgxemu_ta_vtx w[QUAD_CORNERS], p0, p1;
	float h = line_width(s) * POINT_HALF;
	bool xmajor;

	if (!(s->mte & MTE_WINDOW_COORDS_FLAG)) {
		struct ta_planes pl;

		planes_of(s, &pl);
		for (unsigned int i = 0; i < pl.n; i++) {
			float d0 = plane_d(&pl, i, &a[0]), d1 = plane_d(&pl, i, &a[1]);
			struct ta_vertex m;

			if (d0 < 0.0f && d1 < 0.0f)
				return true;
			if ((d0 < 0.0f) == (d1 < 0.0f))
				continue;
			vlerp(&a[0], &a[1], d0 / (d0 - d1), &m);
			a[d0 < 0.0f ? 0 : 1] = m;
		}
	}
	p0 = project(s, &a[0]);
	p1 = project(s, &a[1]);
	xmajor = fabsf(p1.x - p0.x) >= fabsf(p1.y - p0.y);
	w[0] = p0, w[1] = p1, w[2] = p1, w[3] = p0;
	for (unsigned int k = 0; k < QUAD_CORNERS; k++) {
		float d = k < LINE_ENDS ? -h : h;

		if (xmajor)
			w[k].y += d;
		else
			w[k].x += d;
	}
	q[0] = a[0], q[1] = a[1], q[2] = a[1], q[3] = a[0];
	return fan(e, ta, q, w, QUAD_CORNERS, false);
}

/*
 * A point (the same section): the square [c - S/2, c + S/2), S the vertex program's last
 * output dword. model: a point outside a plane is dropped whole; its sets are flat over
 * the square.
 */
static bool point(struct sgxemu *e, struct sgx545_ta *ta, const struct ta_vertex *in)
{
	struct ta_state *s = &ta->st;
	struct ta_vertex q[QUAD_CORNERS];
	struct sgxemu_ta_vtx w[QUAD_CORNERS], c;
	float h;

	if (!(s->mte & MTE_WINDOW_COORDS_FLAG)) {
		struct ta_planes pl;

		planes_of(s, &pl);
		for (unsigned int i = 0; i < pl.n; i++)
			if (plane_d(&pl, i, in) < 0.0f)
				return true;
	}
	if (!(in->size > 0.0f))
		return true;
	c = project(s, in);
	h = in->size * POINT_HALF;
	for (unsigned int k = 0; k < QUAD_CORNERS; k++) {
		w[k] = c;
		w[k].x += (k == 1 || k == 2) ? h : -h;
		w[k].y += (k >= 2) ? h : -h;
		q[k] = *in;
	}
	return fan(e, ta, q, w, QUAD_CORNERS, false);
}

/* ---- the VDM stream ------------------------------------------------------ */

/* the vertex task's outputs as a vertex, per the state's output select and sets */
static void to_vertex(const struct ta_state *s, const uint32_t *o, struct ta_vertex *v)
{
	unsigned int n = out_dwords(s), setdw = set_dwords(s);
	uint32_t ucp = s->outsel & OUTSEL_CLIP_PLANES_MASK;

	memset(v, 0, sizeof(*v));
	for (unsigned int i = 0; i < POSITION_DWORDS; i++)
		v->clip[i] = f32(o[i]);
	for (unsigned int i = 0; i < setdw && i < SET_DWORDS && POSITION_DWORDS + i < n; i++)
		v->set[i] = f32(o[POSITION_DWORDS + i]);
	/* plane p's distance in o<first after the sets + p> (STATE.md "User clip planes") */
	for (unsigned int p = 0; p < UCP_MAX; p++) {
		unsigned int k = POSITION_DWORDS + setdw + p;

		if ((ucp & BIT(p)) && k < n)
			v->ucp[p] = f32(o[k]);
	}
	if ((s->outsel & OUTSEL_PSIZE_FLAG) && n > POSITION_DWORDS)
		v->size = f32(o[n - 1]);
}

/* the vertex at index-list position @pos, shaded or from the draw's cache, into @v */
static bool shade(struct sgxemu *e, struct sgx545_ta *ta, const struct ta_draw *d, unsigned int pos,
		  struct ta_vertex *v)
{
	unsigned int bytes = d->idx32 ? INDEX32_BYTES : INDEX16_BYTES;
	uint32_t at = d->idx_va + pos * bytes, index;
	uint8_t b[INDEX32_BYTES] = { 0 };
	struct sgxemu_ta_task tt;
	struct ta_vcache *c;

	if (sgxemu_mmu_read(e, 0, SGXEMU_REQ_TA, TA_BIF_REQ_SHIFT, at, b, bytes)) {
		sgxemu_fail(e, "TA: the index list at 0x%08x faulted", at);
		return false;
	}
	index = d->idx32 ? le32(b) : (uint32_t)b[0] | (uint32_t)b[1] << 8;
	c = &ta->vc[index % VCACHE_ENTRIES];
	if (c->valid && c->index == index) {
		*v = c->v;
		return true;
	}
	memset(&tt, 0, sizeof(tt));
	if (!program(e, ta, d->pds, d->rows, index, &tt, false))
		return false;
	if (!tt.emitted) {
		sgxemu_fail(e, "TA: the vertex task for index %u ended without an emit", index);
		return false;
	}
	to_vertex(&ta->st, tt.o, v);
	c->valid = true;
	c->index = index;
	c->v = *v;
	return true;
}

enum ta_kind { TA_TRIANGLE, TA_LINE, TA_POINT };

/* one primitive from the index-list positions @pos */
static bool prim(struct sgxemu *e, struct sgx545_ta *ta, const struct ta_draw *d,
		 const unsigned int *pos, enum ta_kind kind)
{
	struct ta_vertex v[SGXEMU_TA_VERTICES];
	unsigned int n = kind == TA_TRIANGLE ? SGXEMU_TA_VERTICES : kind == TA_LINE ? LINE_ENDS : 1;

	for (unsigned int k = 0; k < n; k++)
		if (!shade(e, ta, d, pos[k], &v[k]))
			return false;
	switch (kind) {
	case TA_TRIANGLE: return triangle(e, ta, v);
	case TA_LINE: return line(e, ta, v);
	default: return point(e, ta, &v[0]);
	}
}

static bool draw(struct sgxemu *e, struct sgx545_ta *ta, const uint32_t w[VDM_DRAW_WORDS])
{
	unsigned int count = FIELD_GET(VDM_DRAW_W0_COUNT_MASK, w[0]);
	unsigned int code = FIELD_GET(VDM_DRAW_W0_PRIM_MASK, w[0]);
	bool adj = w[0] & VDM_DRAW_W0_ADJ_FLAG, fanned = w[0] & VDM_DRAW_W0_FAN_FLAG;
	struct ta_draw d;

	if (w[0] & VDM_DRAW_W0_FAULT_FLAG) {
		sgxemu_fail(e, "TA: draw 0x%08x: b25 faults the VDM, not modeled", w[0]);
		return false;
	}
	if (FIELD_GET(VDM_DRAW_W2_OFFSET_MASK, w[VDM_DRAW_W2])) {
		sgxemu_fail(e, "TA: draw word 2 0x%08x: an index offset is not modeled",
			    w[VDM_DRAW_W2]);
		return false;
	}
	d.idx32 = w[VDM_DRAW_W2] & VDM_DRAW_W2_INDEX32_FLAG;
	d.idx_va = w[VDM_DRAW_W1_INDEX_ADDR] &
		   (d.idx32 ? VDM_INDEX32_ADDR_MASK : VDM_INDEX16_ADDR_MASK);
	d.pds = FIELD_GET(VDM_PDS_ADDR_MASK, w[VDM_DRAW_W4]) << VDM_PDS_ADDR_SHIFT;
	d.rows = FIELD_GET(VDM_DRAW_W5_ROWS_MASK, w[VDM_DRAW_W5]);
	for (unsigned int i = 0; i < VCACHE_ENTRIES; i++)
		ta->vc[i].valid = false;
	if (fanned) {
		/* hardware (STATE.md "VDM draw"): with points nothing is drawn */
		if (code == VDM_PRIM_VAL_POINTS)
			return true;
		if (code != VDM_PRIM_VAL_TRIANGLES || adj) {
			sgxemu_fail(e, "TA: draw 0x%08x: primitive %u with b28 is not modeled",
				    w[0], code);
			return false;
		}
		for (unsigned int i = 1; i + 2 <= count; i++) {
			const unsigned int pos[SGXEMU_TA_VERTICES] = { 0, i, i + 1 };

			if (!prim(e, ta, &d, pos, TA_TRIANGLE))
				return false;
		}
		return true;
	}
	switch (code) {
	case VDM_PRIM_VAL_TRIANGLES: {
		unsigned int per = adj ? TRI_ADJ_STRIDE : SGXEMU_TA_VERTICES, step = adj ? 2 : 1;

		for (unsigned int i = 0; i + per <= count; i += per) {
			const unsigned int pos[SGXEMU_TA_VERTICES] = { i, i + step, i + 2 * step };

			if (!prim(e, ta, &d, pos, TA_TRIANGLE))
				return false;
		}
		return true;
	}
	case VDM_PRIM_VAL_LINES: {
		unsigned int per = adj ? LINE_ADJ_STRIDE : LINE_ENDS, first = adj ? 1 : 0;

		for (unsigned int i = 0; i + per <= count; i += per) {
			const unsigned int pos[LINE_ENDS] = { i + first, i + first + 1 };

			if (!prim(e, ta, &d, pos, TA_LINE))
				return false;
		}
		return true;
	}
	case VDM_PRIM_VAL_POINTS:
		if (adj) {
			sgxemu_fail(e, "TA: draw 0x%08x: points with adjacency are not modeled",
				    w[0]);
			return false;
		}
		/* model: without a point size there is nothing to draw (the DDK draws nothing) */
		if (!(ta->st.outsel & OUTSEL_PSIZE_FLAG)) {
			sgxemu_logf(e, SGXEMU_TRACE_TASKS_FLAG,
				    "TA: a point draw with no point size");
			return true;
		}
		for (unsigned int i = 0; i < count; i++)
			if (!prim(e, ta, &d, &i, TA_POINT))
				return false;
		return true;
	default:
		/* a strip: GL's order, every other triangle's first two swapped */
		if (adj) {
			unsigned int tris = count >= STRIP_ADJ_MIN ?
					    (count - STRIP_ADJ_LEAD) / 2 : 0;

			for (unsigned int i = 0; i < tris; i++) {
				const unsigned int pos[SGXEMU_TA_VERTICES] = {
					2 * i + (i & 1 ? 2 : 0), 2 * i + (i & 1 ? 0 : 2), 2 * i + 4,
				};

				if (!prim(e, ta, &d, pos, TA_TRIANGLE))
					return false;
			}
			return true;
		}
		for (unsigned int i = 0; i + SGXEMU_TA_VERTICES <= count; i++) {
			const unsigned int pos[SGXEMU_TA_VERTICES] = {
				i + (i & 1), i + 1 - (i & 1), i + 2,
			};

			if (!prim(e, ta, &d, pos, TA_TRIANGLE))
				return false;
		}
		return true;
	}
}

/* the screen in scene tiles: 0x0248's size, or (model) 0x0210's tiles when it is 0 */
static void screen(struct sgxemu *e, struct sgx545_ta *ta)
{
	const struct sgxemu_bank *b = &e->core[0];
	uint32_t sz = b->w[SGX545_CR_TA_SCREEN / 4], te = b->w[SGX545_CR_TA_TE_SCREEN / 4];
	unsigned int w, h;

	if (sz || !te) {
		w = FIELD_GET(SGX545_TA_SCREEN_W_MASK, sz) + 1;
		h = FIELD_GET(SGX545_TA_SCREEN_H_MASK, sz) + 1;
	} else {
		w = (FIELD_GET(SGX545_TA_TE_SCREEN_LAST_X_MASK, te) + 1) * SGX545_TE_TILE_W;
		h = (FIELD_GET(SGX545_TA_TE_SCREEN_LAST_Y_MASK, te) + 1) * SGX545_TE_TILE_H;
	}
	ta->tiles_x = (w + SGXEMU_TILE_PX - 1) / SGXEMU_TILE_PX;
	ta->tiles_y = (h + SGXEMU_TILE_PX - 1) / SGXEMU_TILE_PX;
}

static void kick(struct sgxemu *e, struct sgx545_ta *ta)
{
	uint32_t va = e->core[0].w[SGX545_CR_TA_VDM / 4];

	screen(e, ta);
	/*
	 * model: a scene lasts until a render has drawn it. A render's TA kicks (the draws, then
	 * the closing pass with none) all add to one scene, as they add to one parameter buffer.
	 */
	if (ta->scene.drawn) {
		ta->scene.n = 0;
		ta->scene.npool = 0;
		ta->scene.closed = false;
		ta->scene.drawn = false;
	}
	for (unsigned int n = 0; n < VDM_STREAM_WORDS_MAX;) {
		uint32_t w[VDM_DRAW_WORDS] = { 0 };
		unsigned int type;

		if (!rd32(e, va, &w[0])) {
			sgxemu_fail(e, "TA: the VDM stream at 0x%08x faulted", va);
			return;
		}
		type = FIELD_GET(VDM_TYPE_MASK, w[0]);
		switch (type) {
		case VDM_TYPE_VAL_END:
			return;
		case VDM_TYPE_VAL_STATE:
		case VDM_TYPE_VAL_TERMINATE: {
			struct sgxemu_ta_task tt = { .state = true };
			bool term = type == VDM_TYPE_VAL_TERMINATE;
			uint32_t pds = FIELD_GET(VDM_PDS_ADDR_MASK, w[0]) << VDM_PDS_ADDR_SHIFT;

			if (!rd32(e, va + 4, &w[1])) {
				sgxemu_fail(e, "TA: the VDM stream at 0x%08x faulted", va + 4);
				return;
			}
			if (!program(e, ta, pds, FIELD_GET(VDM_STATE_ROWS_MASK, w[1]), 0, &tt,
				     term))
				return;
			if (term)
				ta->scene.closed = true;
			va += VDM_ENTRY_WORDS * 4;
			n += VDM_ENTRY_WORDS;
			break;
		}
		case VDM_TYPE_VAL_DRAW:
			for (unsigned int i = 1; i < VDM_DRAW_WORDS; i++)
				if (!rd32(e, va + 4 * i, &w[i])) {
					sgxemu_fail(e, "TA: the VDM stream at 0x%08x faulted",
						    va + 4 * i);
					return;
				}
			if (!draw(e, ta, w))
				return;
			va += VDM_DRAW_WORDS * 4;
			n += VDM_DRAW_WORDS;
			break;
		default:
			sgxemu_fail(e, "TA: VDM entry 0x%08x at 0x%08x is not modeled", w[0], va);
			return;
		}
	}
	sgxemu_fail(e, "TA: the VDM stream has no end");
}

void sgxemu_ta545_run(struct sgxemu *e)
{
	struct sgx545_ta *ta = e->ta545;
	uint32_t kicked, edm_sa[USSE1_REGS];

	if (!ta || !ta->kicked)
		return;
	kicked = ta->kicked;
	ta->kicked = 0;
	e->stats.ta_kicks++;
	sgxemu_time_ta_kick(e);
	/* model: the TA's secondaries are its own; the core's sa is the EDM's around the kick */
	memcpy(edm_sa, e->sa[0], sizeof(edm_sa));
	memcpy(e->sa[0], ta->sa, sizeof(ta->sa));
	kick(e, ta);
	memcpy(ta->sa, e->sa[0], sizeof(ta->sa));
	memcpy(e->sa[0], edm_sa, sizeof(edm_sa));
	/* every kick ends with TA_FINISHED, those that don't end the scene too (UKERNEL.md 5) */
	for (unsigned int c = 0; c < e->p->cores; c++)
		if (kicked & BIT(c))
			sgxemu_raise(e, c, SGX_CR_EVENT_STATUS,
				     SGX545_EVENT_STATUS_TA_FINISHED_FLAG);
}
