// SPDX-License-Identifier: MIT
/* Copyright © 2026 Joseph Telaak */

/* sgxtex: see sgxtex.h and docs/TEX.md */
#include <string.h>

#include "sgxtex.h"

#define TILE 16u

/* The core the words are for: the SGX545's until sgxtex_set_core(). */
static struct sgxtex_core core = {
	.pds_base = 0x2e000000u, .use_base = 0x37000000u, .use_window_log2 = 19, .tile_w_log2 = 5,
};
#define PDS_BASE core.pds_base
#define USE_BASE core.use_base

void sgxtex_set_core(const struct sgxtex_core *c)
{
	core = *c;
}

/* DS0[k] / DS1[k] (reg 0x40 + k) in the core's data segment (docs/uapi/pvrsgx_pds_interleave.h). */
static uint32_t ds_word(uint32_t reg)
{
	uint32_t k = reg & 0x3f, ds1 = reg >= 0x40;

	if (!core.pds_8word)
		return (k >> 1) * 4 + ds1 * 2 + (k & 1);
	return (k >> 3) * 16 + ds1 * 8 + (k & 7);
}

/*
 * A DOUTU of data row r (words 0 and 1 of the row, word 2 from src2 row 0). The USSE2 core
 * (SGX544) takes the form of the working TA programs' DOUTUs, src2 row 0 and selects
 * (0, 0, 3, 1), the only DOUTUs of ours known to deliver their words there; the SGX545 keeps
 * (0, 1, 2, 0) (docs/porting/cores/sgx544-a31.md).
 */
uint32_t sgxtex_doutu_movs(uint32_t row)
{
	return (core.usse2 ? 0x070001a5u : 0x07000305u) | row << 18;
}

uint32_t sgxtex_pds_rows(uint32_t rows)
{
	return rows ? ds_word(0x40 + rows * 2 - 1) / 4 + 1 : 0;
}

uint32_t sgxtex_pds_layout(uint32_t *dst, const uint32_t *src, uint32_t rows, uint32_t code_words)
{
	uint32_t out = sgxtex_pds_rows(rows);

	memset(dst, 0, out * 16);
	for (uint32_t i = 0; i < rows * 4; i++)
		dst[ds_word((i >> 2) * 2 + (i & 1) + (i & 2 ? 0x40 : 0))] = src[i];
	memcpy(dst + out * 4, src + rows * 4, code_words * 4);
	return out;
}

int sgxtex_is_pot(uint32_t n)
{
	return n && !(n & (n - 1));
}

uint32_t sgxtex_pitch(uint32_t w)
{
	return (w + 7) & ~7u;
}

static uint32_t log2u(uint32_t n)
{
	uint32_t l = 0;

	while (n >>= 1)
		l++;
	return l;
}

uint32_t sgxtex_twiddle(uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
	uint32_t n = log2u(w), i = 0;

	if (log2u(h) < n)
		n = log2u(h);
	/* the SGX530 twiddles the whole level (C: the texture size cases pass) */
	if (log2u(TILE) < n && !core.sgx530)
		n = log2u(TILE);
	for (uint32_t b = 0; b < n; b++)
		i |= (y >> b & 1) << (2 * b) | (x >> b & 1) << (2 * b + 1);
	return i | ((y >> n) * (w >> n) + (x >> n)) << (2 * n);
}

size_t sgxtex_level_bytes(uint32_t w, uint32_t h, uint32_t bpp)
{
	if (sgxtex_is_pot(w) && sgxtex_is_pot(h))
		return (size_t)w * h * bpp;
	return (size_t)sgxtex_pitch(w) * h * bpp;
}

static uint32_t lsize(uint32_t s, uint32_t lv)
{
	return s >> lv ? s >> lv : 1;
}

size_t sgxtex_level_offset(uint32_t w, uint32_t h, uint32_t bpp, uint32_t lv)
{
	size_t o = 0;

	for (uint32_t k = 0; k < lv; k++)
		o += sgxtex_level_bytes(lsize(w, k), lsize(h, k), bpp);
	return o;
}

size_t sgxtex_texel_offset(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t bpp, uint32_t lv)
{
	uint32_t lw = lsize(w, lv), lh = lsize(h, lv);
	size_t i = sgxtex_is_pot(lw) && sgxtex_is_pot(lh) ? sgxtex_twiddle(x, y, lw, lh)
							   : (size_t)y * sgxtex_pitch(lw) + x;

	return sgxtex_level_offset(w, h, bpp, lv) + i * bpp;
}

