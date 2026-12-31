// SPDX-License-Identifier: MIT
/* Copyright © 2026 Joseph Telaak */

/*
 * The SGX545's texture unit: the four texture words (docs/STATE.md section 5,
 * mesa/src/sgx/csbgen/tex.xml), the texel layouts (docs/TEX.md section 1), cube maps
 * (TEX.md section 8) and the shadow compare (TEX.md section 15). sgx544_tex.c can't serve:
 * the SGX544's format codes and T3 differ.
 *
 * model, where the docs are silent:
 *  - 0x0c BGRA8888 holds B, G, R, A bytes and 0x0d RGBA8888 R, G, B, A (STATE.md names
 *    them from their uses, not a measured order);
 *  - T3 b16-17 is the return form for every format: 0 the format's own (one U8 register;
 *    the F32 depth format's one F32), 1 U8, 2 F16, 3 F32 (TEX.md 15 has it for the compare;
 *    the plain samples' 00800800 and 01028800 fit it); an F32 return is R, G, B, A;
 *  - level selection is GL's: rho the longer of the two screen axes' footprints, the
 *    level floor(lambda + 0.5) (STATE.md T0 b21-26), LINEAR between floor(lambda) and the
 *    next; lambda at or below 0 magnifies at level 0;
 *  - a strided surface filters with T0 b12 alone and has no mipmaps; CLAMP is clamp to edge
 *    and wrap codes 3-7 clamp too;
 *  - a cube read picks its face by GL's major axis and clamps at the face's edges (the
 *    seamless taps are the shader's, TEX.md 8); its level comes from the quad's
 *    directions projected on that face;
 *  - the texel's position is exact float arithmetic: the TPU's subtexel precision is not
 *    measured.
 * Not modeled: volume textures (layout 1), mipmapped linear textures (layout 3 with
 * mipmaps locks the hardware, TEX.md 1), the formats tex.xml doesn't list, and T0 b30.
 */
#include <math.h>
#include <string.h>

#include "sgx545_3d.h"

