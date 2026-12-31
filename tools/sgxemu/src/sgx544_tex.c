// SPDX-License-Identifier: MIT
/* Copyright © 2026 Andrew Haines */
/*
 * The SGX544's texture unit: the four texture words a sample is given (T0 to T3, from a
 * PDS DOUTT or an smp's state operand), the texel's place in memory, and the filtered
 * value the sample returns.
 *
 * Sources, all our own: mesa/src/gallium/drivers/sgx/sgx_tex544.h (the words and the
 * layout our driver writes, which the hardware read right), sgx544_words.h (the PDS's
 * return forms), docs/porting/cores/usse2-isa.md ("0x1c on hardware: what a dependent
 * smp writes", the return formats) and sgx544-a31.md rounds 45-47.
 *
 * model (G), where the docs are silent:
 *  - the LINEAR filter is the usual bilinear one, at texel centers, its weights exact;
 *  - a mipmap's level is the nearest (or the two nearest, with T0's MIP_LINEAR) to the
 *    usual log2 of the coordinate's screen-space scale, with no bias or clamp of its own;
 *  - a strided (layout 6) texture filters as T0's MAG_LINEAR says both ways: its pitch
 *    takes MIN_LINEAR's bit;
 *  - a texel's channels are returned in their stored byte order (rgba8888: byte k is
 *    channel k; 16-bit formats widened with red in byte 0, as round 47 measured).
 */
#include <math.h>
#include <string.h>

#include "pixel.h"

/* T0 (sgx_tex544.h SGX544_T0_*) */
#define T0_WRAP_T_MASK			GENMASK(5, 3)
#define T0_WRAP_S_MASK			GENMASK(8, 6)
#define   T0_WRAP_VAL_REPEAT		0
#define   T0_WRAP_VAL_MIRROR		1
#define   T0_WRAP_VAL_CLAMP		2
#define T0_MIP_LINEAR_SHIFT		9
#define T0_MIP_LINEAR_FLAG		BIT(T0_MIP_LINEAR_SHIFT)
#define T0_MIN_LINEAR_SHIFT		10
#define T0_MIN_LINEAR_FLAG		BIT(T0_MIN_LINEAR_SHIFT)
#define T0_MAG_LINEAR_SHIFT		12
#define T0_MAG_LINEAR_FLAG		BIT(T0_MAG_LINEAR_SHIFT)
#define T0_B17_26_MASK			GENMASK(26, 17)
#define   T0_B17_26_VAL_NO_MIPS		0x3ff
#define   T0_B17_26_VAL_MIPS		0x3fc
#define T0_PITCH_LOW_MASK		GENMASK(11, 9)
#define T0_PITCH_REST_MASK		GENMASK(26, 17)
#define T0_PITCH_LOW_BITS		3
#define T0_ETC1_SHIFT			31
#define T0_ETC1_FLAG			BIT(T0_ETC1_SHIFT)
/* T1 */
#define T1_HEIGHT_MASK			GENMASK(11, 0)
#define T1_WIDTH_MASK			GENMASK(23, 12)
#define T1_FORMAT_MASK			GENMASK(28, 24)
#define   T1_FORMAT_VAL_L8_A8		0x00
#define   T1_FORMAT_VAL_ARGB4444	0x02
#define   T1_FORMAT_VAL_ARGB1555	0x04
#define   T1_FORMAT_VAL_RGB565		0x05
#define   T1_FORMAT_VAL_LA88		0x07
#define   T1_FORMAT_VAL_RGBA8888	0x0c
/* the half-float codes (probable: sgx544-a31.md "Q2. Half-float (F16) and F32 texture
 * formats"); one, two or four halves a texel, the lowest half first */
#define   T1_FORMAT_VAL_F16		0x0b
#define   T1_FORMAT_VAL_F16F16		0x11
#define   T1_FORMAT_VAL_F16X4		0x1b
#define   T1_FORMAT_VAL_F32		0x12	/* one 32-bit word, every bit kept */
#define   T1_FORMAT_VAL_F32F32		0x1e
#define   T1_FORMAT_VAL_UNORM16		0x09
#define   T1_FORMAT_VAL_UNORM16X2	0x0f
#define T1_LAYOUT_MASK			GENMASK(31, 29)
#define   T1_LAYOUT_VAL_2D		0	/* twiddled */
#define   T1_LAYOUT_VAL_CUBE		2
#define   T1_LAYOUT_VAL_LINEAR		3
#define   T1_LAYOUT_VAL_STRIDED		6
#define T1_SIZE_BIAS			1	/* the fields are the size less one */
#define LINEAR_PITCH_ROUND_TEXELS	8
/* T3 */
#define T3_SELECT_MASK			GENMASK(30, 28)
#define   T3_SELECT_VAL_RGBA		0
#define   T3_SELECT_VAL_PACKED16	1
#define   T3_SELECT_VAL_L_TO_RGB_A	2
#define   T3_SELECT_VAL_ONE_BGR		4	/* F16X4 for RGB: alpha reads 1 */
#define   T3_SELECT_VAL_L_TO_RGB_A1	5
#define   T3_SELECT_VAL_A_ALONE		6
#define T3_NORMALIZED_SHIFT		31	/* a float return: 0-1, not 0-255 */
#define T3_NORMALIZED_FLAG		BIT(T3_NORMALIZED_SHIFT)

#define F16_BYTES			2
#define F32_BYTES			4
#define UNORM16_BYTES			2
#define UNORM16_MAX			65535.0f
#define F16_SIGN_SHIFT			15
#define F16_SIGN_FLAG			BIT(F16_SIGN_SHIFT)
#define F16_EXP_MASK			GENMASK(14, 10)
#define   F16_EXP_VAL_SPECIAL		0x1f
#define F16_EXP_BIAS			15
#define F16_MANT_MASK			GENMASK(9, 0)
#define F16_MANT_BITS			10
#define F16_IMPLICIT_ONE		BIT(F16_MANT_BITS)

