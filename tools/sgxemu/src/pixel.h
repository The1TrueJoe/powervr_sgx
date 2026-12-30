/* SPDX-License-Identifier: MIT */
/* Copyright © 2026 Andrew Haines */

/*
 * The 3D side shared by the cores' files: what a pixel-side PDS program hands
 * on (pds_sgx544.c), a tile's buffers and the pixel a 3D task runs for
 * (sgx544_3d.c). Another core's 3D (the SGX545's, the SGX530's host-tiled one)
 * fills the same structures from its own files.
 */
#ifndef SGXEMU_PIXEL_H
#define SGXEMU_PIXEL_H

#include "sgxemu_int.h"

#define SGXEMU_TILE_PX			32	/* the SGX544's tiles (sgx544_words.h SGX544_TILE_PX) */
#define SGXEMU_TILE_PIXELS		(SGXEMU_TILE_PX * SGXEMU_TILE_PX)
/* a 4x render's tile: 16 pixels a side, its 2 x 2 samples a pixel 32 a side (sgx544_words.h
 * SGX544_MS_TILE_SPLIT; the region array's tiles at 4x are 16 pixels) */
#define SGXEMU_MS_SPLIT			2
#define SGXEMU_TILE_MS_PX		(SGXEMU_TILE_PX / SGXEMU_MS_SPLIT)
#define SGXEMU_MS_SAMPLES		(SGXEMU_MS_SPLIT * SGXEMU_MS_SPLIT)
#define SGXEMU_PIXEL_OUTPUTS		4	/* output registers kept per pixel (o0-o3) */
#define SGXEMU_PDS_DOUTIS_MAX		16
#define SGXEMU_PDS_DOUTTS_MAX		8
#define SGXEMU_PDS_DOUTT_WORDS		4
#define SGXEMU_PDS_ATTRS		128

/* The hardware's conditions a pixel-event program branches on (BRA cc 3 and 4). */
#define SGXEMU_PDS_COND_PE_A_SHIFT	0
#define SGXEMU_PDS_COND_PE_A_FLAG	BIT(SGXEMU_PDS_COND_PE_A_SHIFT)
#define SGXEMU_PDS_COND_PE_B_SHIFT	1
#define SGXEMU_PDS_COND_PE_B_FLAG	BIT(SGXEMU_PDS_COND_PE_B_SHIFT)

/* What a pixel-side PDS program asked for. */
struct sgxemu_pds_out {
	bool launched;
	uint32_t doutu[3];			/* the task's words 0-2 */
	uint32_t pa[SGXEMU_PDS_ATTRS];		/* DOUTA's primary attributes */
	unsigned int npa;
	struct {
		uint32_t word, next;		/* the DOUTI's data word and the one after it */
		unsigned int regs;		/* its MOVS's b4-5: registers less one */
		unsigned int texel_regs;	/* its MOVS's b6-7: a merged sample's texel registers less one */
	} douti[SGXEMU_PDS_DOUTIS_MAX];
	unsigned int ndouti;
	uint32_t doutt[SGXEMU_PDS_DOUTTS_MAX][SGXEMU_PDS_DOUTT_WORDS];
	unsigned int doutt_ret[SGXEMU_PDS_DOUTTS_MAX];	/* its MOVS's b4-5: the return form */
	unsigned int ndoutt;
};

/* Which side a PDS program runs for. */
enum sgxemu_pds544_side {
	SGXEMU_PDS544_PRIMARY,		/* a pixel primary, the pixel event: DOUTA to the task's pa */
	SGXEMU_PDS544_SECONDARY,	/* a pixel secondary: DOUTA to the core's sa */
	SGXEMU_PDS544_VERTEX,		/* the TA's: DOUTD fetches into the task's pa */
};

/* pds_sgx544.c: run the program at @addr with @data_words of data (-1: pds.c's
 * heuristic), inputs @in, the conditions @conds, for @side. 0, or -1 with the
 * error set. */
int sgxemu_pds544_run(struct sgxemu *e, unsigned int core, uint32_t addr, int data_words,
		      const uint32_t in[2], uint32_t conds, enum sgxemu_pds544_side side,
		      struct sgxemu_pds_out *out);
/* the DOUTU's code address: word 0's base index and offset (a vertex task's field is a bit wider) */
uint32_t sgxemu_pds544_doutu_base(struct sgxemu *e, unsigned int core, uint32_t w0);
uint32_t sgxemu_pds544_doutu_pc(struct sgxemu *e, unsigned int core, uint32_t w0, bool vertex);
/* the temporaries word 0 asks for */
unsigned int sgxemu_pds544_doutu_temps(uint32_t w0);