/* T0 (STATE.md section 5) */
#define T0_WRAP_R_MASK			GENMASK(2, 0)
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
#define T0_NO_MIPMAPS_SHIFT		18
#define T0_NO_MIPMAPS_FLAG		BIT(T0_NO_MIPMAPS_SHIFT)
#define T0_LOD_BIAS_MASK		GENMASK(26, 21)
#define   T0_LOD_BIAS_VAL_NONE		63
#define T0_LOD_BIAS_STEPS		8.0f	/* 1/8 levels */
/* a strided surface's T0 (TEX.md section 3): (pitch - 1) in 32-bit words */
#define T0_STRIDED_PITCH_LO_MASK	GENMASK(11, 9)
#define T0_STRIDED_PITCH_HI_MASK	GENMASK(26, 17)
#define T0_STRIDED_PITCH_LO_BITS	3
/* T1 */
#define T1_HEIGHT_MASK			GENMASK(11, 0)
#define T1_WIDTH_MASK			GENMASK(23, 12)
#define T1_FORMAT_MASK			GENMASK(28, 24)
#define   T1_FORMAT_VAL_RGBA4444	0x02	/* stored ARGB4444 */
#define   T1_FORMAT_VAL_RGBA5551	0x04	/* stored ARGB1555 */
#define   T1_FORMAT_VAL_RGB565		0x05
#define   T1_FORMAT_VAL_BGRA8888	0x0c
#define   T1_FORMAT_VAL_RGBA8888	0x0d
#define   T1_FORMAT_VAL_F32		0x12	/* a depth: one channel, not filtered */
#define   T1_FORMAT_VAL_A8		0x19
#define   T1_FORMAT_VAL_L8		0x1a
#define   T1_FORMAT_VAL_LA88		0x1b
#define T1_LAYOUT_MASK			GENMASK(31, 29)
#define   T1_LAYOUT_VAL_TWIDDLED	0
#define   T1_LAYOUT_VAL_VOLUME		1
#define   T1_LAYOUT_VAL_CUBE		2
#define   T1_LAYOUT_VAL_LINEAR		3
#define   T1_LAYOUT_VAL_STRIDED		6
/* T3 */
#define T3_RET_MASK			GENMASK(17, 16)
#define   T3_RET_VAL_OWN		0
#define   T3_RET_VAL_U8			1
#define   T3_RET_VAL_F16		2
#define   T3_RET_VAL_F32		3
#define T3_COMPARE_MASK			GENMASK(31, 29)
#define   T3_COMPARE_VAL_NEVER		0
#define   T3_COMPARE_VAL_GREATER	1
#define   T3_COMPARE_VAL_EQUAL		2
#define   T3_COMPARE_VAL_GEQUAL		3
#define   T3_COMPARE_VAL_LESS		4
#define   T3_COMPARE_VAL_LEQUAL		5
#define   T3_COMPARE_VAL_NOTEQUAL	6
#define T3_WORD				3
/* texel fields */
#define TX_565_R_MASK			GENMASK(15, 11)
#define TX_565_G_MASK			GENMASK(10, 5)
#define TX_565_B_MASK			GENMASK(4, 0)
#define TX_4444_A_MASK			GENMASK(15, 12)
#define TX_4444_R_MASK			GENMASK(11, 8)
#define TX_4444_G_MASK			GENMASK(7, 4)
#define TX_4444_B_MASK			GENMASK(3, 0)
#define TX_1555_A_MASK			GENMASK(15, 15)
#define TX_1555_R_MASK			GENMASK(14, 10)
#define TX_1555_G_MASK			GENMASK(9, 5)
#define TX_1555_B_MASK			GENMASK(4, 0)
#define TX_BYTE0_MASK			GENMASK(7, 0)
#define TX_BYTE1_MASK			GENMASK(15, 8)
#define TX_BYTE2_MASK			GENMASK(23, 16)
#define TX_BYTE3_MASK			GENMASK(31, 24)
/* the U8 return: B, G, R, A in bytes 0-3 (ISA.md hw 1c: hwt_smp's 0x80102040); F16: R | G,
 * then B | A, the low half first (the same run) */
#define RET_U8_B_MASK			TX_BYTE0_MASK
#define RET_U8_G_MASK			TX_BYTE1_MASK
#define RET_U8_R_MASK			TX_BYTE2_MASK
#define RET_U8_A_MASK			TX_BYTE3_MASK
#define RET_F16_LO_MASK			GENMASK(15, 0)
#define RET_F16_HI_MASK			GENMASK(31, 16)
#define U8_MAX				255.0f
/* the twiddled layout: square tiles of min(w, h, 16), Morton with y in the lowest bit */
#define TWIDDLE_TILE_MAX		16
#define TWIDDLE_COORD_BITS		16
/* cube faces (TEX.md 8): packed under 0x200 bytes on 4, else on 0x800 */
#define CUBE_FACES			6
#define CUBE_PACK_LIMIT_BYTES		0x200
#define CUBE_PACK_ALIGN_BYTES		4
#define CUBE_FACE_ALIGN_BYTES		0x800
#define LEVELS_MAX			13	/* 12-bit sizes: 4096 down to 1 */
#define TEXEL_BYTES_MAX			4
/* model: the TPU's requestor bit is the SGX544's ISP's */
#define TEX_BIF_REQ_SHIFT		SGX544_BIF_REQ_ISP_SHIFT
/* F32 to F16 */
#define F32_EXP_MASK			GENMASK(30, 23)
#define F32_MANT_MASK			GENMASK(22, 0)
#define F32_SIGN_MASK			GENMASK(31, 31)
#define F32_EXP_BIAS			127
#define F32_MANT_BITS			23
#define F16_EXP_BIAS			15
#define F16_MANT_BITS			10
#define F16_SIGN_SHIFT			15
#define F16_EXP_SHIFT			10
#define F16_EXP_MAX			31
#define F16_INF_RAW			0x7c00u
#define F16_NAN_RAW			0x7e00u
#define F32_HIDDEN_SHIFT		23