void sgxtex_encode_level(void *dst, const void *src, size_t src_stride, uint32_t w, uint32_t h,
			 uint32_t bpp)
{
	unsigned char *d = dst;
	const unsigned char *s = src;

	if (!(sgxtex_is_pot(w) && sgxtex_is_pot(h))) {
		size_t p = (size_t)sgxtex_pitch(w) * bpp;

		for (uint32_t y = 0; y < h; y++) {
			memcpy(d + y * p, s + y * src_stride, (size_t)w * bpp);
			memset(d + y * p + (size_t)w * bpp, 0, p - (size_t)w * bpp);
		}
		return;
	}
	for (uint32_t y = 0; y < h; y++)
		for (uint32_t x = 0; x < w; x++)
			memcpy(d + (size_t)sgxtex_twiddle(x, y, w, h) * bpp, s + y * src_stride + (size_t)x * bpp, bpp);
}

uint16_t sgxtex_convert16(uint32_t t1fmt, uint16_t v)
{
	if (t1fmt == SGXTEX_FMT_RGBA4444)
		return (uint16_t)(v >> 4 | v << 12);
	if (t1fmt == SGXTEX_FMT_RGBA5551)
		return (uint16_t)(v >> 1 | v << 15);
	return v;
}

uint32_t sgxtex_t1(uint32_t fmt, uint32_t layout, uint32_t w, uint32_t h)
{
	return layout << 29 | (fmt & 0x1f) << 24 | (w - 1) << 12 | (h - 1);
}

uint32_t sgxtex_t0_stride(uint32_t pitch)
{
	uint32_t s = pitch - 1;

	return (s & 7) << 9 | (s >> 3) << 17;
}

void sgxpbe_words(struct sgxpbe *p, uint32_t w, uint32_t h, uint32_t pitch, uint32_t addr, uint32_t fmt,
		  int twiddled, int dither)
{
	p->w[0] = 0;
	p->w[1] = (h - 1) << 16 | (w - 1);
	p->w[2] = ((pitch - 1) >> 1) << 16 | 0x8000;
	p->w[3] = addr & ~3u;
	p->side = SGXPBE_SIDE_ALWAYS | (fmt & 0x3f) | (twiddled ? SGXPBE_SIDE_TWIDDLED : 0) |
		  (dither ? SGXPBE_SIDE_DITHER : 0);
	p->pitch = 0;
	if (core.sgx530 && !core.pbe_words_545) {	/* the extent at 12 bits a field, the pitch in the emits (C, 2026-11-29) */
		p->w[1] = (h - 1) << 12 | (w - 1);
		p->w[2] = 0x8000;
		p->pitch = (pitch - 1) >> 1;
	}
	if (core.sgx530)	/* BGRA8888 as the SGX530 and SGX535 take it [C for BGRA8888 only] */
		p->side |= 4;
	if (core.sgx530 && core.pbe_words_545)	/* b9 is no field on the SGX535 (sgx535.md) */
		p->side &= ~SGXPBE_SIDE_ALWAYS;
}

/* LIMM rN, #v */
static void limm(uint32_t *o, uint32_t reg, uint32_t v)
{
	o[0] = (v & 0x1fffff) | reg << 21;
	o[1] = 0xfca00000 | (v >> 21 & 0x1f) << 4 | (v >> 26) << 12;
}

void sgxpbe_eot_program(uint32_t *o, const struct sgxpbe *p)
{
	if (core.sgx530) {
		/* r0 the pitch, r4-r7 the PBE words; emitpix1 (w0 b26) with words 0-1, then
		 * emitpix2 with words 2-3 and the sideband. The render needs emitpix1 first, and a
		 * transfer of more than one tile stalls without it (docs/log 2026-11-29). */
		limm(o, 0, p->pitch);
		for (uint32_t r = 0; r < 4; r++)
			limm(o + 2 + 2 * r, 4 + r, p->w[r]);
		o[10] = 0x04210280, o[11] = 0xfb200000;	/* emit.t0 r4, r5, r0 [f3_20 imm=16] */
		o[12] = (p->side & 0x3f) << 22 | 0x00218380;	/* emit.t0 r6, r7, r0 [end f3_20 side] */
		o[13] = 0xfb240000 | (p->side & 0x3000) << 10 | (p->side >> 3 & 0x1f8);
		return;
	}
	o[0] = 0x00000000, o[1] = 0xfa440700;	/* phas.i #0, #0 */
	for (uint32_t r = 0; r < 4; r++)
		limm(o + 2 + 2 * r, r, p->w[r]);
	o[10] = 0x00200080, o[11] = 0xfb200100;	/* emitpix: the four PBE words */
	o[12] = (p->side & 0x3f) << 22 | 0x00208180;
	o[13] = 0xfb240000 | (p->side & 0x3000) << 10 | (p->side >> 3 & 0x1f8);
}

/*
 * SGX530: the PBE words and the pitch DMA'd into pa0-pa4 by the pixel-event
 * program, so the end-of-tile task writes no temporaries; ours share storage
 * with output still in flight and landed in other tiles (docs/log 2026-12-01).
 */
void sgxpbe_dma_words(uint32_t out[SGXPBE_DMA_WORDS], const struct sgxpbe *p)
{
	memcpy(out, p->w, sizeof(p->w));
	out[4] = p->pitch;
}

