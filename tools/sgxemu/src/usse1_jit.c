// SPDX-License-Identifier: MIT
/* Copyright © 2026 Andrew Haines */

/*
 * The USSE1 side of the code cache (usse1_jit.h). usse2_jit.c keeps each code page's
 * words; here a word's kept decode is made, and run. A word the cache has no handler of its
 * own for runs as usse1.c's exec() of its kept form, so the work skipped is the fetch and
 * form_of()'s match against every pattern. The rest (mov, the bitwise class, limm,
 * the branches, nop, idf, wdf and phas.i) run here from the fields usse1.c read once
 * (sgxemu_usse1_jit_describe()), through usse1_opnd.c's own operand reads and writes; each does
 * exactly what exec() does with it, its counters and the task's history included, and is
 * only chosen where that run can't stop the task.
 */
#include <string.h>

#include "usse1_jit.h"
#include "usse2_jit_x86.h"

/* the task's last words (usse1.c's exec()): a ring of this many */
#define USSE1_JIT_HIST		(sizeof(((struct sgxemu_task *)0)->hist_pc) / sizeof(uint32_t))
#define USSE1_JIT_SHIFT_MAX	32
#define USSE1_JIT_SIGN_SHIFT	31

bool usse1_jit_decode(const struct sgxemu *e, uint64_t w, struct usse1_jit_word *d)
{
	memset(d, 0, sizeof(*d));
	d->w = w;
	d->moe = sgxemu_usse1_writes_moe(w);
	return sgxemu_usse1_jit_describe(e, w, &d->f);
}

bool usse1_jit_run_base(struct sgxemu *e, struct sgxemu_task *t, const struct usse1_jit_word *d)
{
	return sgxemu_usse1_exec_form(e, t, d->w, d->f.form);
}

/* what exec() keeps for every word before it runs it */
static inline void own_count(struct sgxemu *e, struct sgxemu_task *t, const struct usse1_jit_word *d)
{
	e->stats.insns++;
	t->hist_pc[t->hist_n % USSE1_JIT_HIST] = t->pc;
	t->hist_w[t->hist_n++ % USSE1_JIT_HIST] = d->w;
	sgxemu_time_word(t, d->f.tflags);
}

/* pred3 (usse1_pred3()); pn is never described */
static bool pred_holds(const struct sgxemu_task *t, unsigned int p)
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
	return false;
}

static uint32_t rotl32(uint32_t v, unsigned int n)
{
	n %= USSE1_JIT_SHIFT_MAX;
	return n ? (v << n) | (v >> (USSE1_JIT_SHIFT_MAX - n)) : v;
}

/* usse1.c's bitwise_op() */
static uint32_t bitwise_op(unsigned int op, uint32_t a, uint32_t b)
{
	switch (op) {
	case SGXEMU_USSE_BW_AND: return a & b;
	case SGXEMU_USSE_BW_OR: return a | b;
	case SGXEMU_USSE_BW_XOR: return a ^ b;
	case SGXEMU_USSE_BW_SHL: return b >= USSE1_JIT_SHIFT_MAX ? 0 : a << b;
	case SGXEMU_USSE_BW_SHR: return b >= USSE1_JIT_SHIFT_MAX ? 0 : a >> b;
	case SGXEMU_USSE_BW_ROL: return rotl32(a, b);
	}
	return (uint32_t)((int32_t)a >> (b > USSE1_JIT_SIGN_SHIFT ? USSE1_JIT_SIGN_SHIFT : b));
}

static void own_mov(struct sgxemu *e, struct sgxemu_task *t, const struct sgxemu_usse1_jit_form *f)
{
	uint32_t iters = f->iters, v;

	for (unsigned int k = 0; iters; k++, iters >>= 1) {
		if (!(iters & 1))
			continue;
		usse1_read(e, t, &f->s1, USSE1_SLOT_SRC1, k, &v);
		usse1_write(e, t, &f->d, USSE1_SLOT_DST, k, v);
	}
}