struct tex {
	uint32_t w[SGXEMU_PDS_DOUTT_WORDS];
	unsigned int width, height, layout, format, bpp;
	uint32_t base;
	bool vertex;
};

static unsigned int format_bytes(unsigned int format)
{
	switch (format) {
	case T1_FORMAT_VAL_BGRA8888:
	case T1_FORMAT_VAL_RGBA8888:
	case T1_FORMAT_VAL_F32:
		return 4;
	case T1_FORMAT_VAL_RGBA4444:
	case T1_FORMAT_VAL_RGBA5551:
	case T1_FORMAT_VAL_RGB565:
	case T1_FORMAT_VAL_LA88:
		return 2;
	case T1_FORMAT_VAL_A8:
	case T1_FORMAT_VAL_L8:
		return 1;
	}
	return 0;
}

static bool pot(unsigned int v)
{
	return v && !(v & (v - 1));
}

static unsigned int level_dim(unsigned int v, unsigned int l)
{
	return v >> l ? v >> l : 1;
}

uint32_t sgxemu_tex545_twiddle(unsigned int x, unsigned int y, unsigned int w, unsigned int h)
{
	unsigned int t = w < h ? w : h;
	uint32_t i = 0;

	if (t > TWIDDLE_TILE_MAX)
		t = TWIDDLE_TILE_MAX;
	if (!t)
		return 0;
	for (unsigned int k = 0; k < TWIDDLE_COORD_BITS && (1u << k) < t; k++)
		i |= ((y % t) >> k & 1u) << (2 * k) | ((x % t) >> k & 1u) << (2 * k + 1);
	return i + t * t * ((y / t) * (w / t) + x / t);
}

static uint32_t level_bytes(const struct tex *t, unsigned int l)
{
	return level_dim(t->width, l) * level_dim(t->height, l) * t->bpp;
}

static unsigned int max_level(const struct tex *t)
{
	unsigned int l = 0;

	while (l + 1 < LEVELS_MAX && (level_dim(t->width, l) > 1 || level_dim(t->height, l) > 1))
		l++;
	return l;
}

static bool mipmapped(const struct tex *t)
{
	return t->layout != T1_LAYOUT_VAL_STRIDED && !(t->w[0] & T0_NO_MIPMAPS_FLAG);
}

/* where face @f's chain starts: faces are a chain apart, packed or on 0x800 (TEX.md 8);
 * without mipmapping the sampler spaces them by level 0 alone, with no 0x800 grid (a
 * 16x16 RGBA cube's six 0x400 faces in 0x1800 bytes) */
static uint32_t face_offset(const struct tex *t, unsigned int f)
{
	uint32_t chain = 0, align;

	if (!mipmapped(t))
		return f * level_bytes(t, 0);
	for (unsigned int l = 0; l <= max_level(t); l++)
		chain += level_bytes(t, l);
	align = chain < CUBE_PACK_LIMIT_BYTES ? CUBE_PACK_ALIGN_BYTES : CUBE_FACE_ALIGN_BYTES;
	return f * ((chain + align - 1) / align * align);
}

static uint32_t strided_pitch_bytes(const struct tex *t)
{
	uint32_t words = (FIELD_GET(T0_STRIDED_PITCH_HI_MASK, t->w[0]) << T0_STRIDED_PITCH_LO_BITS |
			  FIELD_GET(T0_STRIDED_PITCH_LO_MASK, t->w[0])) + 1;

	return words * sizeof(uint32_t);
}

static float u8f(uint32_t v, uint32_t mask)
{
	return (float)FIELD_GET(mask, v) / (float)FIELD_GET(mask, mask);
}