void sgxpbe_eot_program_dma(uint32_t *o, const struct sgxpbe *p)
{
	for (int i = 0; i < 10; i += 2)
		o[i] = 0x00000000, o[i + 1] = 0xf8000140;	/* nop */
	o[10] = 0xa4200084, o[11] = 0xfb200004;		/* emit.t0 pa0, pa1, pa4 [f3_20 imm=16] */
	o[12] = (p->side & 0x3f) << 22 | 0xa0208184;	/* emit.t0 pa2, pa3, pa4 [end f3_20 side] */
	o[13] = 0xfb240004 | (p->side & 0x3000) << 10 | (p->side >> 3 & 0x1f8);
}

const uint32_t sgxtex_copy_shader[4] = { 0x00000000, 0xfa440700, 0xa0000000, 0x28851001 };
/* or o0, pa0, pa0 [skipinv end]: the SGX530's copy (mov hangs there, C) */
const uint32_t sgxtex_copy_shader_530[2] = { 0xa0000000, 0x50841009 };

void sgxtex_blit_command(uint32_t *c, const struct sgxtex_blit_ctx *x, uint32_t w, uint32_t h)
{
	uint32_t base = x->bg & 0xfff00000;

	memset(c, 0, SGXTEX_BLIT_CMD_WORDS * 4);
	c[0] = 1u << 25 | (x->bg - base) >> 4;	/* background-object block */
	c[1] = 0x200;
	c[2] = 0x3f800000;			/* background depth 1.0 */
	c[3] = 3;
	c[5] = 0x100;
	c[6] = base;
	c[7] = 0x80000000;
	c[8] = 0x88;
	c[9] = x->pds_event & ~0xfu;		/* the pixel-event program and its data rows */
	c[10] = SGXTEX_EVENT_ROWS;
	/* 0xa64, as the kernel sets it: attribute size 128 on the SGX530 (2026-12-01) */
	c[11] = core.sgx530 ? 0x100ffe : 1;
	c[12] = 0;				/* first tile */
	c[13] = (((w + (1u << core.tile_w_log2) - 1) >> core.tile_w_log2) - 1) << 16 |
		(((h + 15) >> 4) - 1);	/* last tile */
	c[14] = 0x80;
	c[15] = PDS_BASE;
}

/*
 * A background block's PDS word: rows << 26 | offset from the PDS heap >> 4, or the SGX544's
 * form; prog 0 is the secondary (word 0), 1 the primary (word 2)
 */
static uint32_t bg_pds_word(uint32_t addr, uint32_t rows, int prog)
{
	if (core.bg_pds_full) {
		uint32_t r = core.bg_rows_set ? core.bg_rows[prog] : sgxtex_pds_rows(rows);

		return addr >> 4 | (core.bg_rows_shift ? r << core.bg_rows_shift : 0);
	}
	return sgxtex_pds_rows(rows) << 26 | (addr - PDS_BASE) >> 4;
}

void sgxtex_blit_bg(uint32_t *b, const struct sgxtex_blit_ctx *x, uint32_t w, uint32_t h)
{
	memset(b, 0, SGXTEX_BLIT_BG_WORDS * 4);
	b[0] = bg_pds_word(x->pds_secondary, 1, 0);
	/* the pixel control word; the SGX530 needs a PDS task size (b25-29, 8 blocks) or its
	 * 3D stalls (docs/log 2026-11-29), the SGX535 2 blocks (sgx535.md, 2026-12-25); bg_pctl a value
	 * to test */
	b[1] = core.bg_pctl ? core.bg_pctl : core.pbe_words_545 ? 0x04030001 : core.sgx530 ? 0x10030001 : 0x00030001;
	b[2] = bg_pds_word(x->pds_primary, 3, 1);
	b[5] = b[8] = 0x3f800000;
	b[10] = 0x202;
	b[15] = 0x100000;
	b[16] = 0x1000;
	b[18] = ((w + 0x1000) * 0x100) << 8 | 0x10;
	b[20] = (h + 0x1000) * 0x100;
	b[21] = 0x1000;
	if (core.sgx530 || core.bg_object) {
		/* The background as an object, as the stock render has it (O): the (u, v)
		 * of words 3-8 stay; then 2, 0 and three vertices of x << 16 | y in 16ths of
		 * a pixel from 0x4000, each with depth 1.0 (C: the copy is transposed with x
		 * low). bg_object: the same on another core, to test */
		memset(b + 9, 0, (SGXTEX_BLIT_BG_WORDS - 9) * 4);
		b[9] = 2;
		b[11] = 0x40004000;
		b[13] = (0x4000 + 16 * w) << 16 | 0x4000;
		b[15] = 0x40000000 | (0x4000 + 16 * h);
		b[12] = b[14] = b[16] = 0x3f800000;
	}
}