static void own_bitwise(struct sgxemu *e, struct sgxemu_task *t, const struct sgxemu_usse1_jit_form *f)
{
	uint32_t iters = f->iters, a, b;

	for (unsigned int k = 0; iters; k++, iters >>= 1) {
		if (!(iters & 1))
			continue;
		usse1_read(e, t, &f->s1, USSE1_SLOT_SRC1, k, &a);
		if (f->s2_imm)
			b = f->imm;
		else
			usse1_read(e, t, &f->s2, USSE1_SLOT_SRC2, k, &b);
		if (f->inv)
			b = ~b;
		usse1_write(e, t, &f->d, USSE1_SLOT_DST, k, bitwise_op(f->op, a, b));
	}
}

/*
 * fmad source or destination @o at repeat @k as usse1_float.c's opnd_at() finds it (an f32
 * operand): @a, and the k to hand usse1_read() or usse1_write() for the MOE's own stepping
 */
static unsigned int fl_at(const struct usse1_opnd *o, uint8_t step, unsigned int k,
			  struct usse1_opnd *a)
{
	*a = *o;
	if (!k || step == SGXEMU_USSE1_JIT_STEP_NONE)
		return 0;
	if (step == SGXEMU_USSE1_JIT_STEP_MOE)
		return k;
	if (o->kind != USSE1_KIND_IMM)
		a->num = (uint32_t)((int)o->num + (int)k);
	return 0;
}

static void own_fmad(struct sgxemu *e, struct sgxemu_task *t, const struct sgxemu_usse1_jit_form *f)
{
	const struct usse1_opnd *src[SGXEMU_USSE1_JIT_SRCS] = { &f->s0, &f->s1, &f->s2 };
	static const unsigned int slot[SGXEMU_USSE1_JIT_SRCS] = {
		USSE1_SLOT_SRC0, USSE1_SLOT_SRC1, USSE1_SLOT_SRC2,
	};
	uint32_t iters = f->iters;

	for (unsigned int k = 0; iters; k++, iters >>= 1) {
		uint32_t v[SGXEMU_USSE1_JIT_SRCS];
		struct usse1_opnd a;
		unsigned int rk;

		if (!(iters & 1))
			continue;
		for (unsigned int i = 0; i < SGXEMU_USSE1_JIT_SRCS; i++) {
			rk = fl_at(src[i], f->step[i], k, &a);
			usse1_read(e, t, &a, slot[i], rk, &v[i]);
		}
		rk = fl_at(&f->d, f->dstep, k, &a);
		usse1_write(e, t, &a, USSE1_SLOT_DST, rk, sgxemu_usse1_fmad(f->sub, f->mods,
									    v[0], v[1], v[2]));
	}
}

bool usse1_jit_run_own(struct sgxemu *e, struct sgxemu_task *t, const struct usse1_jit_word *d)
{
	const struct sgxemu_usse1_jit_form *f = &d->f;
	uint32_t next = t->pc + USSE1_INSN_BYTES;

	own_count(e, t, d);
	if (!pred_holds(t, f->pred)) {
		/* skipped, [end] or not */
		t->pc = next;
		return true;
	}
	switch (f->kind) {
	case SGXEMU_USSE1_JIT_MOV:
		own_mov(e, t, f);
		break;
	case SGXEMU_USSE1_JIT_BITWISE:
		own_bitwise(e, t, f);
		break;
	case SGXEMU_USSE1_JIT_FMAD:
		own_fmad(e, t, f);
		break;
	case SGXEMU_USSE1_JIT_LIMM:
		usse1_write(e, t, &f->d, USSE1_SLOT_DST, 0, f->imm);
		break;
	case SGXEMU_USSE1_JIT_BA:
		if (f->link)
			t->link = next;
		next = t->code_base + (uint32_t)f->target * USSE1_INSN_BYTES;
		break;
	case SGXEMU_USSE1_JIT_BR:
		if (f->link)
			t->link = next;
		next = t->pc + (uint32_t)f->target * USSE1_INSN_BYTES;
		break;
	case SGXEMU_USSE1_JIT_LAPC:
		next = t->link;
		break;
	case SGXEMU_USSE1_JIT_PHASI:
		if (f->fa44)
			t->ran_fa44 = true;
		if (!f->end) {
			t->phase1 = t->code_base + (uint32_t)f->target * USSE1_INSN_BYTES;
			t->has_phase1 = true;
		}
		break;
	default:	/* nop, idf, wdf */
		break;
	}
	if (f->end)
		return false;
	t->pc = next;
	return true;
}

