// SPDX-License-Identifier: MIT
/* Copyright © 2026 Andrew Haines */

/*
 * The SGX544's TA: a kick (0x0200 = 1) walks the VDM control stream at 0x0238.
 *
 *   state entry (type 4)   its PDS program runs; for the draw's block (index 1)
 *                          the state task runs and its emit.t1 hands the TA the
 *                          state block in o0 up (STATE.md section 3)
 *   draw entry (type 8)    per index the vertex PDS fetches the attributes
 *                          (DOUTD) and the vertex task runs; its emit.t1 hands
 *                          the TA the clip position (o0-o3) and the sets (o4 up)
 *   terminate (type 6)     the scene ends: the region headers at 0x021c get
 *                          their first and last marks, EVENT_STATUS b13
 *   end (0xc0000000)       the kick ends
 *
 * The TA clips each triangle to w >= the W clamp and to GL's near and far
 * planes, divides by w, applies the viewport (or, with the MTE word's b16, takes
 * the position as window coordinates), culls by the MTE word's b0-1 and bins it
 * into the tiles its box touches. The 3D draws the scene's triangles in each
 * tile after the tile's control-stream objects (sgx544_3d.c).
 *
 * Sources: mesa/src/gallium/winsys/sgx/drm/sgx544_words.h ("the TA stage"),
 * docs/STATE.md section 3, sgx544-a31.md rounds 12-38, drm/powervr_sgx/pvrsgx_ta.c.
 * model (G), where those are silent:
 *  - the scene is the model's own form, not the parameter buffer's;
 *  - each vertex runs as its own task (the hardware batches 8 or 16);
 *  - a vertex program's DOUTU (condition 3) always runs;
 *  - the terminate frame's update entries (indices 2-7) run their PDS only;
 *  - near and far clipping follow GL (-w <= z <= w), since dEQP passes on the
 *    hardware; the clip against x and y is the 3D's (it draws within the tile),
 *    but for the window range's end at 3072 (bin());
 *  - ISPA's object type bits are left as the block has them (triangles only).
 */
#include <stdlib.h>
#include <math.h>
#include <string.h>

#include "pixel.h"

/* the VDM stream (sgx544_words.h SGX544_VDM_*) */
#define VDM_TYPE_MASK			GENMASK(31, 28)
#define   VDM_TYPE_VAL_STATE		4
#define   VDM_TYPE_VAL_TERMINATE	6
#define   VDM_TYPE_VAL_DRAW		8
#define   VDM_TYPE_VAL_END		0xc
#define VDM_PDS_ADDR_MASK		GENMASK(27, 0)
#define VDM_PDS_ADDR_UNIT_BYTES		16
#define VDM_STATE_ROWS_MASK		GENMASK(31, 26)
#define VDM_STATE_ROW_DWORDS		2
#define VDM_STATE_INDEX_MASK		GENMASK(15, 13)
#define   VDM_STATE_INDEX_VAL_BLOCK	1
#define VDM_ENTRY_WORDS			2
#define VDM_DRAW_WORDS			6
#define VDM_DRAW_W0_COUNT_MASK		GENMASK(21, 0)
#define VDM_DRAW_W0_PRIM_MASK		GENMASK(27, 26)
#define   VDM_DRAW_PRIM_VAL_TRIANGLES	0
#define   VDM_DRAW_PRIM_VAL_LINES	1
#define   VDM_DRAW_PRIM_VAL_POINTS	2
#define VDM_DRAW_W1_INDEX_ADDR		1
#define VDM_DRAW_W2_INDEX32_SHIFT	24	/* (inferred) set: 32-bit indices */
#define VDM_DRAW_W2_INDEX32_FLAG	BIT(VDM_DRAW_W2_INDEX32_SHIFT)
#define VDM_DRAW_W2			2
#define VDM_DRAW_W4			4
#define VDM_DRAW_W5			5
#define VDM_DRAW_INFO_ROWS_MASK		GENMASK(6, 0)
#define VDM_DRAW_ROW_DWORDS		4
#define VDM_STREAM_WORDS_MAX		(1u << 22)	/* a runaway stream */
#define INDEX16_BYTES			2
#define INDEX32_BYTES			4

/* the state block (STATE.md section 3): the header's groups in order */
#define BLK_HDR_ISPA_SHIFT		0
#define BLK_HDR_ISPA_FLAG		BIT(BLK_HDR_ISPA_SHIFT)
#define BLK_HDR_ISPB_SHIFT		1
#define BLK_HDR_ISPB_FLAG		BIT(BLK_HDR_ISPB_SHIFT)
#define BLK_HDR_ISPC_SHIFT		2
#define BLK_HDR_ISPC_FLAG		BIT(BLK_HDR_ISPC_SHIFT)
#define BLK_HDR_ISPA2_SHIFT		3
#define BLK_HDR_ISPA2_FLAG		BIT(BLK_HDR_ISPA2_SHIFT)
#define BLK_HDR_ISPB2_SHIFT		4
#define BLK_HDR_ISPB2_FLAG		BIT(BLK_HDR_ISPB2_SHIFT)
#define BLK_HDR_ISPC2_SHIFT		5
#define BLK_HDR_ISPC2_FLAG		BIT(BLK_HDR_ISPC2_SHIFT)
#define BLK_HDR_PDS_SHIFT		6
#define BLK_HDR_PDS_FLAG		BIT(BLK_HDR_PDS_SHIFT)
#define BLK_HDR_RGN_CLIP_SHIFT		7
#define BLK_HDR_RGN_CLIP_FLAG		BIT(BLK_HDR_RGN_CLIP_SHIFT)
#define BLK_HDR_VIEWPORT_SHIFT		8
#define BLK_HDR_VIEWPORT_FLAG		BIT(BLK_HDR_VIEWPORT_SHIFT)
#define BLK_HDR_ZERO_SHIFT		9
#define BLK_HDR_ZERO_FLAG		BIT(BLK_HDR_ZERO_SHIFT)
#define BLK_HDR_OUTSEL_SHIFT		10
#define BLK_HDR_OUTSEL_FLAG		BIT(BLK_HDR_OUTSEL_SHIFT)
#define BLK_HDR_WCLAMP_SHIFT		11
#define BLK_HDR_WCLAMP_FLAG		BIT(BLK_HDR_WCLAMP_SHIFT)
#define BLK_HDR_MTE_SHIFT		12
#define BLK_HDR_MTE_FLAG		BIT(BLK_HDR_MTE_SHIFT)
#define BLK_HDR_TSP_SHIFT		14
#define BLK_HDR_TSP_FLAG		BIT(BLK_HDR_TSP_SHIFT)
#define BLK_HDR_TSP2_SHIFT		15
#define BLK_HDR_TSP2_FLAG		BIT(BLK_HDR_TSP2_SHIFT)
#define BLK_PDS_WORDS			3
#define BLK_RGN_CLIP_WORDS		2
#define BLK_VIEWPORT_WORDS		6
#define BLK_WORDS_MAX			SGXEMU_USSE_OUTPUTS
/* the viewport's six words: x offset, x scale, y offset, y scale, z offset, z scale */
#define VP_X_OFFSET			0
#define VP_X_SCALE			1
#define VP_Y_OFFSET			2
#define VP_Y_SCALE			3
#define VP_Z_OFFSET			4
#define VP_Z_SCALE			5
/* the output select (sgx544_words.h SGX544_TA_BLOCK_OUTSEL_*) */
#define OUTSEL_DWORDS_MASK		GENMASK(31, 24)
#define OUTSEL_PSIZE_SHIFT		8
#define OUTSEL_PSIZE_FLAG		BIT(OUTSEL_PSIZE_SHIFT)
#define OUTSEL_COLOR_SHIFT		11	/* o4-o7 packed into a color dword */
#define OUTSEL_COLOR_FLAG		BIT(OUTSEL_COLOR_SHIFT)
#define OUTSEL_DWORDS_DEFAULT		8	/* the working selects with no count: o0-o7 */
#define POSITION_DWORDS			4
#define LINE_ENDS			2
#define QUAD_CORNERS			4
#define LINE_HALF_WIDTH			0.5f	/* GL's 1-px line */
/* ISP A b28-31: a line's width in whole pixels less one (hardware, A31 and Fire, 2026-12-28: 3
 * draws a line 4 pixels across, horizontal and vertical; a wide line is the same x- or y-major
 * parallelogram as a 1-px one, its width across the minor axis) */