#define TEX_WORD_T0			0
#define TEX_WORD_T1			1
#define TEX_WORD_BASE			2
#define TEX_WORD_T3			3
/* the twiddle: y's bit of each step lowest (sgx_tex544.h "Layout") */
#define TWIDDLE_STEP_BITS		2
#define TWIDDLE_Y_BIT			0
#define TWIDDLE_X_BIT			1
#define TEXEL_BYTES_MAX			8	/* an ETC1 block */
#define TEX_LEVELS_MAX			13	/* 4096 to 1 */
#define TEX_CENTER			0.5f
#define U8_MAX_VAL			255.0f
/* the 16-bit formats' fields */
#define RGB565_R_MASK			GENMASK(15, 11)
#define RGB565_G_MASK			GENMASK(10, 5)
#define RGB565_B_MASK			GENMASK(4, 0)
#define ARGB4444_A_MASK			GENMASK(15, 12)
#define ARGB4444_R_MASK			GENMASK(11, 8)
#define ARGB4444_G_MASK			GENMASK(7, 4)
#define ARGB4444_B_MASK			GENMASK(3, 0)
#define ARGB1555_A_MASK			GENMASK(15, 15)
#define ARGB1555_R_MASK			GENMASK(14, 10)
#define ARGB1555_G_MASK			GENMASK(9, 5)
#define ARGB1555_B_MASK			GENMASK(4, 0)
#define LA88_L_MASK			GENMASK(7, 0)
#define LA88_A_MASK			GENMASK(15, 8)
#define BYTE_BITS			8
#define FIELD_MAX(m)			((m) >> __builtin_ctz(m))
/* model: the texture unit's reads report as the ISP's requestor (no doc names one) */
#define SGX544_BIF_REQ_TEX_SHIFT	SGX544_BIF_REQ_ISP_SHIFT
#define BYTE_MASK			GENMASK(7, 0)

/*
 * Cube maps (sgx_tex544.h "cube maps"): T1 layout 2, the six faces in GL's order, each a
 * twiddled chain of its size. A face's chain follows the last whole: without mips back to
 * back, with them on the next 2 KiB unless the chain is under 0x200 bytes, when the faces
 * pack 4 bytes apart (probable on the 544, from the SGX530's; our driver's layout).
 */
#define CUBE_FACES			6
/*
 * ETC1 (sgx_tex544.h): a block of 4 x 4 texels is a unit of the twiddled layout. Our driver
 * stores each block with its red and blue base colors traded and each 32-bit half's bytes
 * reversed; the sample's channels come out in the block's own order then, blue first, as
 * a BGRA 8888 texture's do. The decode is the ETC1 format's (OES_compressed_ETC1_RGB8).
 */
#define ETC1_BLOCK_BYTES		8
#define ETC1_BLOCK_TEXELS		4
#define ETC1_HALF_BYTES			4
#define ETC1_HALVES			2
#define ETC1_FLIP_SHIFT			0	/* byte 3 */
#define ETC1_FLIP_FLAG			BIT(ETC1_FLIP_SHIFT)
#define ETC1_DIFF_SHIFT			1
#define ETC1_DIFF_FLAG			BIT(ETC1_DIFF_SHIFT)
#define ETC1_CW1_MASK			GENMASK(7, 5)
#define ETC1_CW2_MASK			GENMASK(4, 2)
#define ETC1_HDR_FLAGS_BYTE		3
#define ETC1_INDIV_HI_MASK		GENMASK(7, 4)
#define ETC1_INDIV_LO_MASK		GENMASK(3, 0)
#define ETC1_DIFF_BASE_MASK		GENMASK(7, 3)
#define ETC1_DIFF_DELTA_MASK		GENMASK(2, 0)
#define ETC1_DIFF_DELTA_BITS		3
#define ETC1_INDEX_LSB_SHIFT		0	/* the low half's word: lsbs in b0-15, msbs in b16-31 */
#define ETC1_INDEX_MSB_SHIFT		16
#define ETC1_SUBBLOCK_TEXELS		2
#define ETC1_EXPAND4_MUL		17
#define ETC1_EXPAND5_LEFT		3
#define ETC1_EXPAND5_RIGHT		2
#define ETC1_MODIFIERS			4
#define ETC1_TABLES			8
#define ETC1_RGB			3
#define CUBE_FACE_CHAIN_ALIGN		2048u
#define CUBE_PACK_CHAIN_BYTES		0x200u
#define CUBE_PACKED_FACE_ALIGN		4u
/* GL's faces, by the major axis and its sign */
#define CUBE_FACE_VAL_POS_X		0
#define CUBE_FACE_VAL_NEG_X		1
#define CUBE_FACE_VAL_POS_Y		2
#define CUBE_FACE_VAL_NEG_Y		3
#define CUBE_FACE_VAL_POS_Z		4
#define CUBE_FACE_VAL_NEG_Z		5
#define CUBE_HALF			0.5f
#define F32_SIGN_FLAG			BIT(31)
#define F32_MANTISSA_BITS		23
#define CUBE_SELECT_MANTISSA_BITS	14
/* a filtered read's coordinates keep TEX_COORD_MANTISSA_BITS of their mantissa (cut, not
 * rounded), and a LINEAR read's position past the texel center is cut to 1 / TEX_SUBTEXEL_STEPS of
 * a texel (hardware 2026-12-24, our ES 3.0 probe's texture case: a 65 x 3953 atlas read at its
 * texel centers mixes in 1/64 of the texel before at y 1.5, 2/64 at 1948.5 and 3/64 at 3836.5;
 * these two widths, and no other pair from 14-17 bits and 1/32-1/256, match all 540 lines) */
#define TEX_COORD_MANTISSA_BITS		15
#define TEX_SUBTEXEL_BITS		6
#define TEX_SUBTEXEL_STEPS		((float)(1u << TEX_SUBTEXEL_BITS))

struct tex {
	unsigned int w, h, pw, ph, bytes, layout, fmt, select, pitch;
	uint32_t base, t0;
	bool mips, cube, etc1;
	enum sgxemu_req req;		/* whose directory the texels are read through */
	int face;			/* a cube read's face, or TEX_FACE_NONE */
	uint32_t face0, face_bytes;	/* face 0's base, and the bytes from one face to the next */
};

#define TEX_FACE_NONE			(-1)

static unsigned int pad(unsigned int n)
{
	unsigned int p = 1;

	while (p < n)
		p <<= 1;
	return p;
}

static unsigned int log2u(unsigned int n)
{
	unsigned int l = 0;

	while ((1u << (l + 1)) <= n)
		l++;
	return l;
}

static size_t twiddle(unsigned int x, unsigned int y, unsigned int pw, unsigned int ph)
{
	unsigned int n = log2u(pw < ph ? pw : ph);
	size_t inner = 0;

	for (unsigned int b = 0; b < n; b++)
		inner |= (size_t)((y >> b) & 1) << (TWIDDLE_STEP_BITS * b + TWIDDLE_Y_BIT) |
			 (size_t)((x >> b) & 1) << (TWIDDLE_STEP_BITS * b + TWIDDLE_X_BIT);
	return ((size_t)(pw >= ph ? x >> n : y >> n) << (TWIDDLE_STEP_BITS * n)) | inner;
}

