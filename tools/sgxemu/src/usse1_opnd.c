// SPDX-License-Identifier: MIT
/* Copyright © 2026 Joseph Telaak */

/*
 * USSE1 operands: the slots' bank codes and numbers (sgx.xml's #dst, #src and #src0
 * hierarchies; docs/ISA.md "Encoding conventions"), the register files they name, the
 * hardware constants and the special registers the model gives a value.
 */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "usse1.h"

/* a slot's bank and extension, as sgx.xml's patterns on bits 7-9 of the rebuilt slot */
#define SLOT_NUM_MASK			GENMASK(6, 0)
#define SLOT_KIND_MASK			GENMASK(9, 7)
#define   DST_KIND_VAL_R		0
#define   DST_KIND_VAL_O		1
#define   DST_KIND_VAL_PA		2
#define   DST_KIND_VAL_IX		3
#define   DST_KIND_VAL_SA		4
#define   DST_KIND_VAL_G		5
#define   DST_KIND_VAL_IDX		6
#define   DST_KIND_VAL_I		7
#define   SRC_KIND_VAL_R		0
#define   SRC_KIND_VAL_O		1
#define   SRC_KIND_VAL_PA		2
#define   SRC_KIND_VAL_SA		3
#define   SRC_KIND_VAL_IX		4
#define   SRC_KIND_VAL_C		5
#define   SRC_KIND_VAL_IMM		6
#define   SRC_KIND_VAL_I		7
#define SRC0_KIND_MASK			GENMASK(8, 7)
#define   SRC0_KIND_VAL_R		0
#define   SRC0_KIND_VAL_PA		1
#define   SRC0_KIND_VAL_O		2
#define   SRC0_KIND_VAL_SA		3
#define SLOT_BANK_SHIFT			7
#define SLOT_EXT_SHIFT			9
#define SRC0_EXT_SHIFT			8
/* under a format mode bit 6 flags the operand and the number is bits 0-5 */
#define SLOT_FMT_SHIFT			6
#define SLOT_FMT_FLAG			BIT(SLOT_FMT_SHIFT)
#define SLOT_NUM6_MASK			GENMASK(5, 0)
/* an F16 register operand counts halves: bit 0 the half, bits 1-5 the register */
#define SLOT_HALF_SHIFT			0
#define SLOT_HALF_FLAG			BIT(SLOT_HALF_SHIFT)
#define SLOT_HALF_REG_MASK		GENMASK(5, 1)
/* indexed: off, then k - 1, then the bank; 7-bit field, or 6-bit under format select */
#define IX7_OFF_MASK			GENMASK(3, 0)
#define IX7_K_SHIFT			4
#define IX7_K_FLAG			BIT(IX7_K_SHIFT)
#define IX7_BANK_MASK			GENMASK(6, 5)
#define IX6_OFF_MASK			GENMASK(2, 0)
#define IX6_K_SHIFT			3
#define IX6_K_FLAG			BIT(IX6_K_SHIFT)
#define IX6_BANK_MASK			GENMASK(5, 4)
#define   IX_BANK_VAL_R			0
#define   IX_BANK_VAL_O			1
#define   IX_BANK_VAL_PA		2
#define   IX_BANK_VAL_SA		3

/* the swizzle a smlsi gives an operand slot: four 2-bit selects, x first */
#define MOE_SWZ_SEL_BITS		2
#define MOE_SWZ_SEL_MASK		GENMASK(1, 0)
#define MOE_SWZ_SELS			4