void sgxtex_blit_pixel_program(uint32_t *p, const struct sgxtex_blit_ctx *x, uint32_t src, uint32_t w,
			       uint32_t h, uint32_t src_pitch)
{
	/* data rows (DS0 DS0 DS1 DS1): DOUTU, DOUTI, DOUTT T2 T3, DOUTT T0 T1; then the code */
	static const uint32_t code[4] = { 0x07000305, 0x07040202, 0x07082364, 0xaf000000 };

	memset(p, 0, SGXTEX_BLIT_PDS_WORDS * 4);
	p[0] = ((x->copy_use - USE_BASE) >> 3) << 4;
	p[1] = 0x02000004;
	p[4] = 0x40012001;
	p[6] = src;
	p[7] = 0xa0800000;
	p[8] = sgxtex_t0_stride(src_pitch);
	p[9] = sgxtex_t1(SGXTEX_FMT_BGRA8888, SGXTEX_LAYOUT_STRIDED, w, h);
	memcpy(p + 12, code, sizeof code);
	p[12] = sgxtex_doutu_movs(0);
}

/* ---- general blits ---- */

uint32_t sgxtex_doutu(uint32_t use_addr, uint32_t temps)
{
	uint32_t off = use_addr - USE_BASE, win = core.use_window_log2, in = off & ((1u << win) - 1);
	uint32_t w0 = ((temps + 3) >> 2) << 24 | off >> win;

	return w0 | (core.doutu_offset_bytes ? (in & ~7u) << 4 : (in >> 3) << 4);
}

void sgxtex_blit_source(uint32_t tex[4], const struct sgxtex_surface *src, int filter)
{
	/* T0: clamp S and T, no mipmaps (b17-20 = 0xf); min/mag linear at b10/b12 */
	uint32_t t0 = 0x001e0090 | (filter == SGXTEX_FILTER_LINEAR ? 0x1400 : 0);

	if (src->layout == SGXTEX_LAYOUT_STRIDED)	/* the pitch takes b9-11 and b17-26 */
		t0 = sgxtex_t0_stride(src->pitch) | (filter == SGXTEX_FILTER_LINEAR ? 0x1000 : 0);
	tex[0] = t0;
	tex[1] = sgxtex_t1(src->t1fmt, src->layout, src->w, src->h);
	tex[2] = src->addr;
	tex[3] = 0xa0800000;
	if (core.sgx530) {
		/* The SGX530's texture words (C: copies and texture reads come out
		 * exact): no stride field (a linear surface's rows are its width
		 * rounded up to 32); type 3 is the linear form, type 0 the twiddled
		 * one with log2 sizes */
		uint32_t lw = 0, lh = 0;

		while ((1u << lw) < src->w)
			lw++;
		while ((1u << lh) < src->h)
			lh++;
		tex[0] = 0x001e0090 | (filter == SGXTEX_FILTER_LINEAR ? 0x1400 : 0);
		tex[1] = src->layout == SGXTEX_LAYOUT_TWIDDLED ?
			 (src->t1fmt & 0x1f) << 24 | lw << 16 | lh :
			 3u << 29 | (src->t1fmt & 0x1f) << 24 | (src->w - 1) << 12 | (src->h - 1);
	}
}

void sgxtex_clear_pixel_program(uint32_t *p, uint32_t use_addr)
{
	sgxtex_clear_pixel_program_temps(p, use_addr, 0);
}

void sgxtex_clear_pixel_program_temps(uint32_t *p, uint32_t use_addr, uint32_t temps)
{
	static const uint32_t code[4] = { 0x07000305, 0xaf000000 };	/* DOUTU; HALT */

	memset(p, 0, SGXTEX_BLIT_PDS_WORDS * 4);
	p[0] = sgxtex_doutu(use_addr, temps);
	p[1] = 0x00000004;	/* an untextured pixel task */
	memcpy(p + 12, code, sizeof code);	/* after 3 rows, as the textured program's */
	p[12] = sgxtex_doutu_movs(0);
}

static void pixel_program_tex(uint32_t *p, const struct sgxtex_blit_ctx *x, const uint32_t tex[4])
{
	static const uint32_t code[4] = { 0x07000305, 0x07040202, 0x07082364, 0xaf000000 };

	memset(p, 0, SGXTEX_BLIT_PDS_WORDS * 4);
	p[0] = sgxtex_doutu(x->copy_use, 0);
	p[1] = 0x02000004;
	p[4] = 0x40012001;	/* DOUTI: the texture coordinate */
	p[6] = tex[2];
	p[7] = tex[3];
	p[8] = tex[0];
	p[9] = tex[1];
	memcpy(p + 12, code, sizeof code);
	p[12] = sgxtex_doutu_movs(0);
	if (core.sgx530) {
		/*
		 * The primary program (C: copies and texture reads come out exact): DOUTU ds0[0], ds0[1], ds1[0];
		 * DOUTI ds1[1] with the texture words ds0[2], ds0[3]; DOUTT of those and the
		 * address ds1[2]. DOUTU waits on the texture (w0 b20); the DOUTI word samples
		 * coordinate set 0 (2D, gouraud, the last issue) and sends nothing to the USE.
		 */
		static const uint32_t code530[4] = { 0x07000345, 0x070418a2, 0x07042364, 0xaf000000 };
		uint32_t w0 = p[0] | 1u << 20;

		memset(p, 0, SGXTEX_BLIT_PDS_WORDS * 4);
		p[0] = w0;
		p[1] = 0x00000004;
		p[3] = 0x0c00f900;
		p[4] = tex[0];
		p[5] = tex[1];
		p[6] = tex[2];
		memcpy(p + 12, code530, sizeof code530);
	}
}

