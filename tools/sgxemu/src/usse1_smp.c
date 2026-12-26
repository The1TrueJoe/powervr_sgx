// SPDX-License-Identifier: MIT
/* Copyright © 2026 Joseph Telaak */

/*
 * smp on USSE1 (ISA.md "hw 1c: smp", mesa/src/sgx/isa/sgx.xml): a dependent texture read.
 * The coordinate is src0 (r, pa, o or sa: h2, h18), the four texture words src1, the
 * level source src2, the result r or pa (h7). The words decide the result's form
 * (sgx545_tex.c: T3 b16-17); the sampler does the rest.
 *
 * model, where the docs are silent:
 *  - a pixel task's texture words are its 2 x 2 quad's first covered pixel's, when that
 *    pixel is at the same smp (TEX.md 8: the TPU reads a sample's state once per quad,
 *    from its first pixel), else its own;
 *  - a pixel task's level comes from its quad's coordinates, the rows' and columns'
 *    differences, read live from a neighbor at the same smp or as the neighbor recorded
 *    it; a neighbor elsewhere (a branch) leaves no derivatives, and the read takes level 0;
 *    a vertex task's read has none either (GL: level 0);
 *  - the level source (.bias, .lod) is an F32 in src2's register;
 *  - every register of the return form is written (the mask field, h12-13, is ignored:
 *    ISA.md: the vendor assembler accepts only mask 1);
 *  - .pcf's reference is the F32 after the coordinates, .pcf16's the low F16 half of the
 *    register after them (TEX.md 15); off the F32 depth format the read is a plain one.
 * Not modeled: smp.1d, C10 coordinates, .grad, .rdata and .rinfo (h14-15), a repeat
 * (h21), texture words outside r, o, pa or sa, and reads outside a pixel or vertex task.
 */
#include <math.h>
#include <string.h>

#include "usse1.h"
#include "sgx545_3d.h"

/* hw 1c's fields (ISA.md "hw 1c: smp") */
#define SMP_CFMT_LO		USSE1_H(3)
#define SMP_CFMT_HI		USSE1_H(4)
#define   SMP_CFMT_VAL_F32		0
#define   SMP_CFMT_VAL_F16		1
#define SMP_PCF_LO		USSE1_H(5)
#define SMP_PCF_HI		USSE1_H(6)
#define   SMP_PCF_VAL_NONE		0
#define   SMP_PCF_VAL_PCF		1
#define   SMP_PCF_VAL_PCF16		2
#define SMP_DB_POS		USSE1_H(7)	/* the result in pa */
#define SMP_LOD_LO		USSE1_H(8)
#define SMP_LOD_HI		USSE1_H(9)
#define   SMP_LOD_VAL_NONE		0
#define   SMP_LOD_VAL_BIAS		1
#define   SMP_LOD_VAL_REPLACE		2
#define SMP_DIM_LO		USSE1_H(10)
#define SMP_DIM_HI		USSE1_H(11)
#define   SMP_DIM_VAL_2D		1
#define   SMP_DIM_VAL_3D		2
#define SMP_RET_LO		USSE1_H(14)	/* .rdata, .rinfo */
#define SMP_RET_HI		USSE1_H(15)
#define SMP_COORDS_2D		2
#define SMP_COORDS_3D		3
#define SMP_HALVES_PER_REG	2
/* an F16's fields */
#define F16_SIGN_MASK		GENMASK(15, 15)
#define F16_EXP_MASK		GENMASK(14, 10)
#define F16_MANT_MASK		GENMASK(9, 0)
#define F16_EXP_BIAS		15
#define F16_MANT_BITS		10
#define F16_EXP_MAX		31
#define F16_HALF_MASK		GENMASK(15, 0)
#define F16_HIGH_HALF_MASK	GENMASK(31, 16)

struct smp_form {
	struct usse1_opnd coord, words, lod;
	unsigned int ncoords;
	bool f16;
};

static float f32_of(uint32_t b)
{
	float f;

	memcpy(&f, &b, sizeof(f));
	return f;
}