/* the texel at (@x, @y) of level @l, face @f, into R, G, B, A */
static int texel(struct sgxemu *e, unsigned int core, const struct tex *t, unsigned int l,
		 unsigned int f, unsigned int x, unsigned int y, float c[SGXEMU_TEX_CHANNELS])
{
	unsigned int wl = level_dim(t->width, l), hl = level_dim(t->height, l);
	uint32_t at = t->base, v = 0;
	uint8_t b[TEXEL_BYTES_MAX] = { 0 };

	for (unsigned int k = 0; k < l; k++)
		at += level_bytes(t, k);
	switch (t->layout) {
	case T1_LAYOUT_VAL_CUBE:
		at += face_offset(t, f);
		/* fallthrough */
	case T1_LAYOUT_VAL_TWIDDLED:
		at += sgxemu_tex545_twiddle(x, y, wl, hl) * t->bpp;
		break;
	case T1_LAYOUT_VAL_LINEAR:
		/* rows padded to 8 texels (TEX.md 1) */
		at += (y * ((wl + 7) / 8 * 8) + x) * t->bpp;
		break;
	default:
		at += y * strided_pitch_bytes(t) + x * t->bpp;
		break;
	}
	if (sgxemu_mmu_read(e, core, t->vertex ? SGXEMU_REQ_TA : SGXEMU_REQ_3D, TEX_BIF_REQ_SHIFT,
			    at, b, t->bpp)) {
		/* the whole state, to tell a model address bug from an unmapped texture (#821) */
		sgxemu_fail(e, "texture: the texel at 0x%08x faulted: base 0x%08x %ux%u layout %u "
			    "format %u level %u face %u (%u,%u), T %08x %08x %08x %08x", at, t->base,
			    t->width, t->height, t->layout, t->format, l, f, x, y, t->w[0], t->w[1],
			    t->w[2], t->w[3]);
		return -1;
	}
	memcpy(&v, b, t->bpp);
	switch (t->format) {
	case T1_FORMAT_VAL_RGBA8888:
		c[0] = u8f(v, TX_BYTE0_MASK);
		c[1] = u8f(v, TX_BYTE1_MASK);
		c[2] = u8f(v, TX_BYTE2_MASK);
		c[3] = u8f(v, TX_BYTE3_MASK);
		break;
	case T1_FORMAT_VAL_BGRA8888:
		c[0] = u8f(v, TX_BYTE2_MASK);
		c[1] = u8f(v, TX_BYTE1_MASK);
		c[2] = u8f(v, TX_BYTE0_MASK);
		c[3] = u8f(v, TX_BYTE3_MASK);
		break;
	case T1_FORMAT_VAL_RGB565:
		c[0] = u8f(v, TX_565_R_MASK);
		c[1] = u8f(v, TX_565_G_MASK);
		c[2] = u8f(v, TX_565_B_MASK);
		c[3] = 1.0f;
		break;
	case T1_FORMAT_VAL_RGBA4444:
		c[0] = u8f(v, TX_4444_R_MASK);
		c[1] = u8f(v, TX_4444_G_MASK);
		c[2] = u8f(v, TX_4444_B_MASK);
		c[3] = u8f(v, TX_4444_A_MASK);
		break;
	case T1_FORMAT_VAL_RGBA5551:
		c[0] = u8f(v, TX_1555_R_MASK);
		c[1] = u8f(v, TX_1555_G_MASK);
		c[2] = u8f(v, TX_1555_B_MASK);
		c[3] = u8f(v, TX_1555_A_MASK);
		break;
	case T1_FORMAT_VAL_A8:
		c[0] = c[1] = c[2] = 0.0f;
		c[3] = u8f(v, TX_BYTE0_MASK);
		break;
	case T1_FORMAT_VAL_L8:
		c[0] = c[1] = c[2] = u8f(v, TX_BYTE0_MASK);
		c[3] = 1.0f;
		break;
	case T1_FORMAT_VAL_LA88:
		c[0] = c[1] = c[2] = u8f(v, TX_BYTE0_MASK);
		c[3] = u8f(v, TX_BYTE1_MASK);
		break;
	default:
		memcpy(&c[0], &v, sizeof(float));
		c[1] = c[2] = 0.0f;
		c[3] = 1.0f;
		break;
	}
	return 0;
}