/* ---- SGXEMU_JIT=2: the back end's ops (usse2_jit_x86.c) ---------------------- */

/* operand @o of slot @slot at repeat @k, where usse1_opnd.c would find it under @t's MOE */
static bool x86_opnd(const struct sgxemu_task *t, const struct usse1_opnd *o, unsigned int slot,
		     unsigned int k, bool write, struct jit_x86_opnd *x)
{
	uint32_t n;

	switch (o->kind) {
	case USSE1_KIND_R:
		n = usse1_moe_step(t, slot, k, o->num) % USSE1_REGS;
		/* i<n> aliases r(124 + n) */
		if (n >= USSE1_IREG_ALIAS_FIRST)
			*x = (struct jit_x86_opnd){ JIT_X86_BANK_I, n - USSE1_IREG_ALIAS_FIRST };
		else
			*x = (struct jit_x86_opnd){ JIT_X86_BANK_R, n };
		return true;
	case USSE1_KIND_O:
		n = usse1_moe_step(t, slot, k, o->num) % SGXEMU_USSE_OUTPUTS;
		*x = (struct jit_x86_opnd){ JIT_X86_BANK_O, n };
		return true;
	case USSE1_KIND_PA:
		n = usse1_moe_step(t, slot, k, o->num) % USSE1_REGS;
		*x = (struct jit_x86_opnd){ JIT_X86_BANK_PA, n };
		return true;
	case USSE1_KIND_SA:
		n = usse1_moe_step(t, slot, k, o->num) % USSE1_REGS;
		*x = (struct jit_x86_opnd){ JIT_X86_BANK_SA, n };
		return true;
	case USSE1_KIND_I:
		n = usse1_moe_step(t, slot, k, o->num) % USSE1_IREGS;
		*x = (struct jit_x86_opnd){ JIT_X86_BANK_I, n };
		return true;
	case USSE1_KIND_C:
		if (write)
			return false;
		n = usse1_moe_step(t, slot, k, o->num) % USSE1_CONSTS;
		*x = (struct jit_x86_opnd){ JIT_X86_BANK_IMM, usse1_const(n) };
		return true;
	case USSE1_KIND_IMM:
		if (write)
			return false;
		*x = (struct jit_x86_opnd){ JIT_X86_BANK_IMM, o->num };
		return true;
	}
	/* an indexed operand reads idx1 or idx2 as it runs: its handler */
	return false;
}

static uint8_t x86_bw(uint8_t op)
{
	switch (op) {
	case SGXEMU_USSE_BW_AND: return JIT_X86_AND;
	case SGXEMU_USSE_BW_OR: return JIT_X86_OR;
	case SGXEMU_USSE_BW_XOR: return JIT_X86_XOR;
	case SGXEMU_USSE_BW_SHL: return JIT_X86_SHL;
	case SGXEMU_USSE_BW_SHR: return JIT_X86_SHR;
	case SGXEMU_USSE_BW_ASR: return JIT_X86_ASR;
	}
	return JIT_X86_ROL;
}

/* own_mov()'s and own_bitwise()'s iterations as lanes */
static bool x86_lanes(const struct sgxemu_task *t, const struct sgxemu_usse1_jit_form *f,
		      struct jit_x86_op *op)
{
	uint32_t iters = f->iters;

	for (unsigned int k = 0; iters; k++, iters >>= 1) {
		struct jit_x86_lane *l;

		if (!(iters & 1))
			continue;
		if (op->lanes == JIT_X86_LANES_MAX)
			return false;
		l = &op->lane[op->lanes++];
		if (!x86_opnd(t, &f->s1, USSE1_SLOT_SRC1, k, false, &l->s1) ||
		    !x86_opnd(t, &f->d, USSE1_SLOT_DST, k, true, &l->d))
			return false;
		if (f->kind == SGXEMU_USSE1_JIT_MOV)
			continue;
		if (f->s2_imm)
			l->s2 = (struct jit_x86_opnd){ JIT_X86_BANK_IMM, f->inv ? ~f->imm : f->imm };
		else if (!x86_opnd(t, &f->s2, USSE1_SLOT_SRC2, k, false, &l->s2))
			return false;
		else if (l->s2.bank == JIT_X86_BANK_IMM && f->inv)
			l->s2.num = ~l->s2.num;		/* a constant: inverted here, as an immediate */
	}
	return true;
}