void sgxtex_blit_build(struct sgxtex_blit *b, const struct sgxtex_blit_ctx *c, const struct sgxtex_surface *src,
		       const struct sgxtex_surface *dst, int filter)
{
	uint32_t tex[4];
	struct sgxpbe p;
	int tw = dst->layout == SGXTEX_LAYOUT_TWIDDLED;

	sgxtex_blit_command(b->cmd, c, dst->w, dst->h);
	sgxtex_blit_bg(b->bg, c, dst->w, dst->h);
	sgxtex_blit_source(tex, src, filter);
	pixel_program_tex(b->pds, c, tex);
	sgxpbe_words(&p, dst->w, dst->h, tw ? dst->w : dst->pitch, dst->addr, dst->pbefmt, tw, 0);
	sgxpbe_eot_program(b->eot, &p);
	b->pbe = p;
}

static uint32_t f32(float f)
{
	uint32_t u;

	memcpy(&u, &f, 4);
	return u;
}

int sgxtex_blit_build_rect(struct sgxtex_blit *b, const struct sgxtex_blit_ctx *c, const struct sgxtex_surface *src,
			    const struct sgxtex_rect *sr, const struct sgxtex_surface *dst, const struct sgxtex_rect *dr,
			    int filter)
{
	/* texel coordinate per destination pixel: s = sx + (x - dx) * sw / dw (same in y) */
	float ku = (float)sr->w / dr->w, kv = (float)sr->h / dr->h;
	float u0 = (sr->x - dr->x * ku) / src->w, v0 = (sr->y - dr->y * kv) / src->h;
	float u1 = u0 + dst->w * ku / src->w, v2 = v0 + dst->h * kv / src->h;
	int tw = dst->layout == SGXTEX_LAYOUT_TWIDDLED;
	uint32_t x1 = dr->x + dr->w - 1, y1 = dr->y + dr->h - 1;
	struct sgxpbe p;

	if (tw && (dr->x || dr->w != dst->w))
		return -1;
	sgxtex_blit_build(b, c, src, dst, filter);
	/* vertex texture coordinates: (0,0) -> (u0, v0), (W,0) -> (u1, v0), (0,H) -> (u0, v2) */
	b->bg[3] = f32(u0), b->bg[4] = f32(v0);
	b->bg[5] = f32(u1), b->bg[6] = f32(v0);
	b->bg[7] = f32(u0), b->bg[8] = f32(v2);
	/* tiles the rectangle touches (32x16 on the SGX545) */
	b->cmd[12] = (dr->x >> core.tile_w_log2) << 16 | dr->y >> 4;
	b->cmd[13] = (x1 >> core.tile_w_log2) << 16 | y1 >> 4;
	sgxpbe_words(&p, dst->w, dst->h, tw ? dst->w : dst->pitch, dst->addr, dst->pbefmt, tw, 0);
	p.w[0] = dr->y << 16 | dr->x;
	p.w[1] = y1 << 16 | x1;
	if (core.sgx530 && !core.pbe_words_545) {	/* the SGX530's 12-bit fields, as its extent [G for the minimum] */
		p.w[0] = dr->y << 12 | dr->x;
		p.w[1] = y1 << 12 | x1;
	}
	sgxpbe_eot_program(b->eot, &p);
	b->pbe = p;
	return 0;
}

void sgxtex_blit_command_full(uint32_t out[SGXTEX_CMD_BYTES / 4], const struct sgxtex_blit *b, int twiddled_dst)
{
	memset(out, 0, SGXTEX_CMD_BYTES);
	memcpy(out, b->cmd, sizeof b->cmd);
	out[0xa4 / 4] = SGXTEX_CMD_BYTES;
	out[0xa8 / 4] = twiddled_dst ? 8 : 0;	/* as the DDK's uploads (8) and swaps (0) */
	out[0x194 / 4] = 0x07c00000;
}

/* ---- render to texture ---- */

