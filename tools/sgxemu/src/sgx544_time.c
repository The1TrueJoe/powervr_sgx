// SPDX-License-Identifier: MIT
/* Copyright © 2026 Andrew Haines */

/*
 * The SGX544's time estimate (SGXEMU_TIME=1): what a render's 3D and its TA passes would
 * take on the A31's SGX544MP2 (two cores at 300 MHz), from what the model ran. Nothing here
 * changes what the model draws; it only counts. The model, its sources and the measurements
 * it was fitted to are in tools/sgxemu/README.md, "The time estimate".
 *
 * A pixel's cost comes from the task the model ran for it: the words it issued (every word,
 * branches as taken), its four-lane words, its own samples, and its program's register
 * window and iterations, as the compiler's cost notes (tools/usc/usse_sim.py, "the cost
 * notes", and s2_cost) weigh them. Only the pixels the hardware's hidden-surface removal
 * would shade are counted: an opaque object's pixel waits until the tile ends or a
 * translucent or punch-through object is drawn over it, and is dropped if another opaque
 * object's pixel takes its place first.
 *
 * A quad's uncovered pixels run in its instances too, so they cost as covered ones do; the
 * first few words of each pixel's task cost nothing (fitted, TIME_FREE_PIXEL_WORDS).
 *
 * A tile costs a fixed part, its ISP's part (a part for each object in the tile) and its
 * pixels, or its end-of-tile store, whichever is longer:
 * the store of one tile runs under the shading of the next (a clear's 3D did not change
 * with its program's length, in a timed Vulkan clear on the tablet). The store is shared memory bandwidth, so each core
 * gets its share. The cores take the render's tiles in turn, each the next one when it is
 * free; a core's tiles add up, and the render takes as long as its slowest core.
 *
 * The TA costs a fixed part a kick, a part a word its vertex tasks ran, and a part for each
 * tile each triangle is binned into (a part a region header its terminate writes is kept,
 * at 0: the fit did not need it).
 *
 * SGXEMU_TIME=2 also prints, after each render, its pixel programs by the time they took.
 *
 * SGXEMU_TIME_OCC=1 (with SGXEMU_TIME) weighs the pixel window as the 2026-12-26 tablet
 * sweeps measured it instead of by the cost notes' steps (README.md, "The measured window"):
 * full speed to a window of 48, then words at TIME_OCC_SLOW_WORD_MUL and each sample its
 * exposed latency, a window that is a multiple of 32 registers slower again, and a long
 * program slower only past 48. Without it the estimate is as before.
 *
 * SGXEMU_TIME_SA=1 (with SGXEMU_TIME) adds what each fma and two-lane falu word's sa operands
 * cost past the word, as measured (C 2026-12-28, usse2_float.c sa_cost()):
 * 0.06 to 0.29 of a word by the operands' places. Without it they cost nothing, as before.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pixel.h"

/* ---- the constants (README.md, "The time estimate", has each one's source) ---- */

/* a pixel word on one core, in ns: 0.40 ms a word over 1024 x 768 on both cores (the regsweep) */
#define TIME_PIXEL_WORD_NS		1.0173
/*
 * The pipes a core of the fitted part has (the SGX544's four): a profile with more
 * (struct sgxemu_profile.pipes) runs as many more instances side by side,
 * so its pixel word costs the fitted one x TIME_FIT_PIPES / pipes. A GUESS: no part with
 * another count has been timed.
 */