#define ISPA_LINE_SIZE_MASK		GENMASK(31, 28)
#define ISPA_LINE_SIZE_BIAS		1u
#define POINT_HALF			0.5f
#define POINT_VIS_SET_NUDGE		0.0625f	/* any part of a pixel: past the tie */
#define ISPA_VIS_SET_SHIFT		18
#define ISPA_VIS_SET_FLAG		BIT(ISPA_VIS_SET_SHIFT)
/* the TSP sizes word: 3 bits a set from set 0 */
#define TSP_SET_BITS			3
#define TSP_SET_MASK			GENMASK(2, 0)
#define   TSP_SET_VAL_NONE		0
#define   TSP_SET_VAL_2			1
#define   TSP_SET_VAL_3			3
#define   TSP_SET_VAL_4			7
/* the MTE word */
#define MTE_CULL_MASK			GENMASK(1, 0)
#define   MTE_CULL_VAL_NONE		0
#define   MTE_CULL_VAL_CW		1
#define   MTE_CULL_VAL_CCW		2
#define MTE_WINDOW_COORDS_SHIFT		16	/* positions as window coordinates, no viewport, no cull */
#define MTE_WINDOW_COORDS_FLAG		BIT(MTE_WINDOW_COORDS_SHIFT)
#define WCLAMP_DEFAULT_RAW		0x3727c5acu	/* every draw's: about 1e-5 */

/* the region headers, as the 3D walks them (sgx544_words.h SGX544_RGN_*) */
#define RGN_ENTRY_BYTES			12
#define RGN_W1_BYTE			4	/* word 1: the tile's control stream, from the request base */
/* a tile's control stream: its end, and the word of one nothing has written */
#define STREAM_RAW_TERMINATE		0xc0000000u
#define STREAM_UNWRITTEN_RAW		0
/*
 * The streams the TA lays out. C (2026-12-15, A31, a scene of 2 x 2 tiles): after the draw
 * kick (state, draw, terminate) each used tile's word 1 holds its stream's offset from the PB
 * base (0x0c90), 0x1000, 0x1040, 0x1080, 0x10c0 in region-array order: a 64-byte block a
 * tile, from block 0x40. ASSUMPTION: the first block is always 0x40 (on the tablet the free
 * list gave the PB's pages 0 and 1, the objects and the streams), and a second core's array
 * takes the blocks after the first core's. model: they are written at the terminate.
 */
#define STREAM_FIRST_OFF_BYTES		0x1000
#define STREAM_BLOCK_BYTES		0x40
#define RGN_W0_OUTSIDE_SHIFT		9
#define RGN_W0_OUTSIDE_FLAG		BIT(RGN_W0_OUTSIDE_SHIFT)
#define RGN_W0_FIRST_SHIFT		26
#define RGN_W0_FIRST_FLAG		BIT(RGN_W0_FIRST_SHIFT)
#define RGN_W0_B28_SHIFT		28
#define RGN_W0_B28_FLAG			BIT(RGN_W0_B28_SHIFT)
#define RGN_W0_B31_SHIFT		31
#define RGN_W0_B31_FLAG			BIT(RGN_W0_B31_SHIFT)
#define MT_GRID_SMALL			2
#define MT_GRID_LARGE			4
#define MT_GRID_LARGE_MIN_TILES		300
#define MT_SIDE_ALIGN			4
#define TILE_SPLIT_4X			2
#define SAMPLE_POS_1X_RAW		0x88u	/* pvrsgx_transfer.h PVRSGX_SGX544_SAMPLE_POS_1X_VAL */

#define TASK_BUDGET			100000
#define CLIP_VERTS_MAX			8
#define SET_DWORDS			(SGXEMU_TA_SETS_MAX * SGXEMU_TA_SET_COMPS)

/* the TA's state, as the blocks so far left it */
struct ta_state {
	uint32_t ispa[2], ispb[2], ispc[2];
	uint32_t pds[BLK_PDS_WORDS];
	float vp[BLK_VIEWPORT_WORDS];
	uint32_t outsel, wclamp, mte, tsp, tsp2;
	bool two_faced;
};

/* a vertex as the vertex task handed it on */
struct ta_vertex {
	float clip[POSITION_DWORDS];
	float set[SET_DWORDS];
	float size;				/* a point's: the last output dword */
};

struct sgxemu_ta_task {
	bool state;				/* a state task: o0 up is the block */
	bool emitted;
	struct ta_vertex *v;			/* a vertex task: its outputs */
};

#define TA_GROUP_VERTICES	4u