/* the special registers the model gives a value (ISA.md "Special registers (g<n>), read back") */
#define GREG_FACING			16	/* bit 0: the facing */
#define   GREG_FACING_CCW_SHIFT		0
#define   GREG_FACING_CCW_FLAG		BIT(GREG_FACING_CCW_SHIFT)
#define GREG_PIPE			17	/* 0-3, one per quad (likely the pipe) */
#define GREG_18				18
#define   GREG_18_RAW_READ		0x16	/* what a fragment program read */
#define GREG_20				20
#define GREG_QUAD			21	/* 0-31, one per quad */
#define GREG_BLOCK_PLACE		22	/* the quad's place in an 8x8 block */
#define GREG_24				24
#define   GREG_24_RAW_READ		0xf
#define GREG_QUAD_PLACE			25	/* the pixel's or vertex's place in its quad, 0-3 */
#define GREG_41				41
#define GREG_42				42	/* 1.0 */
#define GREG_43				43
#define   GREG_43_RAW_READ		0xff000000
#define GREG_LAST			45
#define F32_ONE_RAW			0x3f800000u

static uint32_t f32_bits(float f)
{
	uint32_t v;

	memcpy(&v, &f, sizeof(v));
	return v;
}

/*
 * c0-c63, as the CE5300 board read them back (ISA.md "Hardware constants"). c28-c44 are
 * the correctly rounded f32 values: e, 1/e, the square roots of 2, the pi multiples,
 * 2^-16 and the series coefficients 1/645120, 1/46080, 1/3840, 1/384 and 1/48 (the
 * table's 1.55e-6 ... 0.0208; c40 = 0x35d00d01 and c44 = 0x3caaaaab as read).
 */
uint32_t usse1_const(unsigned int n)
{
	static const double named[] = {
		2.718281828459045, 0.36787944117144233, 1.4142135623730951, 0.7071067811865476,
		0.7853981633974483, 1.5707963267948966, 3.141592653589793, 0.3183098861837907,
		0.6366197723675814, 1.2732395447351628, 6.283185307179586, 1.0 / 65536.0,
		1.0 / 645120.0, 1.0 / 46080.0, 1.0 / 3840.0, 1.0 / 384.0, 1.0 / 48.0,
	};

	if (n == 3)
		return F32_ONE_RAW;
	if (n >= 4 && n <= 13)
		return f32_bits(ldexpf(1.0f, (int)n - 3));
	if (n >= 14 && n <= 27)
		return f32_bits(ldexpf(1.0f, 13 - (int)n));
	if (n >= 28 && n <= 44)
		return f32_bits((float)named[n - 28]);
	if (n >= 45 && n <= 47)
		return 0x3c003c00u;	/* the F16 pair (1.0, 1.0) */
	if (n >= 52 && n <= 55)
		return F32_ONE_RAW;
	if (n >= 56 && n <= 59)
		return 0xffffffffu;
	if (n >= 60 && n <= 63)
		return 0x7fff7fffu;
	return 0;		/* c0-c2, c48-c51 */
}

uint32_t usse1_dst_raw(uint64_t w)
{
	return USSE1_F(w, USSE1_DST_NUM_LO, USSE1_DST_NUM_HI) |
	       USSE1_F(w, USSE1_DST_BANK_LO, USSE1_DST_BANK_HI) << SLOT_BANK_SHIFT |
	       USSE1_B(w, USSE1_DST_EXT_POS) << SLOT_EXT_SHIFT;
}

uint32_t usse1_src1_raw(uint64_t w)
{
	return USSE1_F(w, USSE1_SRC1_NUM_LO, USSE1_SRC1_NUM_HI) |
	       USSE1_F(w, USSE1_SRC1_BANK_LO, USSE1_SRC1_BANK_HI) << SLOT_BANK_SHIFT |
	       USSE1_B(w, USSE1_SRC1_EXT_POS) << SLOT_EXT_SHIFT;
}

uint32_t usse1_src2_raw(uint64_t w)
{
	return USSE1_F(w, USSE1_SRC2_NUM_LO, USSE1_SRC2_NUM_HI) |
	       USSE1_F(w, USSE1_SRC2_BANK_LO, USSE1_SRC2_BANK_HI) << SLOT_BANK_SHIFT |
	       USSE1_B(w, USSE1_SRC2_EXT_POS) << SLOT_EXT_SHIFT;
}