#define TIME_FIT_PIPES			4u
/* fitted: words of a pixel's task that cost nothing (they overlap its start or its emit) */
#define TIME_FREE_PIXEL_WORDS		2.40
/* the window steps (usse_sim.py COST_*) */
#define TIME_FAST_WINDOW_REGS		36u
#define TIME_SLOW_WINDOW_MUL		(9.0 / 5.0)
#define TIME_TEX_FAST_WINDOW_REGS	24u
#define TIME_TEX_SLOW_WINDOW_MUL	(9.0 / 5.0)
/* a long program: each word past the first COST_LONG_WORDS costs this many words */
#define TIME_LONG_WORDS			128u
#define TIME_LONG_WORD_MUL		2.0
/* iterations: three DOUTIs free, each one past them a word */
#define TIME_FREE_DOUTIS		3u
#define TIME_DOUTI_WORDS		1.0
/* a class 0x01 four-lane word: one more word */
#define TIME_FOUR_LANE_EXTRA_WORDS	1.0
/* a sample the program makes (smp), and a word of the scalar unit, past their word */
#define TIME_SAMPLE_EXTRA_WORDS		0.0
#define TIME_SCALAR_EXTRA_WORDS		0.0
/* an iterated sample (a DOUTI with a DOUTT), past the DOUTI itself */
#define TIME_ITER_SAMPLE_WORDS		0.0

/* the end-of-tile store: 2.26 GB/s whatever the pitch (a timed Vulkan clear on the tablet), shared by the cores */
#define TIME_STORE_BYTES_PER_NS		2.26
#define TIME_PBE_BYTES_PER_PX		4u
#define TIME_ZLS_DEPTH_BYTES_PER_PX	4u
#define TIME_ZLS_STENCIL_BYTES_PER_PX	1u
/* a tile's own part (the region walk), a render's, in ns */
#define TIME_TILE_FIXED_NS		0.0
#define TIME_RENDER_FIXED_NS		0.0
/* fitted: the ISP's part for each object in each tile (the background's too), in ns */
#define TIME_ISP_OBJECT_NS		360.0

/* the TA, in ns; fitted (jellyfish at two sizes and with fs_dep, vkcube) */
#define TIME_TA_KICK_NS			317500.0
#define TIME_TA_REGION_NS		0.0
#define TIME_TA_VERTEX_WORD_NS		0.211
#define TIME_TA_TILE_NS			28.6	/* each tile a triangle is binned into */

/*
 * SGXEMU_TIME_OCC=1: the window as measured (C 2026-12-26, README.md "The measured window").
 * Full speed to TIME_OCC_FAST_WINDOW_REGS; past it each word costs TIME_OCC_SLOW_WORD_MUL
 * words (0.736 against 0.390 ms a word, 1024 x 768) and each sample TIME_OCC_SLOW_SAMPLE_WORDS
 * more (about 4 ms a sample over 1024 x 768, hits and misses alike); a window that is a
 * multiple of TIME_OCC_BANK_WINDOW_REGS costs TIME_OCC_BANK_MUL on top (1.63-1.70 at 32, 64
 * and 96). Past the fast window a program longer than TIME_OCC_SLOW_LONG_WORDS costs
 * TIME_OCC_SLOW_LONG_MUL on all its words (135 and 143 words); within it no long-program
 * cost was seen up to 143 words. ASSUMPTION: the long-program rule's threshold is the cost
 * notes' 128, not measured between 79 and 135 words.
 */
#define TIME_OCC_ENV			"SGXEMU_TIME_OCC"
/* SGXEMU_TIME_SA=1: the sa operand reads (struct sgxemu_task_time sa_cost, hundredths of a word) */
#define TIME_SA_ENV			"SGXEMU_TIME_SA"
#define TIME_SA_COST_PER_WORD		100.0
#define TIME_OCC_FAST_WINDOW_REGS	48u
#define TIME_OCC_SLOW_WORD_MUL		1.89
#define TIME_OCC_SLOW_SAMPLE_WORDS	10.2
#define TIME_OCC_BANK_WINDOW_REGS	32u
#define TIME_OCC_BANK_MUL		1.65
#define TIME_OCC_SLOW_LONG_WORDS	128u
#define TIME_OCC_SLOW_LONG_MUL		1.64