static int wrap(int i, int n, unsigned int mode)
{
	int m;

	switch (mode) {
	case T0_WRAP_VAL_REPEAT:
		return ((i % n) + n) % n;
	case T0_WRAP_VAL_MIRROR:
		m = ((i % (2 * n)) + 2 * n) % (2 * n);
		return m < n ? m : 2 * n - 1 - m;
	}
	return i < 0 ? 0 : i >= n ? n - 1 : i;
}

/* level @l at (@u, @v), nearest or bilinear */
static int sample_level(struct sgxemu *e, unsigned int core, const struct tex *t, unsigned int l,
			unsigned int f, float u, float v, bool linear, float c[SGXEMU_TEX_CHANNELS])
{
	int wl = (int)level_dim(t->width, l), hl = (int)level_dim(t->height, l);
	unsigned int ws = FIELD_GET(T0_WRAP_S_MASK, t->w[0]);
	unsigned int wt = FIELD_GET(T0_WRAP_T_MASK, t->w[0]);
	float fu = u * (float)wl, fv = v * (float)hl;

	if (t->layout == T1_LAYOUT_VAL_CUBE)
		ws = wt = T0_WRAP_VAL_CLAMP;
	if (!linear) {
		return texel(e, core, t, l, f, (unsigned int)wrap((int)floorf(fu), wl, ws),
			     (unsigned int)wrap((int)floorf(fv), hl, wt), c);
	}
	{
		float x = fu - 0.5f, y = fv - 0.5f, x0 = floorf(x), y0 = floorf(y);
		float a = x - x0, b = y - y0;
		float tap[4][SGXEMU_TEX_CHANNELS];

		for (unsigned int k = 0; k < 4; k++) {
			int xi = (int)x0 + (int)(k % 2), yi = (int)y0 + (int)(k / 2);

			if (texel(e, core, t, l, f, (unsigned int)wrap(xi, wl, ws),
				  (unsigned int)wrap(yi, hl, wt), tap[k]))
				return -1;
		}
		for (unsigned int ch = 0; ch < SGXEMU_TEX_CHANNELS; ch++)
			c[ch] = (tap[0][ch] * (1.0f - a) + tap[1][ch] * a) * (1.0f - b) +
				(tap[2][ch] * (1.0f - a) + tap[3][ch] * a) * b;
	}
	return 0;
}

/* GL's cube face for direction (@x, @y, @z): the face and (s, t) in [0, 1] on it */
static unsigned int cube_face(float x, float y, float z, float *s, float *t)
{
	float ax = fabsf(x), ay = fabsf(y), az = fabsf(z), sc, tc, ma;
	unsigned int f;

	if (ax >= ay && ax >= az) {
		f = x >= 0.0f ? 0 : 1;
		sc = x >= 0.0f ? -z : z;
		tc = -y;
		ma = ax;
	} else if (ay >= az) {
		f = y >= 0.0f ? 2 : 3;
		sc = x;
		tc = y >= 0.0f ? z : -z;
		ma = ay;
	} else {
		f = z >= 0.0f ? 4 : 5;
		sc = z >= 0.0f ? x : -x;
		tc = -y;
		ma = az;
	}
	if (ma == 0.0f)
		ma = 1.0f;
	*s = 0.5f * (sc / ma + 1.0f);
	*t = 0.5f * (tc / ma + 1.0f);
	return f;
}