static float half_value(uint32_t h)
{
	int ex = (int)FIELD_GET(F16_EXP_MASK, h);
	float m = (float)FIELD_GET(F16_MANT_MASK, h), v;

	if (ex == F16_EXP_MAX)
		v = m ? NAN : INFINITY;
	else if (!ex)
		v = ldexpf(m, 1 - F16_EXP_BIAS - F16_MANT_BITS);
	else
		v = ldexpf(m + ldexpf(1.0f, F16_MANT_BITS), ex - F16_EXP_BIAS - F16_MANT_BITS);
	return (h & F16_SIGN_MASK) ? -v : v;
}

/* the register @k after @o's, as task @t has it */
static bool reg_at(struct sgxemu *e, struct sgxemu_task *t, const struct usse1_opnd *o,
		   unsigned int slot, unsigned int k, uint32_t *v)
{
	struct usse1_opnd r = *o;

	switch (r.kind) {
	case USSE1_KIND_R:
	case USSE1_KIND_O:
	case USSE1_KIND_PA:
	case USSE1_KIND_SA:
	case USSE1_KIND_IX:
		r.num += k;
		r.half = 0;
		r.fmt = USSE1_FMT_F32;
		return usse1_read(e, t, &r, slot, 0, v);
	}
	return false;
}

/* coordinate component @k of task @t */
static bool coord_comp(struct sgxemu *e, struct sgxemu_task *t, const struct smp_form *f,
		       unsigned int k, float *c)
{
	uint32_t v;

	if (!f->f16) {
		if (!reg_at(e, t, &f->coord, USSE1_SLOT_SRC0, k, &v))
			return false;
		*c = f32_of(v);
		return true;
	}
	if (!reg_at(e, t, &f->coord, USSE1_SLOT_SRC0, k / SMP_HALVES_PER_REG, &v))
		return false;
	*c = half_value(k % SMP_HALVES_PER_REG ? FIELD_GET(F16_HIGH_HALF_MASK, v) :
						 FIELD_GET(F16_HALF_MASK, v));
	return true;
}

static bool coords(struct sgxemu *e, struct sgxemu_task *t, const struct smp_form *f,
		   float c[SGXEMU_QUAD_COORD_COMPS])
{
	c[0] = c[1] = c[2] = 0.0f;
	for (unsigned int k = 0; k < f->ncoords; k++)
		if (!coord_comp(e, t, f, k, &c[k]))
			return false;
	return true;
}

/* quad neighbor @j's coordinate at this smp: live if it is here, else as it recorded it */
static bool neighbor(struct sgxemu *e, struct sgxemu_task *t, const struct smp_form *f,
		     unsigned int j, float c[SGXEMU_QUAD_COORD_COMPS])
{
	struct sgxemu_quad *q = t->quad;
	struct sgxemu_task *n = j == t->quad_idx ? t : q->t[j];

	if (n && !n->failed && n->pc == t->pc)
		return coords(e, n, f, c);
	if (!q->has[j] || q->smp_pc[j] != t->pc)
		return false;
	memcpy(c, q->coord[j], sizeof(q->coord[j]));
	return true;
}

static bool derivs(struct sgxemu *e, struct sgxemu_task *t, const struct smp_form *f,
		   struct sgxemu_tex_coord *tc)
{
	unsigned int i = t->quad_idx, q00 = i & ~(SGXEMU_QUAD_X_FLAG | SGXEMU_QUAD_Y_FLAG);
	float x0[SGXEMU_QUAD_COORD_COMPS], x1[SGXEMU_QUAD_COORD_COMPS];
	float y0[SGXEMU_QUAD_COORD_COMPS], y1[SGXEMU_QUAD_COORD_COMPS];