#define TIME_NS_PER_MS			1e6
#define TIME_ENV			"SGXEMU_TIME"
#define TIME_LEVEL_PROGRAMS		2	/* SGXEMU_TIME=2: the programs too */
#define TIME_PROGRAMS_MAX		64	/* programs kept a render */
#define TIME_PROGRAMS_SHOWN		8
#define TIME_WINDOW_UNIT_REGS		4u	/* the pixel control word's window field (sgx544_words.h) */
#define TIME_PCTL_WINDOW_MASK		GENMASK(31, 27)

/* the shade running: what its pixels' cost takes beside each task's counts */
struct time_shade {
	bool on;
	bool background;		/* the background object's */
	unsigned int pass;		/* the object's ISPA pass type */
	unsigned int window;		/* registers */
	unsigned int doutis, iter_samples;
	int prog;			/* its entry in the render's programs, or -1 */
	bool occ;			/* SGXEMU_TIME_OCC: the measured window model */
	bool sa;			/* SGXEMU_TIME_SA: the sa operand reads */
};

/* a pixel program's part of a render (SGXEMU_TIME=2) */
struct time_prog {
	uint32_t pc;
	unsigned int window, doutis;
	uint64_t pixels, words, samples, four_lane, scalar;
	double ns;
};

struct time_core {
	double ns;			/* its tiles' time */
	double pixel_ns, store_ns, fixed_ns;	/* where that time went: the longer of each tile's two */
	double pixel_all_ns, store_all_ns;	/* every tile's pixels and stores */
	unsigned int tiles, store_bound;
};

/* a pixel's cost, and what it was made of (for the totals a render prints) */
struct time_px {
	double ns, units;
	uint32_t samples;
	bool background;
};

/* what the pixels shaded in a render were made of */
struct time_sums {
	uint64_t px, background_px, samples, background_samples;
	double units, background_units, ns;
};

struct sgxemu_time {
	int level;
	bool occ;			/* SGXEMU_TIME_OCC */
	bool sa;			/* SGXEMU_TIME_SA */
	struct time_shade sh;
	/* the tile running: its opaque pixels not yet shaded, its pixels' and store's parts */
	struct time_px pend[SGXEMU_TILE_PIXELS];
	double tile_pixel_ns, tile_isp_ns;
	uint64_t tile_store_bytes;
	/* the render running */
	struct time_core core[SGX_MAX_CORES];
	struct time_sums sum;
	uint64_t hidden, words, objects;
	uint64_t helpers;		/* a quad's uncovered pixels run beside its covered ones */
	double helper_units;
	struct time_prog prog[TIME_PROGRAMS_MAX];
	unsigned int nprog;
	/* the TA passes since the last render */
	uint64_t ta_kicks, ta_regions, ta_vertex_tasks, ta_vertex_words, ta_triangles, ta_bins;
	/* the run */
	uint64_t renders;
	double total_3d_ns, total_ta_ns;
};

void sgxemu_time_create(struct sgxemu *e)
{
	const char *v = getenv(TIME_ENV);
	int level = v ? atoi(v) : 0;

	if (level <= 0)
		return;
	e->time = calloc(1, sizeof(*e->time));
	if (e->time) {
		const char *o = getenv(TIME_OCC_ENV);

		e->time->level = level;
		const char *sa = getenv(TIME_SA_ENV);

		e->time->occ = o && atoi(o) > 0;
		e->time->sa = sa && atoi(sa) > 0;
	}
}

void sgxemu_time_destroy(struct sgxemu *e)
{
	struct sgxemu_time *tm = e->time;

	if (!tm)
		return;
	if (tm->renders)
		fprintf(stderr, "sgxemu-time: %llu renders: 3D %.3f ms, TA %.3f ms, together %.3f ms "
				"a render on average\n",
			(unsigned long long)tm->renders, tm->total_3d_ns / tm->renders / TIME_NS_PER_MS,
			tm->total_ta_ns / tm->renders / TIME_NS_PER_MS,
			(tm->total_3d_ns + tm->total_ta_ns) / tm->renders / TIME_NS_PER_MS);
	free(tm);
	e->time = NULL;
}