/* own_fmad()'s iterations as lanes */
static bool x86_fmad_lanes(const struct sgxemu_task *t, const struct sgxemu_usse1_jit_form *f,
			   struct jit_x86_op *op)
{
	const struct usse1_opnd *src[SGXEMU_USSE1_JIT_SRCS] = { &f->s0, &f->s1, &f->s2 };
	static const unsigned int slot[SGXEMU_USSE1_JIT_SRCS] = {
		USSE1_SLOT_SRC0, USSE1_SLOT_SRC1, USSE1_SLOT_SRC2,
	};
	uint32_t iters = f->iters;

	for (unsigned int k = 0; iters; k++, iters >>= 1) {
		struct jit_x86_opnd *x[SGXEMU_USSE1_JIT_SRCS];
		struct jit_x86_lane *l;
		struct usse1_opnd a;
		unsigned int rk;

		if (!(iters & 1))
			continue;
		if (op->lanes == JIT_X86_LANES_MAX)
			return false;
		l = &op->lane[op->lanes++];
		x[0] = &l->s0;
		x[1] = &l->s1;
		x[2] = &l->s2;
		for (unsigned int i = 0; i < SGXEMU_USSE1_JIT_SRCS; i++) {
			rk = fl_at(src[i], f->step[i], k, &a);
			if (!x86_opnd(t, &a, slot[i], rk, false, x[i]))
				return false;
		}
		rk = fl_at(&f->d, f->dstep, k, &a);
		if (!x86_opnd(t, &a, USSE1_SLOT_DST, rk, true, &l->d))
			return false;
	}
	return true;
}

bool usse1_jit_x86_op(const struct usse1_jit_word *d, const struct sgxemu_task *t,
		      struct jit_x86_op *op)
{
	const struct sgxemu_usse1_jit_form *f = &d->f;

	memset(op, 0, sizeof(*op));
	op->u1 = true;
	op->w = d->w;
	op->tflags = f->tflags;
	op->pred = f->pred;
	switch (f->kind) {
	case SGXEMU_USSE1_JIT_MOV:
	case SGXEMU_USSE1_JIT_BITWISE:
		op->end = f->end;
		op->kind = JIT_X86_U1_ALU;
		op->bw = f->kind == SGXEMU_USSE1_JIT_MOV ? JIT_X86_MOV : x86_bw(f->op);
		op->inv = f->kind == SGXEMU_USSE1_JIT_BITWISE && f->inv && !f->s2_imm;
		return x86_lanes(t, f, op);
	case SGXEMU_USSE1_JIT_LIMM:
		op->end = f->end;
		op->kind = JIT_X86_U1_ALU;
		op->bw = JIT_X86_MOV;
		op->lanes = 1;
		op->lane[0].s1 = (struct jit_x86_opnd){ JIT_X86_BANK_IMM, f->imm };
		return x86_opnd(t, &f->d, USSE1_SLOT_DST, 0, true, &op->lane[0].d);
	case SGXEMU_USSE1_JIT_BA:
	case SGXEMU_USSE1_JIT_BR:
	case SGXEMU_USSE1_JIT_LAPC:
		op->kind = JIT_X86_U1_BRANCH;
		op->branch = f->kind == SGXEMU_USSE1_JIT_BA ? JIT_X86_BRANCH_BA :
			     f->kind == SGXEMU_USSE1_JIT_BR ? JIT_X86_BRANCH_BR : JIT_X86_BRANCH_LAPC;
		op->link = f->link;
		op->target = (uint32_t)f->target * USSE1_INSN_BYTES;
		return true;
	case SGXEMU_USSE1_JIT_FMAD:
		op->end = f->end;
		op->kind = JIT_X86_U1_FMAD;
		op->fmad = f->sub;
		op->mods = f->mods;
		return x86_fmad_lanes(t, f, op);
	case SGXEMU_USSE1_JIT_NOTHING:
		op->kind = JIT_X86_NOTHING;
		return true;
	case SGXEMU_USSE1_JIT_PHASI:
		op->end = f->end;
		op->kind = JIT_X86_U1_PHASI;
		op->fa44 = f->fa44;
		op->target = (uint32_t)f->target * USSE1_INSN_BYTES;
		return true;
	}
	return false;
}