void sgxtex_rt_surface(struct sgxtex_surface *s, uint32_t addr, uint32_t w, uint32_t h, uint32_t t1fmt,
		       uint32_t pbefmt)
{
	int tw = sgxtex_is_pot(w) && sgxtex_is_pot(h);

	s->addr = addr;
	s->w = w;
	s->h = h;
	s->layout = tw ? SGXTEX_LAYOUT_TWIDDLED : SGXTEX_LAYOUT_LINEAR;
	s->pitch = tw ? w : sgxtex_pitch(w);
	s->t1fmt = t1fmt;
	s->pbefmt = pbefmt;
}

void sgxtex_rt_pbe(struct sgxpbe *p, const struct sgxtex_surface *s, int dither)
{
	sgxpbe_words(p, s->w, s->h, s->pitch, s->addr, s->pbefmt, s->layout == SGXTEX_LAYOUT_TWIDDLED, dither);
}

size_t sgxtex_rt_bytes(const struct sgxtex_surface *s, uint32_t bpp)
{
	return (size_t)s->pitch * s->h * bpp;
}

/* ---- the transfer context's own buffers ---- */

void sgxtex_xctx_words(uint32_t ctx[SGXTEX_XCTX_BYTES / 4], uint32_t ccb, uint32_t ccb_ctl, uint32_t pid)
{
	memset(ctx, 0, SGXTEX_XCTX_BYTES);
	ctx[0] = 1;		/* flags */
	/* ctx[2]: the page directory, filled in by the kernel (PD offset 8) */
	ctx[3] = ccb;
	ctx[4] = ccb_ctl;
	ctx[0x2a] = pid;
}

void sgxtex_xctx_secondary(uint32_t *p, uint32_t nop_use)
{
	memset(p, 0, SGXTEX_SECONDARY_WORDS * 4);
	p[0] = sgxtex_doutu(nop_use, 0);
	p[1] = 0x00000004;
	p[4] = sgxtex_doutu_movs(0);	/* DOUTU ds0[0..1] */
	p[5] = 0xaf000000;	/* HALT */
}

/* PDS encodings (PDS.md), as tools/gen/sgxgen.c writes them */
#define PDS_MOVS(r1, r2, a, b, dest) (0x07000000u | (r1) << 18 | (r2) << 13 | (a) << 11 | (b) << 9 | (dest))
#define PDS_DOUTU 5
#define PDS_DOUTA 6
#define PDS_ALU(op, s, s1, s2, dst) (0x07000000u | (uint32_t)(op) << 28 | (uint32_t)(s) << 27 | (s1) << 16 | (s2) << 9 | (dst))
#define PDS_AND(s1, s2, dst) PDS_ALU(0xc, 1, s1, s2, dst)
#define PDS_OR(s1, s2, dst) PDS_ALU(0xc, 0, s1, s2, dst)
#define S1_DS0(w) (2 * (w))
#define S1_IN(n) (2 * (0x40 + (n)))
#define S2_DS1(w) (2 * (w))
#define U_DS0(w) (w)
#define U_DS1(w) (0x40 + (w))
#define U_IN(n) (0x80 + (n))
#define PDS_SHL(src, n, dst) (0xf7000000u | (src) << 16 | (n) << 8 | (dst))
#define PDS_TST2(s2) (0x87000000u | (s2) << 9 | 0x100)	/* p0 = src2 == 0 */
#define PDS_BRA_P0(t) (0x90000000u | (t))
#define PDS_HALT 0xaf000000u

/*
 * The transfer's pixel event program: tools/gen's pixel_event (STATE.md "The
 * pixel event program"), its ptoff task the end-of-tile program with w1 b23.
 *   in1 & 8 -> ds0[0..1]; in1 & 2 -> in1 & 0x100 ? the emit task : DOUTA in2,
 *   then the end-of-tile task with the tile position in w1;
 *   in1 & 4 -> the emit task (ds0[2..3]).
 */
static void pixel_event(uint32_t *p, uint32_t eot_use, uint32_t emit_use, uint32_t pbe_va);

void sgxtex_xctx_pixel_event(uint32_t *p, uint32_t eot_use, uint32_t emit_use)
{
	pixel_event(p, eot_use, emit_use, 0);
}

/* The same, the end-of-tile task's PBE words DMA'd from pbe_va into pa0-pa4 (SGX530) */
void sgxtex_xctx_pixel_event_dma(uint32_t *p, uint32_t eot_use, uint32_t emit_use, uint32_t pbe_va)
{
	pixel_event(p, eot_use, emit_use, pbe_va);
}