static int fmt_bytes(unsigned int fmt)
{
	switch (fmt) {
	case T1_FORMAT_VAL_RGBA8888:
		return 4;
	case T1_FORMAT_VAL_ARGB4444:
	case T1_FORMAT_VAL_ARGB1555:
	case T1_FORMAT_VAL_RGB565:
	case T1_FORMAT_VAL_LA88:
		return 2;
	case T1_FORMAT_VAL_L8_A8:
		return 1;
	case T1_FORMAT_VAL_F16:
		return F16_BYTES;
	case T1_FORMAT_VAL_F16F16:
		return 2 * F16_BYTES;
	case T1_FORMAT_VAL_F16X4:
		return SGXEMU_TEX_CHANNELS * F16_BYTES;
	case T1_FORMAT_VAL_F32:
		return F32_BYTES;
	case T1_FORMAT_VAL_F32F32:
		return 2 * F32_BYTES;
	case T1_FORMAT_VAL_UNORM16:
		return UNORM16_BYTES;
	case T1_FORMAT_VAL_UNORM16X2:
		return 2 * UNORM16_BYTES;
	}
	return -1;
}

/* an IEEE half to a float: denormals, infinities and NaNs as IEEE has them */
static float f16_to_f32(uint16_t h)
{
	unsigned int e = FIELD_GET(F16_EXP_MASK, h), m = FIELD_GET(F16_MANT_MASK, h);
	float v;

	if (e == F16_EXP_VAL_SPECIAL)
		v = m ? NAN : INFINITY;
	else if (e)
		v = ldexpf((float)(m | F16_IMPLICIT_ONE), (int)e - F16_EXP_BIAS - F16_MANT_BITS);
	else
		v = ldexpf((float)m, 1 - F16_EXP_BIAS - F16_MANT_BITS);
	return (h & F16_SIGN_FLAG) ? -v : v;
}

static int parse(struct sgxemu *e, const uint32_t t[SGXEMU_PDS_DOUTT_WORDS], struct tex *x)
{
	int bytes;

	memset(x, 0, sizeof(*x));
	x->face = TEX_FACE_NONE;
	x->t0 = t[TEX_WORD_T0];
	x->w = FIELD_GET(T1_WIDTH_MASK, t[TEX_WORD_T1]) + T1_SIZE_BIAS;
	x->h = FIELD_GET(T1_HEIGHT_MASK, t[TEX_WORD_T1]) + T1_SIZE_BIAS;
	x->fmt = FIELD_GET(T1_FORMAT_MASK, t[TEX_WORD_T1]);
	x->layout = FIELD_GET(T1_LAYOUT_MASK, t[TEX_WORD_T1]);
	x->select = FIELD_GET(T3_SELECT_MASK, t[TEX_WORD_T3]);
	x->base = t[TEX_WORD_BASE];
	x->etc1 = x->t0 & T0_ETC1_FLAG;
	bytes = x->etc1 ? ETC1_BLOCK_BYTES : fmt_bytes(x->fmt);
	if (x->etc1 && x->layout != T1_LAYOUT_VAL_2D && x->layout != T1_LAYOUT_VAL_CUBE) {
		sgxemu_fail(e, "texture: an ETC1 texture in layout %u is not modeled", x->layout);
		return -1;
	}
	if (bytes < 0) {
		sgxemu_fail(e, "texture: T1 format 0x%02x is not modeled yet", x->fmt);
		return -1;
	}
	x->bytes = (unsigned int)bytes;
	x->pw = pad(x->w);
	x->ph = pad(x->h);
	switch (x->layout) {
	case T1_LAYOUT_VAL_CUBE:
		x->cube = true;
		x->layout = T1_LAYOUT_VAL_2D;	/* each face a twiddled chain */
		/* fall through */
	case T1_LAYOUT_VAL_2D:
		x->mips = FIELD_GET(T0_B17_26_MASK, x->t0) == T0_B17_26_VAL_MIPS;
		break;
	case T1_LAYOUT_VAL_LINEAR:
		x->pitch = (x->w + LINEAR_PITCH_ROUND_TEXELS - 1) / LINEAR_PITCH_ROUND_TEXELS *
			   LINEAR_PITCH_ROUND_TEXELS;
		break;
	case T1_LAYOUT_VAL_STRIDED:
		x->pitch = (FIELD_GET(T0_PITCH_REST_MASK, x->t0) << T0_PITCH_LOW_BITS |
			    FIELD_GET(T0_PITCH_LOW_MASK, x->t0)) + 1;
		break;
	default:
		sgxemu_fail(e, "texture: T1 layout %u is not modeled yet",
			    x->layout);
		return -1;
	}
	return 0;
}

/* a coordinate's texel along a side of n, wrapped */
static int wrap(int i, unsigned int n, unsigned int mode)
{
	int m = (int)n;

	switch (mode) {
	case T0_WRAP_VAL_REPEAT:
		i %= m;
		return i < 0 ? i + m : i;
	case T0_WRAP_VAL_MIRROR: {
		int p = i % (2 * m);

		if (p < 0)
			p += 2 * m;
		return p < m ? p : 2 * m - 1 - p;
	}
	default:
		return i < 0 ? 0 : i >= m ? m - 1 : i;
	}
}

/* level lv's units along each side as the chain walks it (blocks for ETC1) */
static void level_units(const struct tex *t, unsigned int lv, unsigned int *uw, unsigned int *uh)
{
	unsigned int pw = t->pw >> lv, ph = t->ph >> lv;

	pw = pw ? pw : 1;
	ph = ph ? ph : 1;
	if (t->etc1) {
		pw = (pw + ETC1_BLOCK_TEXELS - 1) / ETC1_BLOCK_TEXELS;
		ph = (ph + ETC1_BLOCK_TEXELS - 1) / ETC1_BLOCK_TEXELS;
	}
	*uw = pw;
	*uh = ph;
}

static int clamp255(int v)
{
	return v < 0 ? 0 : v > (int)U8_MAX_VAL ? (int)U8_MAX_VAL : v;
}