/* the same projection on face @f, whatever its major axis */
static void cube_on_face(unsigned int f, const float d[SGXEMU_CUBE_DIR_COMPS], float *s, float *t)
{
	float sc, tc, ma;

	switch (f) {
	case 0: sc = -d[2]; tc = -d[1]; ma = d[0]; break;
	case 1: sc = d[2]; tc = -d[1]; ma = -d[0]; break;
	case 2: sc = d[0]; tc = d[2]; ma = d[1]; break;
	case 3: sc = d[0]; tc = -d[2]; ma = -d[1]; break;
	case 4: sc = d[0]; tc = -d[1]; ma = d[2]; break;
	default: sc = -d[0]; tc = -d[1]; ma = -d[2]; break;
	}
	if (ma == 0.0f)
		ma = 1.0f;
	*s = 0.5f * (sc / fabsf(ma) + 1.0f);
	*t = 0.5f * (tc / fabsf(ma) + 1.0f);
}

static bool decode(const uint32_t words[SGXEMU_PDS_DOUTT_WORDS], bool vertex, struct tex *t)
{
	memcpy(t->w, words, sizeof(t->w));
	t->width = FIELD_GET(T1_WIDTH_MASK, words[1]) + 1;
	t->height = FIELD_GET(T1_HEIGHT_MASK, words[1]) + 1;
	t->layout = FIELD_GET(T1_LAYOUT_MASK, words[1]);
	t->format = FIELD_GET(T1_FORMAT_MASK, words[1]);
	t->bpp = format_bytes(t->format);
	t->base = words[2];
	t->vertex = vertex;
	return t->bpp != 0;
}

bool sgxemu_tex545_cube(const uint32_t words[SGXEMU_PDS_DOUTT_WORDS])
{
	return FIELD_GET(T1_LAYOUT_MASK, words[1]) == T1_LAYOUT_VAL_CUBE;
}

int sgxemu_tex545_sample(struct sgxemu *e, unsigned int core,
			 const uint32_t words[SGXEMU_PDS_DOUTT_WORDS],
			 const struct sgxemu_tex_coord *tc, float c[SGXEMU_TEX_CHANNELS])
{
	struct tex t;
	float u = tc->u, v = tc->v, lambda = -INFINITY;
	float dudx = tc->dudx, dvdx = tc->dvdx, dudy = tc->dudy, dvdy = tc->dvdy;
	unsigned int f = 0, top;
	bool cube, have_derivs = tc->derivs;

	if (!decode(words, tc->vertex, &t)) {
		sgxemu_fail(e, "texture: format 0x%02x is not modeled", t.format);
		return -1;
	}
	switch (t.layout) {
	case T1_LAYOUT_VAL_TWIDDLED:
	case T1_LAYOUT_VAL_CUBE:
		if (!pot(t.width) || !pot(t.height)) {
			sgxemu_fail(e, "texture: a twiddled %ux%u texture is not modeled", t.width,
				    t.height);
			return -1;
		}
		break;
	case T1_LAYOUT_VAL_LINEAR:
		if (mipmapped(&t)) {
			sgxemu_fail(e, "texture: a mipmapped linear texture is not modeled");
			return -1;
		}
		break;
	case T1_LAYOUT_VAL_STRIDED:
		break;
	default:
		sgxemu_fail(e, "texture: layout %u is not modeled", t.layout);
		return -1;
	}
	cube = t.layout == T1_LAYOUT_VAL_CUBE;
	if (cube) {
		f = cube_face(tc->u, tc->v, tc->r, &u, &v);
		have_derivs = tc->quad_dirs;
		if (have_derivs) {
			float s0, t0, s1, t1, s2, t2;

			cube_on_face(f, tc->dir00, &s0, &t0);
			cube_on_face(f, tc->dir10, &s1, &t1);
			cube_on_face(f, tc->dir01, &s2, &t2);
			dudx = s1 - s0;
			dvdx = t1 - t0;
			dudy = s2 - s0;
			dvdy = t2 - t0;
		}
	}
	if (tc->lod_known) {
		lambda = tc->lod;
	} else if (have_derivs && !tc->vertex) {
		float rx = hypotf(dudx * (float)t.width, dvdx * (float)t.height);
		float ry = hypotf(dudy * (float)t.width, dvdy * (float)t.height);
		float rho = rx > ry ? rx : ry;

		if (rho > 0.0f)
			lambda = log2f(rho);
	} else {
		lambda = 0.0f;	/* model: no derivatives (a vertex read): level 0 */
	}
	if (t.layout != T1_LAYOUT_VAL_STRIDED)
		lambda += ((float)FIELD_GET(T0_LOD_BIAS_MASK, t.w[0]) - T0_LOD_BIAS_VAL_NONE) /
			  T0_LOD_BIAS_STEPS;
	lambda += tc->bias;
	/* the depth format is never filtered (TEX.md 15) */
	if (t.format == T1_FORMAT_VAL_F32)
		return sample_level(e, core, &t, 0, f, u, v, false, c);
	if (lambda <= 0.0f || !mipmapped(&t)) {
		bool mag = lambda <= 0.0f || t.layout == T1_LAYOUT_VAL_STRIDED;

		return sample_level(e, core, &t, 0, f, u, v,
				    t.w[0] & (mag ? T0_MAG_LINEAR_FLAG : T0_MIN_LINEAR_FLAG), c);
	}
	top = max_level(&t);
	if (t.w[0] & T0_MIP_LINEAR_FLAG) {
		float lf = floorf(lambda), a = lambda - lf, c1[SGXEMU_TEX_CHANNELS];
		unsigned int l0 = lf >= (float)top ? top : (unsigned int)lf;
		unsigned int l1 = l0 + 1 > top ? top : l0 + 1;
		bool lin = t.w[0] & T0_MIN_LINEAR_FLAG;

		if (sample_level(e, core, &t, l0, f, u, v, lin, c) ||
		    sample_level(e, core, &t, l1, f, u, v, lin, c1))
			return -1;
		for (unsigned int ch = 0; ch < SGXEMU_TEX_CHANNELS; ch++)
			c[ch] = c[ch] * (1.0f - a) + c1[ch] * a;
		return 0;
	}
	{
		float lr = floorf(lambda + 0.5f);
		unsigned int l = lr >= (float)top ? top : (unsigned int)lr;

		return sample_level(e, core, &t, l, f, u, v, t.w[0] & T0_MIN_LINEAR_FLAG, c);
	}
}