uint32_t usse1_src0_raw(uint64_t w, int ext_pos)
{
	uint32_t ext = ext_pos == USSE1_SRC0_EXT_NONE ? 0 : USSE1_B(w, (unsigned int)ext_pos);

	return USSE1_F(w, USSE1_SRC0_NUM_LO, USSE1_SRC0_NUM_HI) |
	       USSE1_B(w, USSE1_SRC0_BANK_POS) << SLOT_BANK_SHIFT | ext << SRC0_EXT_SHIFT;
}

static bool mode_half(enum usse1_mode m)
{
	return m == USSE1_MODE_SEL_F16 || m == USSE1_MODE_FC_F16;
}

static bool mode_c10(enum usse1_mode m)
{
	return m == USSE1_MODE_SEL_C10 || m == USSE1_MODE_FC_C10;
}

static bool mode_sel(enum usse1_mode m)
{
	return m == USSE1_MODE_SEL_F16 || m == USSE1_MODE_SEL_C10;
}

/* r, o, pa, sa (#dst-reg, #src-reg, #src0-reg) */
static struct usse1_opnd reg_opnd(uint8_t kind, uint32_t num, enum usse1_mode m)
{
	struct usse1_opnd o = { .kind = kind, .num = num };

	if (!(num & SLOT_FMT_FLAG))
		return o;
	if (mode_half(m)) {
		o.fmt = USSE1_FMT_F16;
		o.half = num & SLOT_HALF_FLAG;
		o.num = FIELD_GET(SLOT_HALF_REG_MASK, num);
	} else if (mode_c10(m)) {
		o.fmt = USSE1_FMT_C10;
		o.num = num & SLOT_NUM6_MASK;
	}
	return o;
}

static const uint8_t ix_kind[] = {
	[IX_BANK_VAL_R] = USSE1_KIND_R, [IX_BANK_VAL_O] = USSE1_KIND_O,
	[IX_BANK_VAL_PA] = USSE1_KIND_PA, [IX_BANK_VAL_SA] = USSE1_KIND_SA,
};

/* bank[idx<k>+off]: the field is 6 bits under format select, 7 otherwise */
static struct usse1_opnd ix_opnd(uint32_t num, enum usse1_mode m)
{
	struct usse1_opnd o = { .kind = USSE1_KIND_IX };

	if (mode_sel(m)) {
		o.num = FIELD_GET(IX6_OFF_MASK, num);
		o.idx = (num & IX6_K_FLAG) ? 2 : 1;
		o.ibank = ix_kind[FIELD_GET(IX6_BANK_MASK, num)];
		if (num & SLOT_FMT_FLAG)
			o.fmt = m == USSE1_MODE_SEL_F16 ? USSE1_FMT_F16 : USSE1_FMT_C10;
	} else {
		o.num = FIELD_GET(IX7_OFF_MASK, num);
		o.idx = (num & IX7_K_FLAG) ? 2 : 1;
		o.ibank = ix_kind[FIELD_GET(IX7_BANK_MASK, num)];
	}
	return o;
}

/* c/g, #imm and idx: not halved; under format select bit 6 is only the flag */
static struct usse1_opnd flat_opnd(uint8_t kind, uint32_t num, enum usse1_mode m)
{
	struct usse1_opnd o = { .kind = kind, .num = num };

	if (mode_sel(m) && (num & SLOT_FMT_FLAG)) {
		o.fmt = m == USSE1_MODE_SEL_F16 ? USSE1_FMT_F16 : USSE1_FMT_C10;
		o.num = num & SLOT_NUM6_MASK;
	} else if (kind == USSE1_KIND_C && num >= USSE1_GREG_FIRST_NUM) {
		o.kind = USSE1_KIND_G;
		o.num = num - USSE1_GREG_FIRST_NUM;
	}
	return o;
}