/* texel (x, y) inside an ETC1 block of the stored bytes @b: R, G, B of the block */
static void etc1_texel(const uint8_t b[ETC1_BLOCK_BYTES], unsigned int x, unsigned int y, int rgb[ETC1_RGB])
{
	static const int mod[ETC1_TABLES][ETC1_MODIFIERS] = {
		{ 2, 8, -2, -8 }, { 5, 17, -5, -17 }, { 9, 29, -9, -29 }, { 13, 42, -13, -42 },
		{ 18, 60, -18, -60 }, { 24, 80, -24, -80 }, { 33, 106, -33, -106 }, { 47, 183, -47, -183 },
	};
	uint8_t k[ETC1_BLOCK_BYTES];
	uint32_t idx;
	bool flip, second;
	unsigned int bit, sel, table;

	/* the halves' bytes back in the format's (big-endian) order */
	for (unsigned int h = 0; h < ETC1_HALVES; h++)
		for (unsigned int i = 0; i < ETC1_HALF_BYTES; i++)
			k[h * ETC1_HALF_BYTES + i] = b[h * ETC1_HALF_BYTES + ETC1_HALF_BYTES - 1 - i];
	flip = k[ETC1_HDR_FLAGS_BYTE] & ETC1_FLIP_FLAG;
	second = flip ? y >= ETC1_SUBBLOCK_TEXELS : x >= ETC1_SUBBLOCK_TEXELS;
	for (unsigned int c = 0; c < ETC1_RGB; c++) {
		unsigned int v;

		if (k[ETC1_HDR_FLAGS_BYTE] & ETC1_DIFF_FLAG) {
			int base = (int)FIELD_GET(ETC1_DIFF_BASE_MASK, k[c]);
			int d = (int)FIELD_GET(ETC1_DIFF_DELTA_MASK, k[c]);

			if (d >= 1 << (ETC1_DIFF_DELTA_BITS - 1))
				d -= 1 << ETC1_DIFF_DELTA_BITS;
			v = (unsigned int)(second ? base + d : base) & FIELD_MAX(ETC1_DIFF_BASE_MASK);
			v = v << ETC1_EXPAND5_LEFT | v >> ETC1_EXPAND5_RIGHT;
		} else {
			v = second ? FIELD_GET(ETC1_INDIV_LO_MASK, k[c]) : FIELD_GET(ETC1_INDIV_HI_MASK, k[c]);
			v *= ETC1_EXPAND4_MUL;
		}
		rgb[c] = (int)v;
	}
	table = second ? FIELD_GET(ETC1_CW2_MASK, k[ETC1_HDR_FLAGS_BYTE]) :
			 FIELD_GET(ETC1_CW1_MASK, k[ETC1_HDR_FLAGS_BYTE]);
	idx = 0;
	for (unsigned int i = 0; i < ETC1_HALF_BYTES; i++)
		idx = idx << BYTE_BITS | k[ETC1_HALF_BYTES + i];	/* the low half, big-endian */
	bit = x * ETC1_BLOCK_TEXELS + y;
	sel = ((idx >> (ETC1_INDEX_MSB_SHIFT + bit)) & 1) << 1 | ((idx >> (ETC1_INDEX_LSB_SHIFT + bit)) & 1);
	for (unsigned int c = 0; c < ETC1_RGB; c++)
		rgb[c] = clamp255(rgb[c] + mod[table][sel]);
}

/* texel (x, y) of level lv: its four channels, 0-1, in the return's byte order */
static int texel(struct sgxemu *e, unsigned int core, const struct tex *t, unsigned int lv,
		 unsigned int x, unsigned int y, float c[SGXEMU_TEX_CHANNELS])
{
	uint8_t b[TEXEL_BYTES_MAX] = { 0 };
	uint32_t off, v;
	unsigned int ch[SGXEMU_TEX_CHANNELS];

	if (t->layout == T1_LAYOUT_VAL_2D) {
		size_t at = 0;
		unsigned int pw, ph, ux = x, uy = y;

		for (unsigned int l = 0; l < lv; l++) {
			level_units(t, l, &pw, &ph);
			at += (size_t)pw * ph * t->bytes;
		}
		level_units(t, lv, &pw, &ph);
		if (t->etc1) {
			ux /= ETC1_BLOCK_TEXELS;
			uy /= ETC1_BLOCK_TEXELS;
		}
		off = (uint32_t)(at + twiddle(ux, uy, pw, ph) * t->bytes);
	} else {
		off = (y * t->pitch + x) * t->bytes;
	}
	if (sgxemu_mmu_read(e, core, t->req, SGX544_BIF_REQ_TEX_SHIFT, t->base + off, b,
			    t->bytes)) {
		sgxemu_fail(e, "texture: the read at 0x%08x faulted", t->base + off);
		return -1;
	}
	if (t->etc1) {
		int rgb[ETC1_RGB];

		etc1_texel(b, x % ETC1_BLOCK_TEXELS, y % ETC1_BLOCK_TEXELS, rgb);
		for (unsigned int k = 0; k < ETC1_RGB; k++)
			c[k] = (float)rgb[k] / U8_MAX_VAL;
		c[ETC1_RGB] = 1.0f;
		return 0;
	}
	v = (uint32_t)b[0] | (uint32_t)b[1] << BYTE_BITS | (uint32_t)b[2] << (2 * BYTE_BITS) |
	    (uint32_t)b[3] << (3 * BYTE_BITS);
	switch (t->fmt) {
	case T1_FORMAT_VAL_RGBA8888:
		for (unsigned int k = 0; k < SGXEMU_TEX_CHANNELS; k++)
			c[k] = (float)b[k] / U8_MAX_VAL;
		return 0;
	case T1_FORMAT_VAL_RGB565:
		ch[0] = FIELD_GET(RGB565_R_MASK, v);
		ch[1] = FIELD_GET(RGB565_G_MASK, v);
		ch[2] = FIELD_GET(RGB565_B_MASK, v);
		c[0] = (float)ch[0] / (float)FIELD_MAX(RGB565_R_MASK);
		c[1] = (float)ch[1] / (float)FIELD_MAX(RGB565_G_MASK);
		c[2] = (float)ch[2] / (float)FIELD_MAX(RGB565_B_MASK);
		c[3] = 1.0f;
		return 0;
	case T1_FORMAT_VAL_ARGB4444:
		c[0] = (float)FIELD_GET(ARGB4444_R_MASK, v) / (float)FIELD_MAX(ARGB4444_R_MASK);
		c[1] = (float)FIELD_GET(ARGB4444_G_MASK, v) / (float)FIELD_MAX(ARGB4444_G_MASK);
		c[2] = (float)FIELD_GET(ARGB4444_B_MASK, v) / (float)FIELD_MAX(ARGB4444_B_MASK);
		c[3] = (float)FIELD_GET(ARGB4444_A_MASK, v) / (float)FIELD_MAX(ARGB4444_A_MASK);
		return 0;
	case T1_FORMAT_VAL_ARGB1555:
		c[0] = (float)FIELD_GET(ARGB1555_R_MASK, v) / (float)FIELD_MAX(ARGB1555_R_MASK);
		c[1] = (float)FIELD_GET(ARGB1555_G_MASK, v) / (float)FIELD_MAX(ARGB1555_G_MASK);
		c[2] = (float)FIELD_GET(ARGB1555_B_MASK, v) / (float)FIELD_MAX(ARGB1555_B_MASK);
		c[3] = (float)FIELD_GET(ARGB1555_A_MASK, v);
		return 0;
	case T1_FORMAT_VAL_LA88:
		c[0] = c[1] = c[2] = (float)FIELD_GET(LA88_L_MASK, v) / U8_MAX_VAL;
		c[3] = (float)FIELD_GET(LA88_A_MASK, v) / U8_MAX_VAL;
		return 0;
	case T1_FORMAT_VAL_F16:
	case T1_FORMAT_VAL_F16F16:
	case T1_FORMAT_VAL_F16X4: {
		float hv[SGXEMU_TEX_CHANNELS];

		for (unsigned int k = 0; k < t->bytes / F16_BYTES; k++)
			hv[k] = f16_to_f32((uint16_t)(b[F16_BYTES * k] |
						      b[F16_BYTES * k + 1] << BYTE_BITS));
		/* model: the T3 selects as the 8-bit formats read them */
		if (t->fmt == T1_FORMAT_VAL_F16X4) {
			for (unsigned int k = 0; k < SGXEMU_TEX_CHANNELS; k++)
				c[k] = hv[k];
			if (t->select == T3_SELECT_VAL_ONE_BGR)
				c[3] = 1.0f;
		} else if (t->fmt == T1_FORMAT_VAL_F16F16) {
			c[0] = c[1] = c[2] = hv[0];
			c[3] = hv[1];
		} else if (t->select == T3_SELECT_VAL_A_ALONE) {
			c[0] = c[1] = c[2] = 0.0f;
			c[3] = hv[0];
		} else {
			c[0] = c[1] = c[2] = hv[0];
			c[3] = 1.0f;
		}
		return 0;
	}
	case T1_FORMAT_VAL_UNORM16:
	case T1_FORMAT_VAL_UNORM16X2:
		c[0] = c[1] = c[2] = 0.0f;
		c[3] = 1.0f;
		for (unsigned int k = 0; k < t->bytes / UNORM16_BYTES; k++)
			c[k] = (float)(b[UNORM16_BYTES * k] |
				       b[UNORM16_BYTES * k + 1] << BYTE_BITS) / UNORM16_MAX;
		return 0;
	case T1_FORMAT_VAL_F32:
	case T1_FORMAT_VAL_F32F32:
		c[0] = c[1] = c[2] = 0.0f;
		c[3] = 1.0f;
		for (unsigned int k = 0; k < t->bytes / F32_BYTES; k++)
			memcpy(&c[k], b + F32_BYTES * k, F32_BYTES);
		return 0;
	case T1_FORMAT_VAL_L8_A8:
		if (t->select == T3_SELECT_VAL_A_ALONE) {
			c[0] = c[1] = c[2] = 0.0f;
			c[3] = (float)b[0] / U8_MAX_VAL;
		} else {
			c[0] = c[1] = c[2] = (float)b[0] / U8_MAX_VAL;
			c[3] = 1.0f;
		}
		return 0;
	}
	return -1;
}