struct sgxemu_ta {
	struct ta_state st;
	struct sgxemu_ta_scene scene;
	unsigned int out_dwords;		/* the output select's dwords */
	/* the vertices that run together, as they come in a draw (model: a vertex met again after
	 * its group is over runs alone; the hardware keeps it) */
	uint32_t group[TA_GROUP_VERTICES];
	unsigned int n_group;
	struct sgxemu_lead lead;
};

static float f32(uint32_t u)
{
	float f;

	memcpy(&f, &u, sizeof(f));
	return f;
}

static struct sgxemu_ta *ta_get(struct sgxemu *e)
{
	if (!e->ta) {
		e->ta = calloc(1, sizeof(*e->ta));
		if (e->ta)
			e->ta->st.wclamp = WCLAMP_DEFAULT_RAW;
	}
	return e->ta;
}

void sgxemu_ta_free(struct sgxemu *e)
{
	if (!e->ta)
		return;
	free(e->ta->scene.prim);
	free(e->ta->scene.pool);
	free(e->ta);
	e->ta = NULL;
}

void sgxemu_ta_drawn(struct sgxemu *e)
{
	if (e->ta)
		e->ta->scene.drawn = true;
}

const struct sgxemu_ta_scene *sgxemu_ta_scene(const struct sgxemu *e)
{
	return e->ta ? &e->ta->scene : NULL;
}

void sgxemu_ta_kick(struct sgxemu *e, unsigned int core)
{
	e->kick_ta |= BIT(core);
}

bool sgxemu_ta_pending(const struct sgxemu *e)
{
	return e->kick_ta != 0;
}