unsigned int sgxemu_tex545_ret_regs(const uint32_t words[SGXEMU_PDS_DOUTT_WORDS])
{
	if (FIELD_GET(T1_FORMAT_MASK, words[1]) == T1_FORMAT_VAL_F32)
		return 1;
	switch (FIELD_GET(T3_RET_MASK, words[T3_WORD])) {
	case T3_RET_VAL_F16:
		return SGXEMU_TEX_RET_F16_REGS;
	case T3_RET_VAL_F32:
		return SGXEMU_TEX_RET_F32_REGS;
	}
	return SGXEMU_TEX_RET_U8_REGS;
}

static uint32_t u8(float v)
{
	if (!(v > 0.0f))
		return 0;
	if (v >= 1.0f)
		return (uint32_t)U8_MAX;
	return (uint32_t)lrintf(v * U8_MAX);
}

static uint32_t f32_bits(float v)
{
	uint32_t b;

	memcpy(&b, &v, sizeof(b));
	return b;
}

/* @v as an F16, rounded to nearest even */
static uint32_t to_f16(float v)
{
	uint32_t b = f32_bits(v), sign = FIELD_GET(F32_SIGN_MASK, b) << F16_SIGN_SHIFT;
	int ex = (int)FIELD_GET(F32_EXP_MASK, b) - F32_EXP_BIAS + F16_EXP_BIAS;
	uint32_t mant = FIELD_GET(F32_MANT_MASK, b);

	if (FIELD_GET(F32_EXP_MASK, b) == FIELD_GET(F32_EXP_MASK, F32_EXP_MASK))
		return sign | (mant ? F16_NAN_RAW : F16_INF_RAW);
	if (ex >= F16_EXP_MAX)
		return sign | F16_INF_RAW;
	if (ex <= 0) {
		/* a denormal, or zero */
		unsigned int shift = (unsigned int)(1 - ex) + F32_MANT_BITS - F16_MANT_BITS;
		uint32_t m = mant | 1u << F32_HIDDEN_SHIFT, r;

		if (shift > F32_MANT_BITS + 1)
			return sign;
		r = m >> shift;
		if ((m & ((1u << shift) - 1)) > 1u << (shift - 1) ||
		    ((m & ((1u << shift) - 1)) == 1u << (shift - 1) && (r & 1u)))
			r++;
		return sign | r;
	}
	{
		unsigned int shift = F32_MANT_BITS - F16_MANT_BITS;
		uint32_t r = (uint32_t)ex << F16_EXP_SHIFT | mant >> shift;
		uint32_t rest = mant & ((1u << shift) - 1), halfway = 1u << (shift - 1);

		if (rest > halfway || (rest == halfway && (r & 1u)))
			r++;	/* a carry into the exponent is still right */
		return sign | r;
	}
}