/* level lv's size, in texels */
static void level_size(const struct tex *t, unsigned int lv, unsigned int *w, unsigned int *h)
{
	unsigned int lw = t->w >> lv, lh = t->h >> lv;

	*w = lw ? lw : 1;
	*h = lh ? lh : 1;
}

static int seam_texel(struct sgxemu *e, unsigned int core, const struct tex *t, unsigned int lv,
		      int x, int y, float c[SGXEMU_TEX_CHANNELS]);

/* v with its mantissa cut to TEX_COORD_MANTISSA_BITS */
static float coord_cut(float v)
{
	uint32_t b;

	memcpy(&b, &v, sizeof(b));
	b &= ~(uint32_t)GENMASK(F32_MANTISSA_BITS - TEX_COORD_MANTISSA_BITS - 1, 0);
	memcpy(&v, &b, sizeof(v));
	return v;
}

/* a LINEAR read's position, cut to 1 / TEX_SUBTEXEL_STEPS of a texel */
static float subtexel_cut(float f)
{
	return floorf(f * TEX_SUBTEXEL_STEPS) / TEX_SUBTEXEL_STEPS;
}

static int filter(struct sgxemu *e, unsigned int core, const struct tex *t, unsigned int lv,
		  bool linear, float u, float v, float c[SGXEMU_TEX_CHANNELS])
{
	unsigned int ws = FIELD_GET(T0_WRAP_S_MASK, t->t0), wt = FIELD_GET(T0_WRAP_T_MASK, t->t0);
	unsigned int w, h;

	u = coord_cut(u);
	v = coord_cut(v);
	level_size(t, lv, &w, &h);
	/* 32-bit words are returned as they are: the model samples them nearest */
	if (t->fmt == T1_FORMAT_VAL_F32 || t->fmt == T1_FORMAT_VAL_F32F32)
		linear = false;
	if (!linear) {
		int x = wrap((int)floorf(u * (float)w), w, ws), y = wrap((int)floorf(v * (float)h), h, wt);

		return texel(e, core, t, lv, (unsigned int)x, (unsigned int)y, c);
	}
	/* A REPEAT axis of an NPOT level, not a cube's (hardware 2026-12-21, sgx_seam544; our driver's
	 * sgx_compiler.h "A repeated or mirrored NPOT axis read LINEAR"): the period is the
	 * coordinate's, and the tap past the level's last texel is clamped to it, so the last half
	 * texel mixes the last texel with itself, not with texel 0. (MIRRORED_REPEAT's clamp is GL's
	 * own; its few pixels from the wrong end at a period's edge are not modeled.) */
	const bool npot_s = t->face == TEX_FACE_NONE && ws == T0_WRAP_VAL_REPEAT && (w & (w - 1));
	const bool npot_t = t->face == TEX_FACE_NONE && wt == T0_WRAP_VAL_REPEAT && (h & (h - 1));

	if (npot_s)
		u -= floorf(u);
	if (npot_t)
		v -= floorf(v);
	float fx = subtexel_cut(u * (float)w - TEX_CENTER), fy = subtexel_cut(v * (float)h - TEX_CENTER);
	int x0 = (int)floorf(fx), y0 = (int)floorf(fy);
	float ax = fx - (float)x0, ay = fy - (float)y0;
	float q[4][SGXEMU_TEX_CHANNELS];
	const int dx[4] = { 0, 1, 0, 1 }, dy[4] = { 0, 0, 1, 1 };

	for (unsigned int k = 0; k < 4; k++) {
		int x = x0 + dx[k], y = y0 + dy[k];

		/* a cube face's tap past its edge reads the next face (emulator probe 11) */
		/* only a REPEAT axis crosses to the next face; CLAMP and MIRROR stay within it */
		if (t->face != TEX_FACE_NONE && ws != T0_WRAP_VAL_REPEAT)
			x = wrap(x, w, ws);
		if (t->face != TEX_FACE_NONE && wt != T0_WRAP_VAL_REPEAT)
			y = wrap(y, h, wt);
		if (t->face != TEX_FACE_NONE && (x < 0 || y < 0 || x >= (int)w || y >= (int)h)) {
			bool xo = x < 0 || x >= (int)w, yo = y < 0 || y >= (int)h;

			if (xo && yo) {
				/* a corner: the three texels that meet there, averaged */
				int cx = x < 0 ? 0 : (int)w - 1, cy = y < 0 ? 0 : (int)h - 1;
				float a[SGXEMU_TEX_CHANNELS], b[SGXEMU_TEX_CHANNELS];

				if (texel(e, core, t, lv, (unsigned int)cx, (unsigned int)cy, q[k]) ||
				    seam_texel(e, core, t, lv, x, cy, a) ||
				    seam_texel(e, core, t, lv, cx, y, b))
					return -1;
				for (unsigned int i = 0; i < SGXEMU_TEX_CHANNELS; i++)
					q[k][i] = (q[k][i] + a[i] + b[i]) / 3.0f;
				continue;
			}
			if (seam_texel(e, core, t, lv, x, y, q[k]))
				return -1;
			continue;
		}
		if (npot_s && x >= (int)w)
			x = (int)w - 1;
		if (npot_t && y >= (int)h)
			y = (int)h - 1;
		if (texel(e, core, t, lv, (unsigned int)wrap(x, w, ws),
			  (unsigned int)wrap(y, h, wt), q[k]))
			return -1;
	}
	for (unsigned int k = 0; k < SGXEMU_TEX_CHANNELS; k++)
		c[k] = (q[0][k] * (1.0f - ax) + q[1][k] * ax) * (1.0f - ay) +
		       (q[2][k] * (1.0f - ax) + q[3][k] * ax) * ay;
	return 0;
}