static bool rd32(struct sgxemu *e, uint32_t va, uint32_t *v)
{
	uint8_t b[4];

	if (sgxemu_mmu_read(e, 0, SGXEMU_REQ_TA, SGX544_BIF_REQ_ISP_SHIFT, va, b, sizeof(b)))
		return false;
	*v = (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
	return true;
}

static bool wr32(struct sgxemu *e, uint32_t va, uint32_t v)
{
	return !sgxemu_mmu_write(e, 0, SGXEMU_REQ_TA, SGX544_BIF_REQ_ISP_SHIFT, va, &v, sizeof(v));
}

/* ---- the state block ---------------------------------------------------- */

static void block(struct sgxemu_ta *ta, const uint32_t *o, unsigned int n)
{
	struct ta_state *s = &ta->st;
	uint32_t hdr = o[0];
	unsigned int k = 1;

#define TAKE() (k < n ? o[k++] : 0)
	if (hdr & BLK_HDR_ISPA_FLAG)
		s->ispa[0] = TAKE();
	if (hdr & BLK_HDR_ISPB_FLAG)
		s->ispb[0] = TAKE();
	if (hdr & BLK_HDR_ISPC_FLAG)
		s->ispc[0] = TAKE();
	/* the second face's groups stay with the first's: a block without ISP words (the driver's
	 * PDS-only block for a draw whose ISP state is the last one's) keeps them both (hardware, A31,
	 * 2026-12-28: a two-sided stencil draw after an off-screen one with the same ISP words,
	 * pipeline.monolithic.extended_dynamic_state.*.stencil_state_extra_pipeline_face_front_*,
	 * applies its front face's stencil op) */
	if (hdr & BLK_HDR_ISPA_FLAG)
		s->two_faced = hdr & BLK_HDR_ISPA2_FLAG;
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
			(void)TAKE();	/* model: the 3D clips to the target; the region clip is not used */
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
	ta->out_dwords = FIELD_GET(OUTSEL_DWORDS_MASK, s->outsel);
	if (!ta->out_dwords)
		ta->out_dwords = OUTSEL_DWORDS_DEFAULT;
}

bool sgxemu_ta_emit(struct sgxemu *e, struct sgxemu_task *t)
{
	struct sgxemu_ta_task *tt = t->ta;
	struct sgxemu_ta *ta = e->ta;

	if (!tt || !ta)
		return false;
	tt->emitted = true;
	if (tt->state) {
		block(ta, t->o, SGXEMU_USSE_OUTPUTS);
		return true;
	}
	/* model: the f12 form hands on o0 up, whatever its source operand */
	for (unsigned int i = 0; i < POSITION_DWORDS; i++)
		tt->v->clip[i] = f32(t->o[i]);
	memset(tt->v->set, 0, sizeof(tt->v->set));
	for (unsigned int i = POSITION_DWORDS; i < ta->out_dwords && i < SGXEMU_USSE_OUTPUTS &&
					       i - POSITION_DWORDS < SET_DWORDS; i++)
		tt->v->set[i - POSITION_DWORDS] = f32(t->o[i]);
	tt->v->size = ta->out_dwords > POSITION_DWORDS && ta->out_dwords <= SGXEMU_USSE_OUTPUTS ?
			      f32(t->o[ta->out_dwords - 1]) : 0.0f;
	return true;
}

/* ---- running the TA's programs ------------------------------------------- */

/* A PDS program of the TA, then its task (unless @pds_only); false on a failure. */
static bool program(struct sgxemu *e, uint32_t addr, unsigned int data_words, uint32_t in0,
		    struct sgxemu_ta_task *tt, bool pds_only, struct sgxemu_pds_out *out,
		    struct sgxemu_lead *lead, bool leads)
{
	const uint32_t in[2] = { in0, 0 };
	struct sgxemu_task t;

	if (sgxemu_pds544_run(e, 0, addr, (int)data_words, in, SGXEMU_PDS_COND_PE_A_FLAG,
			      SGXEMU_PDS544_VERTEX, out))
		return false;
	if (pds_only || !out->launched)
		return true;
	memset(&t, 0, sizeof(t));
	t.core = 0;
	t.ta = tt;
	t.lead = lead;
	t.leads = leads;
	t.pc = sgxemu_pds544_doutu_pc(e, 0, out->doutu[0], true);
	t.code_base = sgxemu_pds544_doutu_base(e, 0, out->doutu[0]);
	memcpy(t.pa, out->pa, sizeof(t.pa));
	e->stats.vertex_tasks++;
	if (!sgxemu_usse_run(e, &t, TASK_BUDGET) || t.failed)
		return false;
	sgxemu_time_ta_task(e, &t);
	if (!tt->emitted) {
		sgxemu_fail(e, "TA: a task ended without its emit.t1");
		return false;
	}
	return true;
}

/* @index's place in the group it runs in, or TA_GROUP_VERTICES: alone */
static unsigned int group_place(struct sgxemu_ta *ta, uint32_t index, uint32_t newest, bool any)
{
	for (unsigned int k = 0; k < ta->n_group; k++)
		if (ta->group[k] == index)
			return k;
	if (any && index <= newest)
		return TA_GROUP_VERTICES;
	if (ta->n_group == TA_GROUP_VERTICES)
		ta->n_group = 0;
	if (!ta->n_group)
		ta->lead.n = 0;
	ta->group[ta->n_group] = index;
	return ta->n_group++;
}

/* ---- triangles ----------------------------------------------------------- */

static float lerp(float a, float b, float t)
{
	return a + (b - a) * t;
}

static void vlerp(const struct ta_vertex *a, const struct ta_vertex *b, float t, struct ta_vertex *o)
{
	for (unsigned int i = 0; i < POSITION_DWORDS; i++)
		o->clip[i] = lerp(a->clip[i], b->clip[i], t);
	for (unsigned int i = 0; i < SET_DWORDS; i++)
		o->set[i] = lerp(a->set[i], b->set[i], t);
}

/* the polygon @p (@n vertices) clipped to d(v) >= 0, into @q; its new count */
static unsigned int clip_plane(const struct ta_vertex *p, unsigned int n, struct ta_vertex *q,
			       float (*d)(const struct ta_vertex *, float), float k)
{
	unsigned int m = 0;

	for (unsigned int i = 0; i < n; i++) {
		const struct ta_vertex *a = &p[i], *b = &p[(i + 1) % n];
		float da = d(a, k), db = d(b, k);

		if (da >= 0.0f && m < CLIP_VERTS_MAX)
			q[m++] = *a;
		/* the new vertex is taken from the inside end to the outside one, so the
		 * two triangles that share an edge get the same point (no crack) */
		if ((da >= 0.0f) != (db >= 0.0f) && m < CLIP_VERTS_MAX) {
			if (da >= 0.0f)
				vlerp(a, b, da / (da - db), &q[m++]);
			else
				vlerp(b, a, db / (db - da), &q[m++]);
		}
	}
	return m;
}

static float d_wclamp(const struct ta_vertex *v, float k) { return v->clip[3] - k; }
static float d_near(const struct ta_vertex *v, float k) { (void)k; return v->clip[2] + v->clip[3]; }
static float d_far(const struct ta_vertex *v, float k) { (void)k; return v->clip[3] - v->clip[2]; }

static bool scene_room(struct sgxemu *e, struct sgxemu_ta_scene *s, size_t floats)
{
	if (s->n >= SGXEMU_TA_PRIMS_MAX) {
		sgxemu_fail(e, "TA: more than %u triangles in a scene", SGXEMU_TA_PRIMS_MAX);
		return false;
	}
	if (s->n == s->cap) {
		size_t cap = s->cap ? 2 * s->cap : 1024;
		void *p = realloc(s->prim, cap * sizeof(*s->prim));

		if (!p)
			return false;
		s->prim = p;
		s->cap = cap;
	}
	if (s->npool + floats > s->cappool) {
		size_t cap = s->cappool ? 2 * s->cappool : 65536;
		void *p;

		while (cap < s->npool + floats)
			cap *= 2;
		p = realloc(s->pool, cap * sizeof(*s->pool));
		if (!p)
			return false;
		s->pool = p;
		s->cappool = cap;
	}
	return true;
}

/*
 * The TA's window range ends at 3072 pixels on each axis (its vertices are 16ths of a pixel biased by
 * 1024 pixels, in 16 bits): it clips there, and no pixel past it is drawn (O, the A31 2026-12-28:
 * targets 3104 and 4096 wide or high lose every pixel from 3072; sgx544-a31.md, "Render targets past
 * 2048"). Modeled as the tiles binned: the clip's edge falls on a tile's.
 */
#define TA_WINDOW_END_PX		3072
#define TA_WINDOW_END_TILES		(TA_WINDOW_END_PX / SGXEMU_TILE_PX)

/* the screen tiles @p touches, or false if it is off the screen */
static bool bin(struct sgxemu_ta_prim *p, unsigned int tiles_x, unsigned int tiles_y)
{
	float x0 = p->v[0].x, x1 = x0, y0 = p->v[0].y, y1 = y0;

	if (tiles_x > TA_WINDOW_END_TILES)
		tiles_x = TA_WINDOW_END_TILES;
	if (tiles_y > TA_WINDOW_END_TILES)
		tiles_y = TA_WINDOW_END_TILES;
	for (unsigned int k = 1; k < SGXEMU_TA_VERTICES; k++) {
		x0 = p->v[k].x < x0 ? p->v[k].x : x0;
		x1 = p->v[k].x > x1 ? p->v[k].x : x1;
		y0 = p->v[k].y < y0 ? p->v[k].y : y0;
		y1 = p->v[k].y > y1 ? p->v[k].y : y1;
	}
	if (x1 < 0.0f || y1 < 0.0f || x0 >= (float)(tiles_x * SGXEMU_TILE_PX) ||
	    y0 >= (float)(tiles_y * SGXEMU_TILE_PX))
		return false;
	p->tx0 = x0 <= 0.0f ? 0 : (unsigned int)x0 / SGXEMU_TILE_PX;
	p->ty0 = y0 <= 0.0f ? 0 : (unsigned int)y0 / SGXEMU_TILE_PX;
	p->tx1 = (unsigned int)x1 / SGXEMU_TILE_PX;
	p->ty1 = (unsigned int)y1 / SGXEMU_TILE_PX;
	if (p->tx1 >= tiles_x)
		p->tx1 = tiles_x - 1;
	if (p->ty1 >= tiles_y)
		p->ty1 = tiles_y - 1;
	return true;
}

/* the set sizes word to each set's components */
static unsigned int sets_of(uint32_t tsp, uint8_t comps[SGXEMU_TA_SETS_MAX])
{
	unsigned int n = 0;

	for (unsigned int i = 0; i < SGXEMU_TA_SETS_MAX; i++) {
		switch ((tsp >> (TSP_SET_BITS * i)) & TSP_SET_MASK) {
		case TSP_SET_VAL_NONE: comps[i] = 0; continue;
		case TSP_SET_VAL_2: comps[i] = 2; break;
		case TSP_SET_VAL_3: comps[i] = 3; break;
		default: comps[i] = SGXEMU_TA_SET_COMPS; break;	/* model: 7, and the rest */
		}
		n = i + 1;
	}
	return n;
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

/* The polygon @a (window positions @w, @n vertices) as a fan of triangles in the scene; @point:
 * the four corners of a point (sgxemu_ta_prim.point). */
static bool fan(struct sgxemu *e, struct sgxemu_ta *ta, const struct ta_vertex *a,
		const struct sgxemu_ta_vtx *w, unsigned int n, bool back, bool point,
		unsigned int tiles_x, unsigned int tiles_y)
{
	struct ta_state *s = &ta->st;
	uint8_t comps[SGXEMU_TA_SETS_MAX];
	unsigned int nsets = sets_of(s->tsp, comps);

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
		p->point = point;
		/* the second face's words for the triangles wound counter-clockwise in memory,
		 * as the tablet's results through our driver settle it for the SGX544
		 * (docs/porting/sgx544-emulator.md, "The facing sense"); STATE.md's SGX545
		 * capture reads the other way, as it does for g16 (usse2.c) */
		face = s->two_faced && !p->back ? 1 : 0;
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
				for (unsigned int c = 0; c < SGXEMU_TA_SET_COMPS; c++) {
					float val = c < comps[si] && at + c < SET_DWORDS ? v->set[at + c] :
						    (c == SGXEMU_TA_SET_COMPS - 1 ? 1.0f : 0.0f);

					sc->pool[sc->npool + ((size_t)j * nsets + si) * SGXEMU_TA_SET_COMPS + c] = val;
				}
				at += comps[si];
			}
		}
		if (!bin(p, tiles_x, tiles_y))
			continue;
		sc->npool += floats;
		sc->n++;
		e->stats.ta_triangles++;
		sgxemu_time_ta_triangle(e, (p->tx1 - p->tx0 + 1) * (p->ty1 - p->ty0 + 1));
	}
	return true;
}