/* i<n>: flagged under format select or format control alike */
static struct usse1_opnd i_opnd(uint32_t num, enum usse1_mode m)
{
	struct usse1_opnd o = { .kind = USSE1_KIND_I, .num = num };

	if ((mode_half(m) || mode_c10(m)) && (num & SLOT_FMT_FLAG)) {
		o.fmt = mode_half(m) ? USSE1_FMT_F16 : USSE1_FMT_C10;
		o.num = num & SLOT_NUM6_MASK;
	}
	return o;
}

struct usse1_opnd usse1_dst(uint32_t raw, enum usse1_mode m)
{
	uint32_t num = raw & SLOT_NUM_MASK;

	switch (FIELD_GET(SLOT_KIND_MASK, raw)) {
	case DST_KIND_VAL_R: return reg_opnd(USSE1_KIND_R, num, m);
	case DST_KIND_VAL_O: return reg_opnd(USSE1_KIND_O, num, m);
	case DST_KIND_VAL_PA: return reg_opnd(USSE1_KIND_PA, num, m);
	case DST_KIND_VAL_SA: return reg_opnd(USSE1_KIND_SA, num, m);
	case DST_KIND_VAL_IX: return ix_opnd(num, m);
	case DST_KIND_VAL_G: return flat_opnd(USSE1_KIND_C, num, USSE1_MODE_PLAIN);
	case DST_KIND_VAL_IDX: return flat_opnd(USSE1_KIND_IDX, num, m);
	default: return i_opnd(num, m);
	}
}

struct usse1_opnd usse1_src(uint32_t raw, enum usse1_mode m)
{
	uint32_t num = raw & SLOT_NUM_MASK;

	switch (FIELD_GET(SLOT_KIND_MASK, raw)) {
	case SRC_KIND_VAL_R: return reg_opnd(USSE1_KIND_R, num, m);
	case SRC_KIND_VAL_O: return reg_opnd(USSE1_KIND_O, num, m);
	case SRC_KIND_VAL_PA: return reg_opnd(USSE1_KIND_PA, num, m);
	case SRC_KIND_VAL_SA: return reg_opnd(USSE1_KIND_SA, num, m);
	case SRC_KIND_VAL_IX: return ix_opnd(num, m);
	case SRC_KIND_VAL_C: return flat_opnd(USSE1_KIND_C, num, m);
	case SRC_KIND_VAL_IMM: return flat_opnd(USSE1_KIND_IMM, num, m);
	default: return i_opnd(num, m);
	}
}

struct usse1_opnd usse1_src0(uint32_t raw, enum usse1_mode m)
{
	uint32_t num = raw & SLOT_NUM_MASK;

	switch (FIELD_GET(SRC0_KIND_MASK, raw)) {
	case SRC0_KIND_VAL_R: return reg_opnd(USSE1_KIND_R, num, m);
	case SRC0_KIND_VAL_PA: return reg_opnd(USSE1_KIND_PA, num, m);
	case SRC0_KIND_VAL_O: return reg_opnd(USSE1_KIND_O, num, m);
	default: return reg_opnd(USSE1_KIND_SA, num, m);
	}
}

enum usse1_mode usse1_fc_mode_c10(const struct sgxemu_task *t)
{
	return (t->fc & USSE1_FC_C10_FLAG) ? USSE1_MODE_FC_C10 : USSE1_MODE_PLAIN;
}

enum usse1_mode usse1_fc_mode_efo(const struct sgxemu_task *t)
{
	return (t->fc & USSE1_FC_EFO_F16_FLAG) ? USSE1_MODE_FC_F16 : USSE1_MODE_PLAIN;
}

/*
 * Where repeat @k of a register operand lands: its number plus k times the slot's MOE
 * increment, or the register its swizzle selects (model: a swizzle picks number + sel,
 * repeating every four). An F16 operand steps in halves (model).
 */