/* ---- the 3D ------------------------------------------------------------------ */

void sgxemu_time_tile_begin(struct sgxemu *e, const struct sgxemu_tile *tile)
{
	struct sgxemu_time *tm = e->time;

	(void)tile;
	if (!tm)
		return;
	for (unsigned int i = 0; i < SGXEMU_TILE_PIXELS; i++)
		tm->pend[i].ns = 0.0;
	tm->tile_pixel_ns = tm->tile_isp_ns = 0.0;
	tm->tile_store_bytes = 0;
}

static int prog_of(struct sgxemu_time *tm, uint32_t pc)
{
	for (unsigned int k = 0; k < tm->nprog; k++)
		if (tm->prog[k].pc == pc && tm->prog[k].window == tm->sh.window &&
		    tm->prog[k].doutis == tm->sh.doutis)
			return (int)k;
	if (tm->nprog == TIME_PROGRAMS_MAX)
		return -1;
	tm->prog[tm->nprog] = (struct time_prog){ .pc = pc, .window = tm->sh.window,
						   .doutis = tm->sh.doutis };
	return (int)tm->nprog++;
}

void sgxemu_time_shade(struct sgxemu *e, unsigned int pass, bool background, uint32_t pctl,
		       unsigned int doutis, unsigned int iter_samples, uint32_t pc)
{
	struct sgxemu_time *tm = e->time;

	if (!tm)
		return;
	tm->sh = (struct time_shade){
		.on = true,
		.background = background,
		.pass = pass,
		.window = FIELD_GET(TIME_PCTL_WINDOW_MASK, pctl) * TIME_WINDOW_UNIT_REGS,
		.doutis = doutis,
		.iter_samples = iter_samples,
	};
	tm->sh.prog = tm->level >= TIME_LEVEL_PROGRAMS ? prog_of(tm, pc) : -1;
	tm->sh.occ = tm->occ;
	tm->sh.sa = tm->sa;
}

/* SGXEMU_TIME_OCC: the window's part as the 2026-12-26 sweeps measured it */
static double occ_window_units(const struct time_shade *sh, const struct sgxemu_task_time *c,
			       double units)
{
	if (sh->window > TIME_OCC_FAST_WINDOW_REGS) {
		units = units * TIME_OCC_SLOW_WORD_MUL + TIME_OCC_SLOW_SAMPLE_WORDS * c->samples;
		if (c->words > TIME_OCC_SLOW_LONG_WORDS)
			units *= TIME_OCC_SLOW_LONG_MUL;
	}
	if (sh->window && sh->window % TIME_OCC_BANK_WINDOW_REGS == 0)
		units *= TIME_OCC_BANK_MUL;
	return units;
}

/* the cost of one pixel's task, in words, as the cost notes weigh them */
static double pixel_units(const struct time_shade *sh, const struct sgxemu_task_time *c)
{
	double units = c->words + TIME_FOUR_LANE_EXTRA_WORDS * c->four_lane +
		       TIME_SAMPLE_EXTRA_WORDS * c->samples + TIME_SCALAR_EXTRA_WORDS * c->scalar +
		       TIME_ITER_SAMPLE_WORDS * sh->iter_samples;

	if (sh->sa)
		units += c->sa_cost / TIME_SA_COST_PER_WORD;

	if (sh->doutis > TIME_FREE_DOUTIS)
		units += TIME_DOUTI_WORDS * (sh->doutis - TIME_FREE_DOUTIS);
	if (sh->occ) {
		units = units > TIME_FREE_PIXEL_WORDS ? units - TIME_FREE_PIXEL_WORDS : 0.0;
		return occ_window_units(sh, c, units);
	}
	if (c->words > TIME_LONG_WORDS)
		units += (TIME_LONG_WORD_MUL - 1.0) * (c->words - TIME_LONG_WORDS);
	units = units > TIME_FREE_PIXEL_WORDS ? units - TIME_FREE_PIXEL_WORDS : 0.0;
	if (c->samples && sh->window > TIME_TEX_FAST_WINDOW_REGS)
		units *= TIME_TEX_SLOW_WINDOW_MUL;
	if (sh->window > TIME_FAST_WINDOW_REGS)
		units *= TIME_SLOW_WINDOW_MUL;
	return units;
}