	if (!t->quad || !t->pix)
		return false;
	if (!neighbor(e, t, f, i & ~SGXEMU_QUAD_X_FLAG, x0) ||
	    !neighbor(e, t, f, i | SGXEMU_QUAD_X_FLAG, x1) ||
	    !neighbor(e, t, f, i & ~SGXEMU_QUAD_Y_FLAG, y0) ||
	    !neighbor(e, t, f, i | SGXEMU_QUAD_Y_FLAG, y1))
		return false;
	tc->dudx = x1[0] - x0[0];
	tc->dvdx = x1[1] - x0[1];
	tc->drdx = x1[2] - x0[2];
	tc->dudy = y1[0] - y0[0];
	tc->dvdy = y1[1] - y0[1];
	tc->drdy = y1[2] - y0[2];
	if (tc->cube) {
		if (!neighbor(e, t, f, q00, tc->dir00) ||
		    !neighbor(e, t, f, q00 | SGXEMU_QUAD_X_FLAG, tc->dir10) ||
		    !neighbor(e, t, f, q00 | SGXEMU_QUAD_Y_FLAG, tc->dir01))
			return false;
		tc->quad_dirs = true;
	}
	return true;
}

/* the texture words: the quad's first covered pixel's when it is at this smp (model) */
static bool state_words(struct sgxemu *e, struct sgxemu_task *t, const struct smp_form *f,
			uint32_t words[SGXEMU_PDS_DOUTT_WORDS])
{
	struct sgxemu_quad *q = t->quad;
	struct sgxemu_task *src = t;
	bool kept = false;

	if (q && t->pix && q->covered[t->quad_idx]) {
		unsigned int first = 0;

		while (first < SGXEMU_QUAD_TASKS && !q->covered[first])
			first++;
		if (first < t->quad_idx && q->t[first] && !q->t[first]->failed) {
			if (q->t[first]->pc == t->pc)
				src = q->t[first];
			else if (q->has_state[first] && q->state_pc[first] == t->pc)
				kept = true;
		}
		if (kept)
			memcpy(words, q->state[first], sizeof(uint32_t) * SGXEMU_PDS_DOUTT_WORDS);
	}
	for (unsigned int k = 0; !kept && k < SGXEMU_PDS_DOUTT_WORDS; k++)
		if (!reg_at(e, src, &f->words, USSE1_SLOT_SRC1, k, &words[k]))
			return false;
	if (q) {
		for (unsigned int k = 0; k < SGXEMU_PDS_DOUTT_WORDS; k++)
			if (!reg_at(e, t, &f->words, USSE1_SLOT_SRC1, k, &q->state[t->quad_idx][k]))
				return false;
		q->state_pc[t->quad_idx] = t->pc;
		q->has_state[t->quad_idx] = true;
	}
	return true;
}

static int not_modeled(struct sgxemu *e, struct sgxemu_task *t, const char *what)
{
	sgxemu_fail(e, "smp at 0x%08x: %s is not modeled", t->pc, what);
	return SGXEMU_FLOAT_FAILED;
}