static uint32_t moe_step(const struct sgxemu_task *t, unsigned int slot, unsigned int k, uint32_t n)
{
	if (slot >= USSE1_SLOTS)
		return n + k;
	if (t->moe_swz[slot])
		return n + ((t->moe_sel[slot] >> (MOE_SWZ_SEL_BITS * (k % MOE_SWZ_SELS))) &
			    MOE_SWZ_SEL_MASK);
	return n + (uint32_t)((int32_t)k * t->moe_inc[slot]);
}

uint32_t usse1_moe_step(const struct sgxemu_task *t, unsigned int slot, unsigned int k, uint32_t n)
{
	return moe_step(t, slot, k, n);
}

/* a g register: the ones a fragment or vertex program read back as constants or per place */
static bool greg(const struct sgxemu_task *t, unsigned int n, uint32_t *v)
{
	switch (n) {
	case GREG_FACING:
		/* model: the facing sense as the SGX544's (usse2.c), ccw set */
		*v = t->pix && !t->clockwise ? GREG_FACING_CCW_FLAG : 0;
		return true;
	case GREG_PIPE:
	case GREG_QUAD:
	case GREG_BLOCK_PLACE:
		/* model: one pipe, the first quad */
		*v = 0;
		return true;
	case GREG_QUAD_PLACE:
		*v = t->quad ? t->quad_idx : 0;
		return true;
	case GREG_18:
		*v = GREG_18_RAW_READ;
		return true;
	case GREG_20:
	case GREG_41:
		*v = 1;
		return true;
	case GREG_24:
		*v = GREG_24_RAW_READ;
		return true;
	case GREG_42:
		*v = F32_ONE_RAW;
		return true;
	case GREG_43:
		*v = GREG_43_RAW_READ;
		return true;
	}
	if (n <= GREG_LAST) {
		*v = 0;
		return true;
	}
	return false;
}

/* what a write to a register-file word dirties (sgxemu_int.h SGXEMU_TASK_DIRTY_*) */
static uint32_t file_dirty(uint8_t kind, uint32_t n)
{
	switch (kind) {
	case USSE1_KIND_R: return sgxemu_task_dirty_r(n % USSE1_REGS);
	case USSE1_KIND_O: return sgxemu_task_dirty_o(n % SGXEMU_USSE_OUTPUTS);
	case USSE1_KIND_PA: return sgxemu_task_dirty_pa(n % USSE1_REGS);
	}
	return 0;
}

/* the word a register-file operand names, or NULL */
static uint32_t *file_word(struct sgxemu *e, struct sgxemu_task *t, uint8_t kind, uint32_t n)
{
	switch (kind) {
	case USSE1_KIND_R:
		return &t->r[n % USSE1_REGS];
	case USSE1_KIND_O:
		return &t->o[n % SGXEMU_USSE_OUTPUTS];
	case USSE1_KIND_PA:
		return &t->pa[n % USSE1_REGS];
	case USSE1_KIND_SA:
		return &e->sa[t->core][n % USSE1_REGS];
	}
	return NULL;
}