/*
 * The TA's scene (sgx544_ta.c): the triangles it binned, screen-space, with
 * their state. This is the model's own form of what the TA leaves in the
 * parameter buffer for the 3D; the hardware's form is not needed to draw.
 */
#define SGXEMU_TA_SETS_MAX		16	/* iterated sets an object has (DOUTI b12-15) */
#define SGXEMU_TA_SET_COMPS		4
#define SGXEMU_TA_VERTICES		3
#define SGXEMU_TA_PRIMS_MAX		(1u << 20)	/* a scene's triangles; past it the scene fails */

struct sgxemu_ta_vtx {
	float x, y, z, rhw;			/* window position, depth, 1/w */
};

struct sgxemu_ta_prim {
	uint32_t ispa, ispb, ispc;
	uint32_t pds[3];			/* secondary, pixel control, primary */
	unsigned int nsets;
	uint8_t set_comps[SGXEMU_TA_SETS_MAX];
	struct sgxemu_ta_vtx v[SGXEMU_TA_VERTICES];
	size_t sets;				/* the vertices' sets in the pool: [vertex][set][comp] */
	unsigned int tx0, ty0, tx1, ty1;	/* the tiles its box touches */
	bool back;				/* wound clockwise in memory (y down) */
	bool point;				/* one of a point's two triangles */
};

struct sgxemu_ta_scene {
	struct sgxemu_ta_prim *prim;
	size_t n, cap;
	float *pool;
	size_t npool, cappool;
	bool closed;				/* its terminate ran */
	bool drawn;				/* a render drew it: the next TA kick starts a new scene */
};

/* sgx544_ta.c */
void sgxemu_ta_kick(struct sgxemu *e, unsigned int core);
void sgxemu_ta_region_clear(struct sgxemu *e, unsigned int core);
bool sgxemu_ta_pending(const struct sgxemu *e);
void sgxemu_ta_run(struct sgxemu *e);
const struct sgxemu_ta_scene *sgxemu_ta_scene(const struct sgxemu *e);
void sgxemu_ta_free(struct sgxemu *e);
void sgxemu_ta_drawn(struct sgxemu *e);

/* A tile the 3D is working on. */
struct sgxemu_tile {
	unsigned int core;
	unsigned int x0, y0;			/* its first pixel in the target */
	uint32_t o[SGXEMU_TILE_PIXELS][SGXEMU_PIXEL_OUTPUTS];
	float depth[SGXEMU_TILE_PIXELS];
	uint8_t stencil[SGXEMU_TILE_PIXELS];
	bool visible[SGXEMU_TILE_PIXELS];	/* the ISP's visible bits (pass type 3) */
	/*
	 * A 4x render (SGX544_CR_3D_SAMPLE_POS not the 1x value): the tile is SGXEMU_TILE_MS_PX
	 * pixels a side, and depth, stencil and visible hold its samples as one grid of samples
	 * twice as wide and high (sample (sx, sy) of pixel (px, py) at 2 px + sx, 2 py + sy, as the
	 * ZLS stores them, docs/TEX.md); o is the pixel programs' per pixel, and so each sample's
	 * stored color (o0), averaged by the end-of-tile emit's resolve
	 */
	bool ms;
	unsigned int px;			/* pixels a side: SGXEMU_TILE_PX, or at 4x SGXEMU_TILE_MS_PX */
	uint32_t so[SGXEMU_TILE_PIXELS];
	unsigned int stores;			/* end-of-tile stores made */
	/* the PBE emits of the pixel-event task running (sgx544_3d.c pbe_emit_check()), and
	 * whether the last one so far had r5 b31 */
	unsigned int pbe_emits;
	bool pbe_chained;
	bool render_ended;			/* the end of render's emit ran */
};

/* The pixel a 3D task runs for, or none (a secondary's or the end of tile's). */
struct sgxemu_pixel {
	struct sgxemu_tile *tile;
	int px, py;				/* within the tile; -1 for none */
};

/* sgx544_tex.c: the texture unit. A sample's coordinate, and what it knows of the level:
 * an explicit lod, a bias, or the coordinate's screen-space derivatives. */