static unsigned int cube_face(const struct sgxemu_tex_coord *in, struct sgxemu_tex_coord *out);

/*
 * Seamless cube filtering on a REPEAT axis (hardware, our driver on the tablet:
 * emulator probe 11, 2026-12-23: texturecubelod's REPEAT reads differ from the reference where
 * a face's edge texels blend; the CLAMP and MIRROR cube cases of texture.vertex.cube and
 * texture.mipmap.cube pass on the tablet, and fail when they cross faces too):
 * a bilinear tap past a face's edge is the texel of the face across that edge, found from
 * the tap center's direction. A tap past a corner is the mean of the three texels that meet
 * there (the face's own corner and the two across its edges), which fits the tablet's image
 * closer than the face the direction falls on (largest difference 23 against 63 of 255).
 */
static int seam_texel(struct sgxemu *e, unsigned int core, const struct tex *t, unsigned int lv,
		      int x, int y, float c[SGXEMU_TEX_CHANNELS])
{
	unsigned int w, h, nw, nh;
	float sc, tc;
	struct sgxemu_tex_coord d = { 0 }, f;
	struct tex n = *t;
	int nx, ny;

	level_size(t, lv, &w, &h);
	sc = ((float)x + TEX_CENTER) / (float)w * 2.0f - 1.0f;
	tc = ((float)y + TEX_CENTER) / (float)h * 2.0f - 1.0f;
	/* cube_face()'s table run backwards: the direction whose face coordinates are sc, tc */
	switch (t->face) {
	case CUBE_FACE_VAL_POS_X: d.u = 1.0f;  d.v = -tc;  d.r = -sc; break;
	case CUBE_FACE_VAL_NEG_X: d.u = -1.0f; d.v = -tc;  d.r = sc;  break;
	case CUBE_FACE_VAL_POS_Y: d.u = sc;    d.v = 1.0f; d.r = tc;  break;
	case CUBE_FACE_VAL_NEG_Y: d.u = sc;    d.v = -1.0f; d.r = -tc; break;
	case CUBE_FACE_VAL_POS_Z: d.u = sc;    d.v = -tc;  d.r = 1.0f; break;
	default:                  d.u = -sc;   d.v = -tc;  d.r = -1.0f; break;
	}
	n.face = (int)cube_face(&d, &f);
	n.base = t->face0 + (uint32_t)n.face * t->face_bytes;
	level_size(&n, lv, &nw, &nh);
	nx = (int)floorf(f.u * (float)nw);
	ny = (int)floorf(f.v * (float)nh);
	nx = nx < 0 ? 0 : nx >= (int)nw ? (int)nw - 1 : nx;
	ny = ny < 0 ? 0 : ny >= (int)nh ? (int)nh - 1 : ny;
	return texel(e, core, &n, lv, (unsigned int)nx, (unsigned int)ny, c);
}

/* the bytes from one cube face's base to the next */
static uint32_t cube_face_bytes(const struct tex *t, unsigned int levels)
{
	uint32_t bytes = 0;
	unsigned int pw, ph;

	for (unsigned int l = 0; l < levels; l++) {
		level_units(t, l, &pw, &ph);
		bytes += pw * ph * t->bytes;
	}
	if (levels == 1)
		return bytes;
	if (bytes < CUBE_PACK_CHAIN_BYTES)
		return (bytes + CUBE_PACKED_FACE_ALIGN - 1) / CUBE_PACKED_FACE_ALIGN * CUBE_PACKED_FACE_ALIGN;
	return (bytes + CUBE_FACE_CHAIN_ALIGN - 1) / CUBE_FACE_CHAIN_ALIGN * CUBE_FACE_CHAIN_ALIGN;
}

/*
 * GL's face selection (the ES 2.0 spec's table 3.21): the major axis, then s and t on the
 * face from sc/|ma| and tc/|ma|. The derivatives follow on that face (the quotient rule),
 * whatever face the quad's neighbors fall on; a read with its quad's directions takes
 * cube_quad_derivs()'s instead.
 */
/* the face pick's magnitude: |v| with its mantissa cut to CUBE_SELECT_MANTISSA_BITS (a model: the
 * tablet tells 2^-12 apart and not 2^-16) */
static float select_mag(float v)
{
	uint32_t b;

	memcpy(&b, &v, sizeof(b));
	b &= ~F32_SIGN_FLAG & ~(uint32_t)GENMASK(F32_MANTISSA_BITS - CUBE_SELECT_MANTISSA_BITS - 1, 0);
	memcpy(&v, &b, sizeof(v));
	return v;
}