static void commit(struct sgxemu_time *tm, struct time_px *p)
{
	tm->tile_pixel_ns += p->ns;
	tm->sum.px++;
	tm->sum.background_px += p->background;
	tm->sum.samples += p->samples;
	tm->sum.units += p->units;
	if (p->background) {
		tm->sum.background_units += p->units;
		tm->sum.background_samples += p->samples;
	}
	tm->sum.ns += p->ns;
	p->ns = 0.0;
}

/* a pixel word's time on one of the profile's cores */
static double pixel_word_ns(const struct sgxemu *e)
{
	unsigned int pipes = e->p->pipes ? e->p->pipes : TIME_FIT_PIPES;

	return pipes == TIME_FIT_PIPES ? TIME_PIXEL_WORD_NS
				       : TIME_PIXEL_WORD_NS * TIME_FIT_PIPES / pipes;
}

/* model: an opaque object's pixels wait for the hidden-surface removal; any other pass's
 * are shaded at once, and first whatever opaque pixel waited under them */
#define TIME_PASS_OPAQUE		0u

void sgxemu_time_pixel(struct sgxemu *e, unsigned int i, const struct sgxemu_task *t)
{
	struct sgxemu_time *tm = e->time;
	struct time_px px;

	if (!tm || !tm->sh.on || i >= SGXEMU_TILE_PIXELS)
		return;
	px.units = pixel_units(&tm->sh, &t->time);
	px.ns = px.units * pixel_word_ns(e);
	px.samples = t->time.samples + tm->sh.iter_samples;
	px.background = tm->sh.background;
	tm->words += t->time.words;
	if (tm->sh.prog >= 0) {
		struct time_prog *p = &tm->prog[tm->sh.prog];

		p->pixels++;
		p->words += t->time.words;
		p->samples += t->time.samples;
		p->four_lane += t->time.four_lane;
		p->scalar += t->time.scalar;
		p->ns += px.ns;
	}
	if (tm->pend[i].ns > 0.0) {
		if (tm->sh.pass == TIME_PASS_OPAQUE) {
			tm->hidden++;
			tm->pend[i].ns = 0.0;
		} else {
			commit(tm, &tm->pend[i]);
		}
	}
	if (tm->sh.pass == TIME_PASS_OPAQUE)
		tm->pend[i] = px;
	else
		commit(tm, &px);
}

void sgxemu_time_helper(struct sgxemu *e, const struct sgxemu_task *t)
{
	struct sgxemu_time *tm = e->time;
	double units;

	if (!tm || !tm->sh.on)
		return;
	tm->helpers++;
	/* model: a quad's uncovered pixels run in its instances beside the covered ones */
	units = pixel_units(&tm->sh, &t->time);
	tm->helper_units += units;
	tm->tile_pixel_ns += units * pixel_word_ns(e);
}

void sgxemu_time_object(struct sgxemu *e)
{
	if (!e->time)
		return;
	e->time->objects++;
	e->time->tile_isp_ns += TIME_ISP_OBJECT_NS;
}

void sgxemu_time_shade_end(struct sgxemu *e)
{
	if (e->time)
		e->time->sh.on = false;
}

void sgxemu_time_store(struct sgxemu *e, unsigned int px)
{
	if (e->time)
		e->time->tile_store_bytes += (uint64_t)px * TIME_PBE_BYTES_PER_PX;
}

void sgxemu_time_zls(struct sgxemu *e, bool depth, bool stencil)
{
	if (e->time)
		e->time->tile_store_bytes += SGXEMU_TILE_PIXELS *
			((depth ? TIME_ZLS_DEPTH_BYTES_PER_PX : 0) + (stencil ? TIME_ZLS_STENCIL_BYTES_PER_PX : 0));
}