#define SGXEMU_TEX_CHANNELS		4
#define SGXEMU_CUBE_DIR_COMPS		3	/* a cube read's direction: x, y, z */
struct sgxemu_tex_coord {
	float u, v;
	float bias;			/* added to the level */
	bool lod_known;			/* lod is the level (an explicit-lod read) */
	float lod;
	bool derivs;			/* d*dx, d*dy hold the derivatives (per pixel) */
	float dudx, dvdx, dudy, dvdy;
	bool cube;			/* a cube read: (u, v, r) is the direction */
	bool vertex;			/* a TA (vertex) task's read: through the TA's directory */
	float r, drdx, drdy;
	/* a cube read's quad: the direction at its first pixel (the upper left in memory), at
	 * the pixel right of it and at the one below it; the level comes from these */
	bool quad_dirs;
	float dir00[SGXEMU_CUBE_DIR_COMPS], dir10[SGXEMU_CUBE_DIR_COMPS], dir01[SGXEMU_CUBE_DIR_COMPS];
};
/* the filtered texel of the texture @words name, its channels 0-1 in the return's byte
 * order; 0, or -1 with the reason in sgxemu_fail */
int sgxemu_tex544_sample(struct sgxemu *e, unsigned int core,
			 const uint32_t words[SGXEMU_PDS_DOUTT_WORDS], const struct sgxemu_tex_coord *tc,
			 float c[SGXEMU_TEX_CHANNELS]);
/* the channels as the packed U8 return: channel k in byte k */
uint32_t sgxemu_tex544_pack_u8(const float c[SGXEMU_TEX_CHANNELS]);
/* a float return's scale: 1 when T3 asks for normalized floats, 255 when not */
float sgxemu_tex544_float_scale(const uint32_t words[SGXEMU_PDS_DOUTT_WORDS]);
bool sgxemu_tex544_normalized(const uint32_t words[SGXEMU_PDS_DOUTT_WORDS]);
/* the return forms a DOUTT's MOVS b4-5 and an smp's h12-15 name: their registers */
#define SGXEMU_TEX_RET_U8_REGS		1	/* packed bytes, channel k in byte k */
#define SGXEMU_TEX_RET_F16_REGS		2	/* channel pairs as halves, the low half first */
#define SGXEMU_TEX_RET_F32_REGS		4	/* one channel a register */
/* the channels into @regs registers at @out in that form (scaled as T3 says) */
void sgxemu_tex544_put(const uint32_t words[SGXEMU_PDS_DOUTT_WORDS], const float c[SGXEMU_TEX_CHANNELS],
		       unsigned int regs, uint32_t *out);

/*
 * sgx544_time.c: the time estimate (SGXEMU_TIME). The 3D calls it as it works: a tile's
 * begin and end, each shade (its object's ISPA pass type, pixel control word, DOUTIs, the
 * DOUTIs that sample, and its program's first word), each covered pixel's task when it has
 * ended, the PBE's stores and the ZLS's transfers; the TA its kicks, region headers, tasks
 * and binned triangles. With SGXEMU_TIME unset each call returns at once.
 */
void sgxemu_time_create(struct sgxemu *e);
void sgxemu_time_destroy(struct sgxemu *e);
void sgxemu_time_tile_begin(struct sgxemu *e, const struct sgxemu_tile *tile);
void sgxemu_time_shade(struct sgxemu *e, unsigned int pass, bool background, uint32_t pctl,
		       unsigned int doutis, unsigned int iter_samples, uint32_t pc);
void sgxemu_time_object(struct sgxemu *e);
void sgxemu_time_helper(struct sgxemu *e, const struct sgxemu_task *t);
void sgxemu_time_pixel(struct sgxemu *e, unsigned int i, const struct sgxemu_task *t);
void sgxemu_time_shade_end(struct sgxemu *e);
void sgxemu_time_store(struct sgxemu *e, unsigned int px);
void sgxemu_time_zls(struct sgxemu *e, bool depth, bool stencil);
void sgxemu_time_tile_end(struct sgxemu *e, const struct sgxemu_tile *tile);
void sgxemu_time_render_end(struct sgxemu *e, bool transfer);
void sgxemu_time_ta_kick(struct sgxemu *e);
void sgxemu_time_ta_regions(struct sgxemu *e, unsigned int headers);
void sgxemu_time_ta_task(struct sgxemu *e, const struct sgxemu_task *t);
void sgxemu_time_ta_triangle(struct sgxemu *e, unsigned int tiles);

#endif /* SGXEMU_PIXEL_H */