static void pixel_event(uint32_t *p, uint32_t eot_use, uint32_t emit_use, uint32_t pbe_va)
{
	/*
	 * The SGX530's limm end-of-tile program uses r0-r7. Its DMA one and its `ptoff`
	 * task use none, and asking for unused temporaries makes stalls likelier
	 * (docs/log 2026-12-02).
	 */
	const int no_temps = core.sgx530 && pbe_va;
	const uint32_t eot = sgxtex_doutu(eot_use, no_temps ? 0 : core.sgx530 ? 8 : 4);
	const uint32_t emit = sgxtex_doutu(emit_use, no_temps ? 0 : 4);
	/* rows of DS0 DS0 DS1 DS1 */
	uint32_t data[4 * SGXTEX_EVENT_ROWS] = {
		eot, 0x00800000, eot, 0,		/* ds0[0..1] ptoff; ds1[0] eot w0, ds1[1] DOUTA's control */
		emit, 0x00c00000, 8, 2,			/* ds0[2..3] emit; ds1[2..3] the in1 tests */
		0x003ffff8, 0x00400000, 4, 0x100,	/* ds0[4] the tile field, ds0[5] b22; ds1[4..5] */
		0, 0, 0x00800000, 0,			/* ds1[6] b23 */
	};
	uint32_t code[SGXTEX_EVENT_WORDS - 4 * SGXTEX_EVENT_ROWS] = {
		/*  0 */ PDS_AND(S1_IN(1), S2_DS1(2), U_DS1(0x30)),
		/*  1 */ PDS_TST2(S2_DS1(0x30)),
		/*  2 */ PDS_BRA_P0(5),
		/*  3 */ PDS_MOVS(0, 0, 0, 1, PDS_DOUTU),
		/*  4 */ PDS_HALT,
		/*  5 */ PDS_AND(S1_IN(1), S2_DS1(3), U_DS1(0x30)),
		/*  6 */ PDS_TST2(S2_DS1(0x30)),
		/*  7 */ PDS_BRA_P0(22),
		/*  8 */ PDS_AND(S1_IN(1), S2_DS1(5), U_DS1(0x30)),
		/*  9 */ PDS_TST2(S2_DS1(0x30)),
		/* 10 */ PDS_BRA_P0(13),
		/* 11 */ PDS_MOVS(1, 0, 0, 1, PDS_DOUTU),
		/* 12 */ PDS_HALT,
		/* 13 */ PDS_MOVS(0x21, 0, 0, 3, PDS_DOUTA),
		/* 14 */ PDS_SHL(U_IN(0), 3, U_DS1(0x30)),
		/* 15 */ PDS_AND(S1_DS0(4), S2_DS1(0x30), U_DS0(0x30)),
		/* 16 */ PDS_OR(S1_DS0(0x30), S2_DS1(6), U_DS0(0x30)),
		/* 17 */ PDS_SHL(U_IN(1), 20, U_DS1(0x30)),
		/* 18 */ PDS_AND(S1_DS0(5), S2_DS1(0x30), U_DS1(0x30)),
		/* 19 */ PDS_OR(S1_DS0(0x30), S2_DS1(0x30), U_DS0(0x30)),
		/* 20 */ PDS_MOVS(0x18, 0, 2, 0, PDS_DOUTU),
		/* 21 */ PDS_HALT,
		/* 22 */ PDS_AND(S1_IN(1), S2_DS1(4), U_DS1(0x30)),
		/* 23 */ PDS_TST2(S2_DS1(0x30)),
		/* 24 */ PDS_BRA_P0(27),
		/* 25 */ PDS_MOVS(1, 0, 0, 1, PDS_DOUTU),
		/* 26 */ PDS_HALT,
		/* 27 */ PDS_HALT,
	};

	/* The end-of-tile word (C, log 2026-11-27-0900): b28, the tile from in0 << 11, in1 b2 at b27;
	 * no emit task (ds1[4], ds1[5] = 0: in1 b2/b8 launch nothing); ptoff runs emit_use */
	if (core.pe_tile535 || core.sgx530) {
		data[0] = emit;
		data[8] = core.pbe_words_545 ? 0x07fff800 : 0x07f7f800;	/* the SGX535: every y bit */
		data[9] = 0x08000000;
		data[10] = 0;
		data[11] = 0;
		data[14] = 0x10000000;
		code[14] = PDS_SHL(U_IN(0), 11, U_DS1(0x30));
		code[17] = PDS_SHL(U_IN(1), 25, U_DS1(0x30));
		/* DOUTU words: the end-of-tile task (ds1[0]), 0 (ds1[1]), the tile word (ds0[0x30]) */
		code[20] = 0x07000000u | 0x18 << 18 | 2 << 11 | 3 << 9 | PDS_DOUTU;
	}
	if (core.pe_tile[0] | core.pe_tile[1] | core.pe_tile[2] | core.pe_tile[3] | core.pe_tile[4]) {
		data[8] = core.pe_tile[1];
		data[9] = core.pe_tile[3];
		data[14] = core.pe_tile[4];
		code[14] = PDS_SHL(U_IN(0), core.pe_tile[0], U_DS1(0x30));
		code[17] = PDS_SHL(U_IN(1), core.pe_tile[2], U_DS1(0x30));
	}
	if (core.pe_ptoff_mask)
		data[6] = core.pe_ptoff_mask;
	data[2] |= core.pe_eot_w0_or;
	if (core.pe_ptoff_eot)
		data[0] = eot;
	if (core.pe_dma[0]) {	/* ds0[6..7]: the DOUTD of the PBE words (C, log 2026-12-01-1000) */
		data[12] = core.pe_dma[0];
		data[13] = core.pe_dma[1];
		code[13] = PDS_MOVS(3, 0, 0, 1, 3);
	}
	if (pbe_va) {		/* the same DOUTD, SGXPBE_DMA_WORDS from pbe_va */
		data[12] = pbe_va;
		data[13] = 0x80000000 | (SGXPBE_DMA_WORDS - 1);
		code[13] = PDS_MOVS(3, 0, 0, 1, 3);
	}
	memcpy(p, data, sizeof data);
	memcpy(p + 4 * SGXTEX_EVENT_ROWS, code, sizeof code);
}