static bool triangle(struct sgxemu *e, struct sgxemu_ta *ta, const struct ta_vertex *in[3],
		     unsigned int tiles_x, unsigned int tiles_y)
{
	struct ta_state *s = &ta->st;
	struct ta_vertex a[CLIP_VERTS_MAX], b[CLIP_VERTS_MAX];
	struct sgxemu_ta_vtx w[CLIP_VERTS_MAX];
	bool window = s->mte & MTE_WINDOW_COORDS_FLAG;
	unsigned int n = SGXEMU_TA_VERTICES, cull = FIELD_GET(MTE_CULL_MASK, s->mte);
	float area;

	for (unsigned int k = 0; k < n; k++)
		a[k] = *in[k];
	if (!window) {
		n = clip_plane(a, n, b, d_wclamp, f32(s->wclamp));
		n = clip_plane(b, n, a, d_near, 0.0f);
		n = clip_plane(a, n, b, d_far, 0.0f);
		memcpy(a, b, n * sizeof(a[0]));
	}
	if (n < SGXEMU_TA_VERTICES)
		return true;
	for (unsigned int k = 0; k < n; k++)
		w[k] = project(s, &a[k]);
	/* the winding in memory (y down): positive area is clockwise there */
	area = (w[1].x - w[0].x) * (w[2].y - w[0].y) - (w[2].x - w[0].x) * (w[1].y - w[0].y);
	if (area == 0.0f)
		return true;
	if (!window && ((cull == MTE_CULL_VAL_CW && area > 0.0f) ||
			(cull == MTE_CULL_VAL_CCW && area < 0.0f)))
		return true;
	return fan(e, ta, a, w, n, area > 0.0f, false, tiles_x, tiles_y);
}

/*
 * A line (sgx544-a31.md "Points and lines": 1-px lines, exact on the hardware). model: the
 * segment clipped to the w, near and far planes, then GL's 1-px wide parallelogram: across
 * the minor axis, half a pixel either side; each end's sets at its two corners. Lines are
 * front-facing and not culled.
 */
static bool line(struct sgxemu *e, struct sgxemu_ta *ta, const struct ta_vertex *in[2],
		 unsigned int tiles_x, unsigned int tiles_y)
{
	struct ta_state *s = &ta->st;
	struct ta_vertex a[LINE_ENDS] = { *in[0], *in[1] }, q[QUAD_CORNERS];
	struct sgxemu_ta_vtx w[QUAD_CORNERS], p0, p1;
	float (*const planes[])(const struct ta_vertex *, float) = { d_wclamp, d_near, d_far };

	if (!(s->mte & MTE_WINDOW_COORDS_FLAG))
		for (unsigned int i = 0; i < sizeof(planes) / sizeof(planes[0]); i++) {
			float k = planes[i] == d_wclamp ? f32(s->wclamp) : 0.0f;
			float d0 = planes[i](&a[0], k), d1 = planes[i](&a[1], k);
			struct ta_vertex m;

			if (d0 < 0.0f && d1 < 0.0f)
				return true;
			if ((d0 < 0.0f) == (d1 < 0.0f))
				continue;
			vlerp(&a[0], &a[1], d0 / (d0 - d1), &m);
			a[d0 < 0.0f ? 0 : 1] = m;
		}
	p0 = project(s, &a[0]);
	p1 = project(s, &a[1]);
	{
		bool xmajor = fabsf(p1.x - p0.x) >= fabsf(p1.y - p0.y);
		float half = LINE_HALF_WIDTH *
			     (float)(FIELD_GET(ISPA_LINE_SIZE_MASK, s->ispa[0]) + ISPA_LINE_SIZE_BIAS);
		float hx = xmajor ? 0.0f : half, hy = xmajor ? half : 0.0f;

		w[0] = p0, w[1] = p1, w[2] = p1, w[3] = p0;
		w[0].x -= hx, w[0].y -= hy;
		w[1].x -= hx, w[1].y -= hy;
		w[2].x += hx, w[2].y += hy;
		w[3].x += hx, w[3].y += hy;
		q[0] = a[0], q[1] = a[1], q[2] = a[1], q[3] = a[0];
	}
	return fan(e, ta, q, w, QUAD_CORNERS, false, false, tiles_x, tiles_y);
}

/*
 * A point (the same section): the square [c - S/2, c + S/2), S the vertex program's last
 * output dword (output select b8). model: a point outside the w, near or far planes is
 * dropped whole; its sets are flat over the square, each the vertex's value exactly, an infinity
 * too (sgx544_3d.c interp).
 */