uint32_t sgxemu_tex545_f16(float v)
{
	return to_f16(v);
}

void sgxemu_tex545_put(const uint32_t words[SGXEMU_PDS_DOUTT_WORDS],
		       const float c[SGXEMU_TEX_CHANNELS], unsigned int regs, uint32_t *out)
{
	if (FIELD_GET(T1_FORMAT_MASK, words[1]) == T1_FORMAT_VAL_F32) {
		/* one register (TEX.md 15: r0 only, the others left) */
		switch (FIELD_GET(T3_RET_MASK, words[T3_WORD])) {
		case T3_RET_VAL_U8:
			out[0] = u8(c[0]);
			return;
		case T3_RET_VAL_F16:
			out[0] = to_f16(c[0]);
			return;
		}
		out[0] = f32_bits(c[0]);
		return;
	}
	switch (regs) {
	case SGXEMU_TEX_RET_F16_REGS:
		out[0] = FIELD_PREP(RET_F16_LO_MASK, to_f16(c[0])) |
			 FIELD_PREP(RET_F16_HI_MASK, to_f16(c[1]));
		out[1] = FIELD_PREP(RET_F16_LO_MASK, to_f16(c[2])) |
			 FIELD_PREP(RET_F16_HI_MASK, to_f16(c[3]));
		return;
	case SGXEMU_TEX_RET_F32_REGS:
		for (unsigned int k = 0; k < SGXEMU_TEX_CHANNELS; k++)
			out[k] = f32_bits(c[k]);
		return;
	}
	out[0] = FIELD_PREP(RET_U8_R_MASK, u8(c[0])) | FIELD_PREP(RET_U8_G_MASK, u8(c[1])) |
		 FIELD_PREP(RET_U8_B_MASK, u8(c[2])) | FIELD_PREP(RET_U8_A_MASK, u8(c[3]));
}

float sgxemu_tex545_compare(const uint32_t words[SGXEMU_PDS_DOUTT_WORDS], float texel, float ref,
			    bool *applies)
{
	bool r;

	*applies = FIELD_GET(T1_FORMAT_MASK, words[1]) == T1_FORMAT_VAL_F32;
	switch (FIELD_GET(T3_COMPARE_MASK, words[T3_WORD])) {
	case T3_COMPARE_VAL_NEVER: r = false; break;
	case T3_COMPARE_VAL_GREATER: r = ref > texel; break;
	case T3_COMPARE_VAL_EQUAL: r = ref == texel; break;
	case T3_COMPARE_VAL_GEQUAL: r = ref >= texel; break;
	case T3_COMPARE_VAL_LESS: r = ref < texel; break;
	case T3_COMPARE_VAL_LEQUAL: r = ref <= texel; break;
	case T3_COMPARE_VAL_NOTEQUAL: r = ref != texel; break;
	default: r = true; break;
	}
	return r ? 1.0f : 0.0f;
}