const uint32_t sgxtex_nop_shader[4] = { 0x00000000, 0xfa440700, 0x00000000, 0xf8040140 };
const uint32_t sgxtex_emit_shader[6] = { 0x00000000, 0xfa440700, 0x00000000, 0xfca00000, 0x80200000, 0xfb260040 };

/* ---- USSE2: words from sgx2-asm (mesa/src/sgx/isa/sgx2.xml), low word first ---- */

static const uint32_t u2_st[2] = { 0x80000001, 0xf0220000 };	/* st.a.d r0, #0, r1 [moe] */
static const uint32_t u2_imae[2] = { 0x8000c080, 0xa8020080 };	/* imae r0, r3, #1, r0 [t2=u32] */
static const uint32_t u2_test[2] = { 0x20568101, 0x48010280 };	/* test.isubu16.ne p0, r2, r2, #1 */
static const uint32_t u2_br_back3[2] = { 0x000ffffd, 0xf9000040 };	/* (p0) br #-3 */
static const uint32_t u2_wdf[2] = { 0x00000000, 0xf9200000 };	/* wdf */
static const uint32_t u2_endword[2] = { 0x00000000, 0xfa440700 };	/* fa440700 */
static const uint32_t u2_nop_end[2] = { 0x00000000, 0xf8040140 };	/* nop [end] */
static const uint32_t u2_nop[2] = { 0x00000000, 0xf8000140 };	/* nop */

void sgxtex_usse2_limm(uint32_t *out, uint32_t reg, uint32_t imm)
{
	/* bits 0-20 in l0-20, the register in l21-27; bits 21-25 in h4-8, 26-31 in h12-17 */
	out[0] = (imm & 0x1fffff) | (reg & 0x7f) << 21;
	out[1] = 0xfc200000 | ((imm >> 21) & 0x1f) << 4 | (imm >> 26) << 12;
}

void sgxtex_usse2_probe_store(uint32_t *out, uint32_t addr, uint32_t val)
{
	sgxtex_usse2_limm(out, 0, addr);
	sgxtex_usse2_limm(out + 2, 1, val);
	memcpy(out + 4, u2_st, 8);
	memcpy(out + 6, u2_wdf, 8);
}

uint32_t sgxtex_usse2_nop(uint32_t *out, int end_word)
{
	uint32_t n = 0;

	if (end_word) {
		memcpy(out, u2_endword, 8);
		n = 2;
	}
	memcpy(out + n, u2_nop_end, 8);
	return n + 2;
}

uint32_t sgxtex_usse2_clear_stores(uint32_t *out, uint32_t max_words, uint32_t addr, uint32_t color,
				   uint32_t w, uint32_t h, uint32_t pitch, int end_word)
{
	const int one = pitch == w;
	const uint32_t rows = one ? 1 : h, count = one ? w * h : w;
	const uint32_t need = 2 * (2 + rows * 6 + 1 + 2 + 16);
	uint32_t n = 0;

	if (!w || !h || count > 0xffff || (one && h > 0xffff / w) || need > max_words)
		return 0;
	sgxtex_usse2_limm(out + n, 1, color), n += 2;
	sgxtex_usse2_limm(out + n, 3, 4), n += 2;
	for (uint32_t y = 0; y < rows; y++) {
		sgxtex_usse2_limm(out + n, 0, addr + y * pitch * 4), n += 2;
		sgxtex_usse2_limm(out + n, 2, count), n += 2;
		memcpy(out + n, u2_st, 8), n += 2;
		memcpy(out + n, u2_imae, 8), n += 2;
		memcpy(out + n, u2_test, 8), n += 2;
		memcpy(out + n, u2_br_back3, 8), n += 2;
	}
	memcpy(out + n, u2_wdf, 8), n += 2;
	n += sgxtex_usse2_nop(out + n, end_word);
	for (int i = 0; i < 16; i++)
		memcpy(out + n, u2_nop, 8), n += 2;
	return n;
}