static bool point(struct sgxemu *e, struct sgxemu_ta *ta, const struct ta_vertex *in,
		  float size, unsigned int tiles_x, unsigned int tiles_y)
{
	struct ta_state *s = &ta->st;
	struct ta_vertex q[QUAD_CORNERS];
	struct sgxemu_ta_vtx w[QUAD_CORNERS], c;
	float h;

	if (!(s->mte & MTE_WINDOW_COORDS_FLAG) &&
	    (d_wclamp(in, f32(s->wclamp)) < 0.0f || d_near(in, 0.0f) < 0.0f || d_far(in, 0.0f) < 0.0f))
		return true;
	if (!(size > 0.0f))
		return true;
	c = project(s, in);
	/*
	 * tablet: ISP A b18 (an occlusion query's draw has it) moves a 1-px point whose position is
	 * exactly a pixel's corner from the pixel left of and above it to the one right of and below
	 * it. Other sizes and a tie on one axis alone are not measured, and stay as they are.
	 */
	if ((s->ispa[0] & ISPA_VIS_SET_FLAG) && size == 1.0f && c.x == floorf(c.x) && c.y == floorf(c.y)) {
		c.x += POINT_VIS_SET_NUDGE;
		c.y += POINT_VIS_SET_NUDGE;
	}
	h = size * POINT_HALF;
	for (unsigned int k = 0; k < QUAD_CORNERS; k++) {
		w[k] = c;
		w[k].x += (k == 1 || k == 2) ? h : -h;
		w[k].y += (k >= 2) ? h : -h;
		q[k] = *in;
	}
	return fan(e, ta, q, w, QUAD_CORNERS, false, true, tiles_x, tiles_y);
}

/* ---- the VDM stream ------------------------------------------------------ */