void sgxemu_time_tile_end(struct sgxemu *e, const struct sgxemu_tile *tile)
{
	struct sgxemu_time *tm = e->time;
	struct time_core *c;
	double store, work;

	(void)tile;
	if (!tm)
		return;
	for (unsigned int i = 0; i < SGXEMU_TILE_PIXELS; i++)
		if (tm->pend[i].ns > 0.0)
			commit(tm, &tm->pend[i]);
	/*
	 * model: the cores share the render's tiles, each taking the next tile when it is free
	 * (the TA's per-core region headers on the tablet; a render over one array, as
	 * libfakegpu-emu's, has every tile in core 0's walk)
	 */
	c = &tm->core[0];
	for (unsigned int k = 1; k < e->p->cores && k < SGX_MAX_CORES; k++)
		if (tm->core[k].ns < c->ns)
			c = &tm->core[k];
	/* each core has its share of the bandwidth while all store */
	store = (double)tm->tile_store_bytes * e->p->cores / TIME_STORE_BYTES_PER_NS;
	work = TIME_TILE_FIXED_NS + tm->tile_isp_ns + tm->tile_pixel_ns;
	c->tiles++;
	c->pixel_all_ns += tm->tile_pixel_ns;
	c->store_all_ns += store;
	if (store > work) {
		c->ns += store;
		c->store_ns += store;
		c->store_bound++;
	} else {
		c->ns += work;
		c->pixel_ns += tm->tile_pixel_ns;
		c->fixed_ns += TIME_TILE_FIXED_NS + tm->tile_isp_ns;
	}
}

static double ta_ns(const struct sgxemu_time *tm)
{
	return TIME_TA_KICK_NS * tm->ta_kicks + TIME_TA_REGION_NS * tm->ta_regions +
	       TIME_TA_VERTEX_WORD_NS * tm->ta_vertex_words + TIME_TA_TILE_NS * tm->ta_bins;
}

static int prog_cmp(const void *a, const void *b)
{
	double x = ((const struct time_prog *)a)->ns, y = ((const struct time_prog *)b)->ns;

	return x < y ? 1 : x > y ? -1 : 0;
}