static unsigned int cube_face(const struct sgxemu_tex_coord *in, struct sgxemu_tex_coord *out)
{
	float x = in->u, y = in->v, z = in->r;
	/* the major axis is picked from magnitudes of CUBE_SELECT_MANTISSA_BITS (a tablet run, 2026-12-24:
	 * our driver's seamless filter, whose samples across an edge push a minor axis past the
	 * major one, passes 48 of 50 cube cases on the tablet with a push of 2^-12, 2 with 2^-16) */
	float ax = select_mag(x), ay = select_mag(y), az = select_mag(z);
	/* sc, tc and ma as (coefficient, component): component 0 x, 1 y, 2 z */
	int sc_k, tc_k, ma_k;
	float sc_sign, tc_sign;
	unsigned int face;
	const float comp[3] = { x, y, z };
	const float dx[3] = { in->dudx, in->dvdx, in->drdx };
	const float dy[3] = { in->dudy, in->dvdy, in->drdy };

	/* a tie goes to z, then y (the tablet's images of that run, matched pixel for pixel) */
	if (az >= ax && az >= ay) {
		face = z >= 0.0f ? CUBE_FACE_VAL_POS_Z : CUBE_FACE_VAL_NEG_Z;
		sc_k = 0; sc_sign = z >= 0.0f ? 1.0f : -1.0f;
		tc_k = 1; tc_sign = -1.0f;
		ma_k = 2;
	} else if (ay >= ax) {
		face = y >= 0.0f ? CUBE_FACE_VAL_POS_Y : CUBE_FACE_VAL_NEG_Y;
		sc_k = 0; sc_sign = 1.0f;
		tc_k = 2; tc_sign = y >= 0.0f ? 1.0f : -1.0f;
		ma_k = 1;
	} else {
		face = x >= 0.0f ? CUBE_FACE_VAL_POS_X : CUBE_FACE_VAL_NEG_X;
		sc_k = 2; sc_sign = x >= 0.0f ? -1.0f : 1.0f;
		tc_k = 1; tc_sign = -1.0f;
		ma_k = 0;
	}
	{
		float ma = fabsf(comp[ma_k]), sg = comp[ma_k] >= 0.0f ? 1.0f : -1.0f;
		float sc = sc_sign * comp[sc_k], tc = tc_sign * comp[tc_k];
		float m2 = ma * ma;

		*out = *in;
		out->cube = false;
		if (ma == 0.0f) {
			out->u = out->v = CUBE_HALF;
			out->derivs = false;
			return face;
		}
		out->u = CUBE_HALF * (sc / ma + 1.0f);
		out->v = CUBE_HALF * (tc / ma + 1.0f);
		/* d(sc/ma) = (dsc * ma - sc * dma) / ma^2, |ma|'s derivative its sign times ma's */
		out->dudx = CUBE_HALF * (sc_sign * dx[sc_k] * ma - sc * sg * dx[ma_k]) / m2;
		out->dvdx = CUBE_HALF * (tc_sign * dx[tc_k] * ma - tc * sg * dx[ma_k]) / m2;
		out->dudy = CUBE_HALF * (sc_sign * dy[sc_k] * ma - sc * sg * dy[ma_k]) / m2;
		out->dvdy = CUBE_HALF * (tc_sign * dy[tc_k] * ma - tc * sg * dy[ma_k]) / m2;
	}
	return face;
}

/* the face coordinates (0 to 1) of direction @d on @face (the same table as cube_face()),
 * whichever face @d itself falls on */
static void face_uv(unsigned int face, const float d[SGXEMU_CUBE_DIR_COMPS], float *u, float *v)
{
	float x = d[0], y = d[1], z = d[2], sc, tc, ma;

	switch (face) {
	case CUBE_FACE_VAL_POS_X: sc = -z; tc = -y; ma = x; break;
	case CUBE_FACE_VAL_NEG_X: sc = z;  tc = -y; ma = x; break;
	case CUBE_FACE_VAL_POS_Y: sc = x;  tc = z;  ma = y; break;
	case CUBE_FACE_VAL_NEG_Y: sc = x;  tc = -z; ma = y; break;
	case CUBE_FACE_VAL_POS_Z: sc = x;  tc = -y; ma = z; break;
	default:                  sc = -x; tc = -y; ma = z; break;
	}
	ma = fabsf(ma);
	*u = ma != 0.0f ? CUBE_HALF * (sc / ma + 1.0f) : CUBE_HALF;
	*v = ma != 0.0f ? CUBE_HALF * (tc / ma + 1.0f) : CUBE_HALF;
}

/*
 * A cube read's derivatives (hardware, our driver on the tablet: emulator probe 12,
 * 2026-12-23, sgx_cubecorner): one level for the quad, from its first pixel (the upper left
 * in memory). That pixel's direction picks the face; it and the pixels right of it and below
 * it are each taken onto that face, and the differences of their face coordinates are the
 * derivatives. Where the quad's first pixel is a helper past a face's corner, its face is
 * another face, and the read picks the next level up: of the 72 views of each face over
 * 4, 8 and 16 px at four offsets, exactly the 18 whose upper-left (in GL) pixel was alone in
 * its quad read one level coarser, and this rule gives those 18 and no others.
 */
static void cube_quad_derivs(const struct sgxemu_tex_coord *in, struct sgxemu_tex_coord *out)
{
	struct sgxemu_tex_coord d = { 0 }, f;
	float u00, v00, u10, v10, u01, v01;
	unsigned int face;

	d.u = in->dir00[0];
	d.v = in->dir00[1];
	d.r = in->dir00[2];
	face = cube_face(&d, &f);
	face_uv(face, in->dir00, &u00, &v00);
	face_uv(face, in->dir10, &u10, &v10);
	face_uv(face, in->dir01, &u01, &v01);
	out->derivs = true;
	out->dudx = u10 - u00;
	out->dvdx = v10 - v00;
	out->dudy = u01 - u00;
	out->dvdy = v01 - v00;
}