int sgxemu_usse1_smp_exec(struct sgxemu *e, struct sgxemu_task *t, uint64_t w)
{
	unsigned int dim = USSE1_F(w, SMP_DIM_LO, SMP_DIM_HI);
	unsigned int lod = USSE1_F(w, SMP_LOD_LO, SMP_LOD_HI);
	unsigned int cfmt = USSE1_F(w, SMP_CFMT_LO, SMP_CFMT_HI);
	unsigned int pcf = USSE1_F(w, SMP_PCF_LO, SMP_PCF_HI);
	unsigned int dn = USSE1_F(w, USSE1_DST_NUM_LO, USSE1_DST_NUM_HI), regs;
	uint32_t words[SGXEMU_PDS_DOUTT_WORDS], out[SGXEMU_TEX_RET_F32_REGS];
	float c[SGXEMU_QUAD_COORD_COMPS], ch[SGXEMU_TEX_CHANNELS];
	struct sgxemu_tex_coord tc;
	struct smp_form f;

	if (USSE1_B(w, USSE1_RCNT_POS))
		return not_modeled(e, t, "a repeat");
	if (USSE1_F(w, SMP_RET_LO, SMP_RET_HI))
		return not_modeled(e, t, ".rdata or .rinfo");
	if (dim != SMP_DIM_VAL_2D && dim != SMP_DIM_VAL_3D)
		return not_modeled(e, t, "smp.1d");
	if (cfmt != SMP_CFMT_VAL_F32 && cfmt != SMP_CFMT_VAL_F16)
		return not_modeled(e, t, "a C10 coordinate");
	if (lod != SMP_LOD_VAL_NONE && lod != SMP_LOD_VAL_BIAS && lod != SMP_LOD_VAL_REPLACE)
		return not_modeled(e, t, ".grad");
	if (!t->pix && !t->ta)
		return not_modeled(e, t, "a read outside a pixel or vertex task");
	f.coord = usse1_src0(usse1_src0_raw(w, USSE1_SRC0_EXT_MEM_POS), USSE1_MODE_PLAIN);
	f.words = usse1_src(usse1_src1_raw(w), USSE1_MODE_PLAIN);
	f.lod = usse1_src(usse1_src2_raw(w), USSE1_MODE_PLAIN);
	f.ncoords = dim == SMP_DIM_VAL_3D ? SMP_COORDS_3D : SMP_COORDS_2D;
	f.f16 = cfmt == SMP_CFMT_VAL_F16;
	if (!state_words(e, t, &f, words))
		return not_modeled(e, t, "texture words outside r, o, pa or sa");
	if (!coords(e, t, &f, c))
		return not_modeled(e, t, "the coordinate's operand");
	if (t->quad) {
		memcpy(t->quad->coord[t->quad_idx], c, sizeof(c));
		t->quad->smp_pc[t->quad_idx] = t->pc;
		t->quad->has[t->quad_idx] = true;
	}
	memset(&tc, 0, sizeof(tc));
	tc.u = c[0];
	tc.v = c[1];
	tc.r = c[2];
	tc.cube = dim == SMP_DIM_VAL_3D && sgxemu_tex545_cube(words);
	tc.vertex = !t->pix;
	if (lod != SMP_LOD_VAL_NONE) {
		uint32_t l;

		if (!reg_at(e, t, &f.lod, USSE1_SLOT_SRC2, 0, &l) &&
		    !usse1_read(e, t, &f.lod, USSE1_SLOT_SRC2, 0, &l))
			return not_modeled(e, t, "the level source's operand");
		if (lod == SMP_LOD_VAL_REPLACE) {
			tc.lod_known = true;
			tc.lod = f32_of(l);
		} else {
			tc.bias = f32_of(l);
		}
	}
	if (!tc.lod_known)
		tc.derivs = derivs(e, t, &f, &tc);
	if (sgxemu_tex545_sample(e, t->core, words, &tc, ch))
		return SGXEMU_FLOAT_FAILED;
	if (pcf != SMP_PCF_VAL_NONE) {
		uint32_t r;
		float ref;
		bool applies;

		if (pcf == SMP_PCF_VAL_PCF16 && !f.f16)
			return not_modeled(e, t, ".pcf16 with F32 coordinates");
		if (pcf == SMP_PCF_VAL_PCF16) {
			if (!reg_at(e, t, &f.coord, USSE1_SLOT_SRC0,
				    (f.ncoords + 1) / SMP_HALVES_PER_REG, &r))
				return not_modeled(e, t, "the reference's operand");
			ref = half_value(FIELD_GET(F16_HALF_MASK, r));
		} else {
			unsigned int at = f.f16 ? (f.ncoords + 1) / SMP_HALVES_PER_REG : f.ncoords;

			if (!reg_at(e, t, &f.coord, USSE1_SLOT_SRC0, at, &r))
				return not_modeled(e, t, "the reference's operand");
			ref = f32_of(r);
		}
		ref = sgxemu_tex545_compare(words, ch[0], ref, &applies);
		if (applies)
			ch[0] = ref;
	}
	regs = sgxemu_tex545_ret_regs(words);
	sgxemu_tex545_put(words, ch, regs, out);
	for (unsigned int k = 0; k < regs; k++) {
		struct usse1_opnd d = {
			.kind = USSE1_B(w, SMP_DB_POS) ? USSE1_KIND_PA : USSE1_KIND_R,
			.fmt = USSE1_FMT_F32,
			.num = (dn + k) % USSE1_REGS,
		};

		if (!usse1_write(e, t, &d, USSE1_SLOT_DST, 0, out[k]))
			return not_modeled(e, t, "the destination");
	}
	return SGXEMU_FLOAT_RAN;
}