void sgxemu_time_render_end(struct sgxemu *e, bool transfer)
{
	struct sgxemu_time *tm = e->time;
	unsigned int slow = 0, tiles = 0;
	double d3, ta;

	if (!tm)
		return;
	for (unsigned int c = 0; c < e->p->cores && c < SGX_MAX_CORES; c++) {
		tiles += tm->core[c].tiles;
		if (tm->core[c].ns > tm->core[slow].ns)
			slow = c;
	}
	if (!tiles)
		return;
	d3 = tm->core[slow].ns + TIME_RENDER_FIXED_NS;
	ta = ta_ns(tm);
	tm->renders++;
	tm->total_3d_ns += d3;
	tm->total_ta_ns += ta;
	fprintf(stderr, "sgxemu-time: render %llu%s, %u tiles: 3D %.3f ms (pixels %.3f, store %.3f, "
			"fixed %.3f; core %u, %u of its %u tiles bound by the store), TA %.3f ms, "
			"together %.3f ms\n",
		(unsigned long long)tm->renders, transfer ? " (transfer)" : "", tiles, d3 / TIME_NS_PER_MS,
		tm->core[slow].pixel_ns / TIME_NS_PER_MS, tm->core[slow].store_ns / TIME_NS_PER_MS,
		(tm->core[slow].fixed_ns + TIME_RENDER_FIXED_NS) / TIME_NS_PER_MS, slow,
		tm->core[slow].store_bound, tm->core[slow].tiles, ta / TIME_NS_PER_MS,
		(d3 + ta) / TIME_NS_PER_MS);
	fprintf(stderr, "sgxemu-time:   cores:");
	for (unsigned int c = 0; c < e->p->cores && c < SGX_MAX_CORES; c++)
		fprintf(stderr, " %u: %u tiles, %.3f ms (pixels %.3f, stores %.3f)", c, tm->core[c].tiles,
			tm->core[c].ns / TIME_NS_PER_MS, tm->core[c].pixel_all_ns / TIME_NS_PER_MS,
			tm->core[c].store_all_ns / TIME_NS_PER_MS);
	fprintf(stderr, "\n");
	fprintf(stderr, "sgxemu-time:   pixels: %llu shaded (%llu of the background), %llu hidden; "
			"%.0f words and %llu samples shaded (%.0f and %llu of them the background's), "
			"%.2f words a pixel run; %llu objects over tiles; %llu helpers (%.0f words)\n",
		(unsigned long long)tm->sum.px, (unsigned long long)tm->sum.background_px,
		(unsigned long long)tm->hidden, tm->sum.units, (unsigned long long)tm->sum.samples,
		tm->sum.background_units, (unsigned long long)tm->sum.background_samples,
		tm->sum.px + tm->hidden ? (double)tm->words / (tm->sum.px + tm->hidden) : 0.0,
		(unsigned long long)tm->objects, (unsigned long long)tm->helpers, tm->helper_units);
	fprintf(stderr, "sgxemu-time:   TA: %llu kicks, %llu region headers, %llu vertex tasks "
			"(%llu words), %llu triangles binned into %llu tiles\n",
		(unsigned long long)tm->ta_kicks, (unsigned long long)tm->ta_regions,
		(unsigned long long)tm->ta_vertex_tasks, (unsigned long long)tm->ta_vertex_words,
		(unsigned long long)tm->ta_triangles, (unsigned long long)tm->ta_bins);
	if (tm->level >= TIME_LEVEL_PROGRAMS && tm->nprog) {
		qsort(tm->prog, tm->nprog, sizeof(tm->prog[0]), prog_cmp);
		for (unsigned int k = 0; k < tm->nprog && k < TIME_PROGRAMS_SHOWN; k++) {
			const struct time_prog *p = &tm->prog[k];
			double n = p->pixels ? (double)p->pixels : 1.0;

			fprintf(stderr, "sgxemu-time:   program 0x%08x: window %u, %u DOUTIs, %llu pixels "
					"run, %.2f words (%.2f samples, %.2f four-lane, %.2f scalar) a pixel, "
					"%.3f ms if all shaded on one core\n",
				p->pc, p->window, p->doutis, (unsigned long long)p->pixels, p->words / n,
				p->samples / n, p->four_lane / n, p->scalar / n, p->ns / TIME_NS_PER_MS);
		}
	}
	memset(tm->core, 0, sizeof(tm->core));
	memset(&tm->sum, 0, sizeof(tm->sum));
	tm->hidden = tm->words = tm->objects = tm->helpers = 0;
	tm->helper_units = 0.0;
	tm->nprog = 0;
	tm->ta_kicks = tm->ta_regions = tm->ta_vertex_tasks = tm->ta_vertex_words = 0;
	tm->ta_triangles = tm->ta_bins = 0;
}

/* ---- the TA ------------------------------------------------------------------ */

void sgxemu_time_ta_kick(struct sgxemu *e)
{
	if (e->time)
		e->time->ta_kicks++;
}

void sgxemu_time_ta_regions(struct sgxemu *e, unsigned int headers)
{
	if (e->time)
		e->time->ta_regions += headers;
}

void sgxemu_time_ta_task(struct sgxemu *e, const struct sgxemu_task *t)
{
	if (!e->time)
		return;
	e->time->ta_vertex_tasks++;
	e->time->ta_vertex_words += t->time.words;
}

void sgxemu_time_ta_triangle(struct sgxemu *e, unsigned int tiles)
{
	if (!e->time)
		return;
	e->time->ta_triangles++;
	e->time->ta_bins += tiles;
}