int sgxemu_tex544_sample(struct sgxemu *e, unsigned int core,
			 const uint32_t words[SGXEMU_PDS_DOUTT_WORDS], const struct sgxemu_tex_coord *tc,
			 float c[SGXEMU_TEX_CHANNELS])
{
	struct tex t;
	unsigned int levels = 1;
	float lod = 0.0f;
	bool mag_lin, min_lin;

	struct sgxemu_tex_coord face_tc;

	if (parse(e, words, &t))
		return -1;
	t.req = tc->vertex ? SGXEMU_REQ_TA : SGXEMU_REQ_3D;
	if (t.cube != tc->cube) {
		sgxemu_fail(e, "texture: a %s read of a %s texture", tc->cube ? "cube" : "2D",
			    t.cube ? "cube" : "2D");
		return -1;
	}
	mag_lin = t.t0 & T0_MAG_LINEAR_FLAG;
	min_lin = t.layout == T1_LAYOUT_VAL_STRIDED ? mag_lin : (t.t0 & T0_MIN_LINEAR_FLAG) != 0;
	if (t.mips)
		levels = log2u(t.pw > t.ph ? t.pw : t.ph) + 1;
	if (levels > TEX_LEVELS_MAX)
		levels = TEX_LEVELS_MAX;
	if (t.cube) {
		unsigned int face = cube_face(tc, &face_tc);

		if (tc->quad_dirs && tc->derivs && !tc->lod_known)
			cube_quad_derivs(tc, &face_tc);

		t.face0 = t.base;
		t.face_bytes = cube_face_bytes(&t, levels);
		t.face = (int)face;
		t.base += face * t.face_bytes;
		/* each face wraps as T0 says, within the face (texture.vertex.cube.wrap passes
		 * on the tablet with the driver's repeat words) */
		tc = &face_tc;
	}
	if (tc->lod_known) {
		lod = tc->lod;
	} else if (tc->derivs) {
		/* an NPOT 2D mipmap's LOD is the padded size's (hardware 2026-12-21, npotseam: a
		 * NEAREST_MIPMAP_LINEAR read of 63 x 57 mixes the next level in by about
		 * log2(64 / 57) more than GL along t; our driver's sgx_compiler.h SGX_NPOT_LOD) */
		const bool padded = t.mips && !t.cube;
		const float lw = (float)(padded ? t.pw : t.w), lh = (float)(padded ? t.ph : t.h);
		float sx = hypotf(tc->dudx * lw, tc->dvdx * lh);
		float sy = hypotf(tc->dudy * lw, tc->dvdy * lh);
		float s = sx > sy ? sx : sy;

		lod = s > 0.0f ? log2f(s) : -INFINITY;
	}
	lod += tc->bias;
	if (lod <= 0.0f || levels == 1) {
		/* magnified (or one level): the magnification filter at level 0, minified the min one */
		return filter(e, core, &t, 0, lod <= 0.0f ? mag_lin : min_lin, tc->u, tc->v, c);
	}
	if (lod > (float)(levels - 1))
		lod = (float)(levels - 1);
	if (!(t.t0 & T0_MIP_LINEAR_FLAG))
		return filter(e, core, &t, (unsigned int)floorf(lod + TEX_CENTER), min_lin, tc->u, tc->v, c);
	{
		unsigned int l0 = (unsigned int)floorf(lod), l1 = l0 + 1 < levels ? l0 + 1 : l0;
		float a = lod - (float)l0, c0[SGXEMU_TEX_CHANNELS], c1[SGXEMU_TEX_CHANNELS];

		if (filter(e, core, &t, l0, min_lin, tc->u, tc->v, c0) ||
		    filter(e, core, &t, l1, min_lin, tc->u, tc->v, c1))
			return -1;
		for (unsigned int k = 0; k < SGXEMU_TEX_CHANNELS; k++)
			c[k] = c0[k] * (1.0f - a) + c1[k] * a;
	}
	return 0;
}

uint32_t sgxemu_tex544_pack_u8(const float c[SGXEMU_TEX_CHANNELS])
{
	uint32_t v = 0;

	for (unsigned int k = 0; k < SGXEMU_TEX_CHANNELS; k++) {
		float x = c[k] < 0.0f ? 0.0f : c[k] > 1.0f ? 1.0f : c[k];

		v |= ((uint32_t)lrintf(x * U8_MAX_VAL) & BYTE_MASK) << (BYTE_BITS * k);
	}
	return v;
}

bool sgxemu_tex544_normalized(const uint32_t words[SGXEMU_PDS_DOUTT_WORDS])
{
	return words[TEX_WORD_T3] & T3_NORMALIZED_FLAG;
}

float sgxemu_tex544_float_scale(const uint32_t words[SGXEMU_PDS_DOUTT_WORDS])
{
	return sgxemu_tex544_normalized(words) ? 1.0f : U8_MAX_VAL;
}

/* an F32 as an F16's bits, rounded to nearest even (no denormals kept: they flush to 0) */
#define F32_EXP_BIAS			127
#define F16_EXP_BIAS			15
#define F16_EXP_MAX			31
#define F32_MANT_BITS			23
#define F16_MANT_BITS			10
#define F16_SIGN_SHIFT			15
#define F16_INF_BITS			0x7c00u
#define F16_NAN_BITS			0x7e00u
#define F32_SIGN_SHIFT			31
#define F32_EXP_MASK			GENMASK(30, 23)
#define F32_MANT_MASK			GENMASK(22, 0)
#define F32_EXP_ALL			255
#define F16_HALF_BITS			16

static uint16_t f16_bits(float f)
{
	uint32_t u, mant, sign;
	int exp;

	memcpy(&u, &f, sizeof(u));
	sign = (u >> F32_SIGN_SHIFT) << F16_SIGN_SHIFT;
	exp = (int)FIELD_GET(F32_EXP_MASK, u);
	mant = u & F32_MANT_MASK;
	if (exp == F32_EXP_ALL)
		return (uint16_t)(sign | (mant ? F16_NAN_BITS : F16_INF_BITS));
	exp = exp - F32_EXP_BIAS + F16_EXP_BIAS;
	if (exp <= 0)
		return (uint16_t)sign;
	{
		uint32_t shift = F32_MANT_BITS - F16_MANT_BITS;
		uint32_t m = mant >> shift, rest = mant & ((1u << shift) - 1), half = 1u << (shift - 1);
		uint32_t v = ((uint32_t)exp << F16_MANT_BITS) | m;

		if (rest > half || (rest == half && (m & 1)))
			v++;
		if (v >= ((uint32_t)F16_EXP_MAX << F16_MANT_BITS))
			return (uint16_t)(sign | F16_INF_BITS);
		return (uint16_t)(sign | v);
	}
}

void sgxemu_tex544_put(const uint32_t words[SGXEMU_PDS_DOUTT_WORDS], const float c[SGXEMU_TEX_CHANNELS],
		       unsigned int regs, uint32_t *out)
{
	float scale = sgxemu_tex544_float_scale(words);

	switch (regs) {
	case SGXEMU_TEX_RET_F16_REGS:
		for (unsigned int k = 0; k < SGXEMU_TEX_RET_F16_REGS; k++)
			out[k] = (uint32_t)f16_bits(c[2 * k] * scale) |
				 (uint32_t)f16_bits(c[2 * k + 1] * scale) << F16_HALF_BITS;
		return;
	case SGXEMU_TEX_RET_F32_REGS:
		for (unsigned int k = 0; k < SGXEMU_TEX_RET_F32_REGS; k++) {
			float f = c[k] * scale;

			memcpy(&out[k], &f, sizeof(f));
		}
		return;
	default:
		out[0] = sgxemu_tex544_pack_u8(c);
		return;
	}
}