static bool draw(struct sgxemu *e, struct sgxemu_ta *ta, const uint32_t w[VDM_DRAW_WORDS],
		 unsigned int tiles_x, unsigned int tiles_y)
{
	unsigned int count = FIELD_GET(VDM_DRAW_W0_COUNT_MASK, w[0]);
	unsigned int prim = FIELD_GET(VDM_DRAW_W0_PRIM_MASK, w[0]);
	bool idx32 = w[VDM_DRAW_W2] & VDM_DRAW_W2_INDEX32_FLAG;
	uint32_t pds = FIELD_GET(VDM_PDS_ADDR_MASK, w[VDM_DRAW_W4]) * VDM_PDS_ADDR_UNIT_BYTES;
	unsigned int data = FIELD_GET(VDM_DRAW_INFO_ROWS_MASK, w[VDM_DRAW_W5]) * VDM_DRAW_ROW_DWORDS;
	struct ta_vertex v[SGXEMU_TA_VERTICES];

	unsigned int per = prim == VDM_DRAW_PRIM_VAL_LINES ? LINE_ENDS :
			   prim == VDM_DRAW_PRIM_VAL_POINTS ? 1 : SGXEMU_TA_VERTICES;
	bool psize = ta->st.outsel & OUTSEL_PSIZE_FLAG;

	if (prim != VDM_DRAW_PRIM_VAL_TRIANGLES && prim != VDM_DRAW_PRIM_VAL_LINES &&
	    prim != VDM_DRAW_PRIM_VAL_POINTS) {
		sgxemu_fail(e, "TA: VDM primitive %u is not known", prim);
		return true;
	}
	/* a point's size is its last output dword; only a point draw has one (hardware) */
	if (psize != (prim == VDM_DRAW_PRIM_VAL_POINTS)) {
		sgxemu_fail(e, "TA: output select 0x%08x with VDM primitive %u is not modeled",
			    ta->st.outsel, prim);
		return true;
	}
	if (psize && (ta->out_dwords <= POSITION_DWORDS || ta->out_dwords > SGXEMU_USSE_OUTPUTS)) {
		sgxemu_fail(e, "TA: a point size outside the %u output dwords", ta->out_dwords);
		return true;
	}
	uint32_t newest = 0;
	bool any = false;

	ta->n_group = 0;
	for (unsigned int i = 0; i + per <= count; i += per) {
		const struct ta_vertex *pv[SGXEMU_TA_VERTICES] = { &v[0], &v[1], &v[2] };

		for (unsigned int k = 0; k < per; k++) {
			uint32_t at = w[VDM_DRAW_W1_INDEX_ADDR] + (i + k) * (idx32 ? INDEX32_BYTES : INDEX16_BYTES);
			uint32_t index = 0;
			uint8_t b[INDEX32_BYTES] = { 0 };
			struct sgxemu_ta_task tt = { .v = &v[k] };
			struct sgxemu_pds_out out;

			if (sgxemu_mmu_read(e, 0, SGXEMU_REQ_TA, SGX544_BIF_REQ_PDS_SHIFT, at, b,
					    idx32 ? INDEX32_BYTES : INDEX16_BYTES)) {
				sgxemu_fail(e, "TA: the index list at 0x%08x faulted", at);
				return false;
			}
			index = idx32 ? (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 |
						(uint32_t)b[3] << 24 :
					(uint32_t)b[0] | (uint32_t)b[1] << 8;
			unsigned int place = group_place(ta, index, newest, any);

			newest = any && newest > index ? newest : index;
			any = true;
			if (!program(e, pds, data, index, &tt, false, &out,
				     place < TA_GROUP_VERTICES ? &ta->lead : NULL, !place))
				return false;
		}
		if (prim == VDM_DRAW_PRIM_VAL_POINTS) {
			if (!point(e, ta, &v[0], v[0].size, tiles_x, tiles_y))
				return false;
		} else if (prim == VDM_DRAW_PRIM_VAL_LINES) {
			if (!line(e, ta, pv, tiles_x, tiles_y))
				return false;
		} else if (!triangle(e, ta, pv, tiles_x, tiles_y)) {
			return false;
		}
	}
	return true;
}

static uint32_t mt_side(uint32_t tiles, uint32_t grid)
{
	uint32_t m = (tiles + grid - 1) / grid;

	return (m + MT_SIDE_ALIGN - 1) / MT_SIDE_ALIGN * MT_SIDE_ALIGN;
}

/*
 * One core's region headers: their first and last marks, and for each inside tile a stream
 * from @next (its offset into word 1, the next block taken). On the hardware the TA writes
 * the streams of a TA scene; our driver's kernel path leaves them to it, zeroed. model: the
 * triangles stay in the model's scene (the 3D draws them from there), so the TA writes only
 * the streams' ends, and leaves a stream the host wrote (word 1 at a readable, nonzero first
 * word) as it is, word 1 included.
 */
static void mark_regions(struct sgxemu *e, uint32_t rgn, uint32_t entries, uint32_t *next)
{
	uint32_t req = e->core[0].w[SGX_CR_BIF_TA_REQ_BASE / 4];
	uint32_t w0 = 0, w1 = 0, first = 0, last = 0, head = 0;
	int lastin = -1;

	for (uint32_t i = 0; rgn && i < entries; i++) {
		if (!rd32(e, rgn + i * RGN_ENTRY_BYTES, &w0) ||
		    !rd32(e, rgn + i * RGN_ENTRY_BYTES + RGN_W1_BYTE, &w1))
			break;
		if (!i)
			first = w0;
		if (!(w0 & RGN_W0_OUTSIDE_FLAG)) {
			lastin = (int)i;
			last = w0;
			if (rd32(e, req + w1, &head) && head != STREAM_UNWRITTEN_RAW)
				continue;
			w1 = *next;
			*next += STREAM_BLOCK_BYTES;
			if (!wr32(e, rgn + i * RGN_ENTRY_BYTES + RGN_W1_BYTE, w1) ||
			    !wr32(e, req + w1, STREAM_RAW_TERMINATE))
				sgxemu_logf(e, SGXEMU_TRACE_TASKS_FLAG,
					    "TA: region %u's stream at 0x%08x not written", i, req + w1);
		}
	}
	if (lastin >= 0) {
		wr32(e, rgn, first | RGN_W0_FIRST_FLAG);
		if (lastin == 0)
			last = first | RGN_W0_FIRST_FLAG;
		wr32(e, rgn + (uint32_t)lastin * RGN_ENTRY_BYTES, last | RGN_W0_B31_FLAG | RGN_W0_B28_FLAG);
	}
}

/*
 * The scene ends: the region headers' first and last marks (the TA writes them, the blit's
 * arr=1). On the MP2 each core marks its own array at its own 0x021c (sgx544-a31.md, the
 * twenty-seventh round); a core whose 0x021c is core 0's is marked once.
 */
static void terminate(struct sgxemu *e, struct sgxemu_ta *ta, unsigned int tiles_x,
		      unsigned int tiles_y)
{
	const struct sgxemu_bank *b = &e->core[0];
	uint32_t split = b->w[SGX544_CR_TA_SAMPLES / 4] && b->w[SGX544_CR_TA_SAMPLES / 4] != SAMPLE_POS_1X_RAW ?
				 TILE_SPLIT_4X : 1;
	uint32_t grid = tiles_x * tiles_y >= MT_GRID_LARGE_MIN_TILES ? MT_GRID_LARGE : MT_GRID_SMALL;
	uint32_t entries = grid * mt_side(tiles_x * split, grid) * grid * mt_side(tiles_y * split, grid);
	uint32_t next = STREAM_FIRST_OFF_BYTES;

	ta->scene.closed = true;
	/* the cores MASTER_CORE enables: a core left off has no array */
	for (unsigned int c = 0; c < e->cores_on; c++) {
		uint32_t rgn = e->core[c].w[SGX544_CR_TA_RGN / 4];
		bool seen = false;

		for (unsigned int k = 0; k < c; k++)
			seen |= e->core[k].w[SGX544_CR_TA_RGN / 4] == rgn;
		if (!seen) {
			mark_regions(e, rgn, entries, &next);
			sgxemu_time_ta_regions(e, entries);
		}
	}
}

static void kick(struct sgxemu *e, struct sgxemu_ta *ta)
{
	const struct sgxemu_bank *b = &e->core[0];
	uint32_t va = b->w[SGX544_CR_TA_VDM / 4];
	uint32_t lt = b->w[SGX544_CR_TA_LAST_TILE / 4];
	unsigned int tiles_x = FIELD_GET(SGX544_TA_LAST_TILE_X_MASK, lt) + 1;
	unsigned int tiles_y = FIELD_GET(SGX544_TA_LAST_TILE_Y_MASK, lt) + 1;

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
		struct sgxemu_pds_out out;

		if (!rd32(e, va, &w[0])) {
			sgxemu_fail(e, "TA: the VDM stream at 0x%08x faulted", va);
			return;
		}
		switch (FIELD_GET(VDM_TYPE_MASK, w[0])) {
		case VDM_TYPE_VAL_END:
			return;
		case VDM_TYPE_VAL_STATE:
		case VDM_TYPE_VAL_TERMINATE: {
			struct sgxemu_ta_task tt = { .state = true };
			unsigned int index;
			bool term = FIELD_GET(VDM_TYPE_MASK, w[0]) == VDM_TYPE_VAL_TERMINATE;

			if (!rd32(e, va + 4, &w[1]))
				return;
			index = FIELD_GET(VDM_STATE_INDEX_MASK, w[1]);
			if (!program(e, FIELD_GET(VDM_PDS_ADDR_MASK, w[0]) * VDM_PDS_ADDR_UNIT_BYTES,
				     FIELD_GET(VDM_STATE_ROWS_MASK, w[1]) * VDM_STATE_ROW_DWORDS, 0, &tt,
				     term || index != VDM_STATE_INDEX_VAL_BLOCK, &out, NULL, false))
				return;
			if (term)
				terminate(e, ta, tiles_x, tiles_y);
			va += VDM_ENTRY_WORDS * 4;
			n += VDM_ENTRY_WORDS;
			break;
		}
		case VDM_TYPE_VAL_DRAW:
			for (unsigned int i = 1; i < VDM_DRAW_WORDS; i++)
				if (!rd32(e, va + 4 * i, &w[i]))
					return;
			if (!draw(e, ta, w, tiles_x, tiles_y))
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

void sgxemu_ta_run(struct sgxemu *e)
{
	struct sgxemu_ta *ta = ta_get(e);
	uint32_t kicked = e->kick_ta;

	e->kick_ta = 0;
	if (!ta) {
		sgxemu_fail(e, "TA: out of memory");
		return;
	}
	/*
	 * model: one pass for the kick, whichever banks it was written to; every kicked core
	 * reports its end (our kernel's per-core scene kicks each core and waits for each one's
	 * TA_FINISHED, and gets them on the hardware), and each marks its own region headers
	 */
	if (kicked) {
		e->stats.ta_kicks++;
		sgxemu_time_ta_kick(e);
		kick(e, ta);
		for (unsigned int c = 0; c < e->p->cores; c++)
			if (kicked & BIT(c))
				sgxemu_raise(e, c, SGX_CR_EVENT_STATUS, SGX544_EVENT_STATUS_TA_FINISHED_FLAG);
	}
}

/*
 * ---- The region-header clear (0x0380) ------------------------------------------------------
 *
 * Hardware (sgx544-a31.md "The region-header clear"): 0x0380 = 1 writes the array at the
 * core's 0x021c for the grid the tiling registers give, macrotile by macrotile (0x0214 entries
 * apart), each macrotile's entries row by row: word 0 the tile's place and marks, word 2 zero,
 * word 1 left as it was. It is done within a millisecond, reads back 0 and raises EVENT_STATUS2
 * b5. model: at once; the 4 x 4 grid (not tried) is left as it was, and 4x isn't modeled.
 */
#define CLEAR_MT_X			0x0208
#define CLEAR_MT_Y			0x020c
#define CLEAR_MT_SIDE_MASK		GENMASK(30, 22)	/* the first macrotile's side, in tiles */
#define CLEAR_MT_GRID_LARGE_SHIFT	31		/* 0x0208's: the 4 x 4 grid */
#define CLEAR_MT_GRID_LARGE_FLAG	BIT(CLEAR_MT_GRID_LARGE_SHIFT)
#define CLEAR_MT_STRIDE			0x0214		/* a macrotile's entries apart */
#define CLEAR_RGN_W0_Y_MASK		GENMASK(7, 0)	/* 16-pixel units */
#define CLEAR_RGN_W0_X_MASK		GENMASK(23, 16)
#define CLEAR_RGN_W0_MT_MASK		GENMASK(15, 12)
#define CLEAR_RGN_W0_INSIDE_SHIFT	10		/* a tile inside the last tile's bound */
#define CLEAR_RGN_W0_INSIDE_FLAG	BIT(CLEAR_RGN_W0_INSIDE_SHIFT)
#define CLEAR_RGN_COORD_PER_TILE	2		/* 32-pixel tiles in 16-pixel units */
#define CLEAR_RGN_W2_BYTE		8
#define CLEAR_RGN_W2_RAW		0
#define CLEAR_BLOCK_TILES		4		/* a macrotile's entries in blocks this wide */

/* entry @j of a macrotile of @sx x @sy tiles: its place in the macrotile */
static void clear_place(uint32_t j, uint32_t sx, uint32_t *x, uint32_t *y)
{
	uint32_t per_block = CLEAR_BLOCK_TILES * CLEAR_BLOCK_TILES;
	uint32_t blocks_x = sx / CLEAR_BLOCK_TILES ? sx / CLEAR_BLOCK_TILES : 1;
	uint32_t block = j / per_block, k = j % per_block;

	if (sx < CLEAR_BLOCK_TILES) {
		*x = j % sx;
		*y = j / sx;
		return;
	}
	*x = block % blocks_x * CLEAR_BLOCK_TILES + k % CLEAR_BLOCK_TILES;
	*y = block / blocks_x * CLEAR_BLOCK_TILES + k / CLEAR_BLOCK_TILES;
}

void sgxemu_ta_region_clear(struct sgxemu *e, unsigned int core)
{
	const struct sgxemu_bank *b = &e->core[core];
	uint32_t rgn = b->w[SGX544_CR_TA_RGN / 4], lt = b->w[SGX544_CR_TA_LAST_TILE / 4];
	uint32_t mx = b->w[CLEAR_MT_X / 4], my = b->w[CLEAR_MT_Y / 4];
	uint32_t grid = (mx & CLEAR_MT_GRID_LARGE_FLAG) ? MT_GRID_LARGE : MT_GRID_SMALL;
	uint32_t sx = FIELD_GET(CLEAR_MT_SIDE_MASK, mx), sy = FIELD_GET(CLEAR_MT_SIDE_MASK, my);
	uint32_t stride = b->w[CLEAR_MT_STRIDE / 4] ? b->w[CLEAR_MT_STRIDE / 4] : sx * sy;
	uint32_t last_x = FIELD_GET(SGX544_TA_LAST_TILE_X_MASK, lt);
	uint32_t last_y = FIELD_GET(SGX544_TA_LAST_TILE_Y_MASK, lt);
	int64_t last = -1;
	uint32_t last_w0 = 0;

	if (grid != MT_GRID_SMALL || (b->w[SGX544_CR_TA_SAMPLES / 4] &&
				       b->w[SGX544_CR_TA_SAMPLES / 4] != SAMPLE_POS_1X_RAW)) {
		sgxemu_logf(e, SGXEMU_TRACE_TASKS_FLAG, "region-header clear of a 4 x 4 grid or at 4x: not modeled");
		return;
	}
	for (uint32_t m = 0; sx && sy && m < grid * grid; m++) {
		/* macrotile m: column by column, each top to bottom (sgx544_words.h) */
		uint32_t gx = m / grid, gy = m % grid;
		int64_t mt_last = -1;
		uint32_t mt_last_w0 = 0;
		bool first = true;

		for (uint32_t j = 0; j < sx * sy; j++) {
			uint32_t x, y, w0;
			uint64_t at = rgn + ((uint64_t)m * stride + j) * RGN_ENTRY_BYTES;

			clear_place(j, sx, &x, &y);
			x += gx * sx;
			y += gy * sy;
			w0 = FIELD_PREP(CLEAR_RGN_W0_X_MASK, x * CLEAR_RGN_COORD_PER_TILE) |
			     FIELD_PREP(CLEAR_RGN_W0_Y_MASK, y * CLEAR_RGN_COORD_PER_TILE) |
			     FIELD_PREP(CLEAR_RGN_W0_MT_MASK, m);
			if (x <= last_x && y <= last_y) {
				w0 |= CLEAR_RGN_W0_INSIDE_FLAG;
				if (first)
					w0 |= RGN_W0_FIRST_FLAG;
				first = false;
				mt_last = (int64_t)at;
				mt_last_w0 = w0;
			} else {
				w0 |= RGN_W0_OUTSIDE_FLAG;
			}
			if (!wr32(e, (uint32_t)at, w0) ||
			    !wr32(e, (uint32_t)at + CLEAR_RGN_W2_BYTE, CLEAR_RGN_W2_RAW)) {
				sgxemu_fail(e, "region-header clear: write at 0x%08x faulted", (uint32_t)at);
				return;
			}
		}
		/* a macrotile's last tile inside: b28; the array's: b28 and b31 */
		if (mt_last >= 0) {
			wr32(e, (uint32_t)mt_last, mt_last_w0 | RGN_W0_B28_FLAG);
			last = mt_last;
			last_w0 = mt_last_w0 | RGN_W0_B28_FLAG;
		}
	}
	if (last >= 0)
		wr32(e, (uint32_t)last, last_w0 | RGN_W0_B31_FLAG);
	sgxemu_logf(e, SGXEMU_TRACE_TASKS_FLAG, "core %u: region headers cleared at 0x%08x", core, rgn);
}