static bool opnd_access(struct sgxemu *e, struct sgxemu_task *t, const struct usse1_opnd *o,
		   unsigned int slot, unsigned int k, uint32_t *v, bool write)
{
	uint32_t *w = NULL, n, dirty = 0;

	switch (o->kind) {
	case USSE1_KIND_R:
	case USSE1_KIND_O:
	case USSE1_KIND_PA:
	case USSE1_KIND_SA:
		n = moe_step(t, slot, k, o->num);
		/* i<n> aliases r(124 + n) (hardware: fdual words that name r124 read i0) */
		if (o->kind == USSE1_KIND_R && n % USSE1_REGS >= USSE1_IREG_ALIAS_FIRST) {
			w = &t->i[n % USSE1_REGS - USSE1_IREG_ALIAS_FIRST];
			dirty = SGXEMU_TASK_DIRTY_IV_FLAG;
		} else {
			w = file_word(e, t, o->kind, n);
			dirty = file_dirty(o->kind, n);
		}
		break;
	case USSE1_KIND_IX:
		n = moe_step(t, slot, k, t->idx[o->idx] + o->num);
		w = file_word(e, t, o->ibank, n);
		dirty = file_dirty(o->ibank, n);
		break;
	case USSE1_KIND_I:
		w = &t->i[moe_step(t, slot, k, o->num) % USSE1_IREGS];
		dirty = SGXEMU_TASK_DIRTY_IV_FLAG;
		break;
	case USSE1_KIND_IDX:
		if (o->num < 1 || o->num > 2)
			return false;
		w = &t->idx[o->num];
		break;
	case USSE1_KIND_IMM:
		if (write)
			return false;
		*v = o->num;
		return true;
	case USSE1_KIND_C:
		if (write)
			return false;
		*v = usse1_const(moe_step(t, slot, k, o->num) % USSE1_CONSTS);
		return true;
	case USSE1_KIND_G:
		return !write && greg(t, o->num, v);
	default:
		return false;
	}
	if (!w)
		return false;
	if (write) {
		*w = *v;
		t->dirty |= dirty;
	} else
		*v = *w;
	return true;
}

bool usse1_read(struct sgxemu *e, struct sgxemu_task *t, const struct usse1_opnd *o,
		unsigned int slot, unsigned int k, uint32_t *v)
{
	return opnd_access(e, t, o, slot, k, v, false);
}

bool usse1_write(struct sgxemu *e, struct sgxemu_task *t, const struct usse1_opnd *o,
		 unsigned int slot, unsigned int k, uint32_t v)
{
	return opnd_access(e, t, o, slot, k, &v, true);
}

bool usse1_pred3(const struct sgxemu_task *t, unsigned int p, bool *bad)
{
	switch (p) {
	case 0:
		return true;
	case 1: case 2: case 3: case 4:
		return t->p[p - 1];
	case 5:
		return !t->p[0];
	case 6:
		return !t->p[1];
	}
	*bad = true;
	return false;
}

bool usse1_pred2(const struct sgxemu_task *t, unsigned int p)
{
	switch (p) {
	case 1: return t->p[0];
	case 2: return t->p[1];
	case 3: return !t->p[0];
	}
	return true;
}

int usse1_opnd_text(char *buf, size_t len, const struct usse1_opnd *o)
{
	static const char *const names[] = {
		[USSE1_KIND_R] = "r", [USSE1_KIND_O] = "o", [USSE1_KIND_PA] = "pa",
		[USSE1_KIND_SA] = "sa",
	};
	const char *suffix = o->fmt == USSE1_FMT_F16 ? ".f16" : o->fmt == USSE1_FMT_C10 ? ".c10" : "";

	switch (o->kind) {
	case USSE1_KIND_R:
	case USSE1_KIND_O:
	case USSE1_KIND_PA:
	case USSE1_KIND_SA:
		if (o->fmt == USSE1_FMT_F16)
			return snprintf(buf, len, "%s%u.f16.%s", names[o->kind], o->num,
					o->half ? "hi" : "lo");
		return snprintf(buf, len, "%s%u%s", names[o->kind], o->num, suffix);
	case USSE1_KIND_IX:
		return snprintf(buf, len, "%s[idx%u+%u]%s", names[o->ibank], o->idx, o->num, suffix);
	case USSE1_KIND_C:
		return snprintf(buf, len, "c%u%s", o->num, suffix);
	case USSE1_KIND_G:
		return snprintf(buf, len, "g%u", o->num);
	case USSE1_KIND_IMM:
		return snprintf(buf, len, "#%u%s", o->num, suffix);
	case USSE1_KIND_I:
		return snprintf(buf, len, "i%u%s", o->num, suffix);
	case USSE1_KIND_IDX:
		return snprintf(buf, len, "idx%u%s", o->num, suffix);
	}
	return snprintf(buf, len, "?");
}
