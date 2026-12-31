/* SPDX-License-Identifier: MIT */
/* Copyright © 2026 Joseph Telaak */

/*
 * The USSE1 (SGX530, SGX535, SGX545): the parts of a word every class shares, and its
 * operands. Encodings are mesa/src/sgx/isa/sgx.xml's; what they mean is docs/ISA.md's
 * ("Encoding conventions", "Registers"). Bit n of the 64-bit word is l<n> for n < 32 and
 * h<n - 32> above, as ISA.md writes them.
 *
 * usse1_opnd.c reads and writes operands; usse1.c runs the moves, test, testmask,
 * bitwise, integer, memory and special classes and owns the task's entry points;
 * usse1_float.c runs the float, pack, efo, lowp and dual-issue classes.
 */
#ifndef SGXEMU_USSE1_H
#define SGXEMU_USSE1_H

#include "sgxemu_int.h"

/* a field of the word: bits lo..hi of the 64-bit word, low word first */
#define USSE1_F(w, lo, hi)	((uint32_t)(((w) >> (lo)) & ((1ull << ((hi) - (lo) + 1)) - 1)))
#define USSE1_B(w, pos)		((uint32_t)(((w) >> (pos)) & 1))
/* h<n>, the high word's bit n, as a position in the 64-bit word */
#define USSE1_H(n)		(32 + (n))

#define USSE1_INSN_BYTES	8

/* ---- every class (ISA.md "Common fields") -------------------------------- */
#define USSE1_CLASS_LO		USSE1_H(27)
#define USSE1_CLASS_HI		USSE1_H(31)
#define   USSE1_CLASS_VAL_FMAD		0x00	/* float 3-source */
#define   USSE1_CLASS_VAL_FSCALAR	0x01
#define   USSE1_CLASS_VAL_FDP		0x02
#define   USSE1_CLASS_VAL_FMINMAX	0x03
#define   USSE1_CLASS_VAL_FDERIV	0x04
#define   USSE1_CLASS_VAL_MOV		0x05
#define   USSE1_CLASS_VAL_FMAD16	0x06
#define   USSE1_CLASS_VAL_EFO		0x07
#define   USSE1_CLASS_VAL_PCK		0x08
#define   USSE1_CLASS_VAL_TEST		0x09
#define   USSE1_CLASS_VAL_ANDOR		0x0a
#define   USSE1_CLASS_VAL_XOR		0x0b
#define   USSE1_CLASS_VAL_SHL		0x0c
#define   USSE1_CLASS_VAL_SHR		0x0d
#define   USSE1_CLASS_VAL_RLP		0x0e
#define   USSE1_CLASS_VAL_TESTMASK	0x0f
#define   USSE1_CLASS_VAL_SOP2		0x10
#define   USSE1_CLASS_VAL_SOP3		0x11
#define   USSE1_CLASS_VAL_SOPWM		0x12
#define   USSE1_CLASS_VAL_IMA8		0x13
#define   USSE1_CLASS_VAL_IMA16		0x14
#define   USSE1_CLASS_VAL_IMAE		0x15
#define   USSE1_CLASS_VAL_16		0x16
#define   USSE1_CLASS_VAL_17		0x17
#define   USSE1_CLASS_VAL_DOT		0x18
#define   USSE1_CLASS_VAL_FPMA		0x19
#define   USSE1_CLASS_VAL_1A		0x1a
#define   USSE1_CLASS_VAL_FDUAL		0x1b
#define   USSE1_CLASS_VAL_SMP		0x1c
#define   USSE1_CLASS_VAL_LD		0x1d
#define   USSE1_CLASS_VAL_ST		0x1e
#define   USSE1_CLASS_VAL_SPECIAL	0x1f
/* the ALU classes' predicate (PRED3): 0 always, 1-4 p0-p3, 5 !p0, 6 !p1, 7 pn */
#define USSE1_PRED3_LO		USSE1_H(24)
#define USSE1_PRED3_HI		USSE1_H(26)
#define   USSE1_PRED3_VAL_PN		7
#define USSE1_SKIPINV_POS	USSE1_H(23)
#define USSE1_FMT_SEL_POS	USSE1_H(22)	/* format select, float classes */
#define USSE1_RCNT_POS		USSE1_H(21)	/* h12-15 is a repeat count, not a mask */
#define USSE1_SYNCS_POS		USSE1_H(20)
#define USSE1_END_POS		USSE1_H(18)
#define USSE1_RPTMASK_LO	USSE1_H(12)	/* repeat - 1, or the mask */
#define USSE1_RPTMASK_HI	USSE1_H(15)
#define USSE1_NOSCHED_POS	USSE1_H(11)

/* ---- operand slots (ISA.md "Operand slots and bank codes") --------------- */
#define USSE1_DST_NUM_LO	21
#define USSE1_DST_NUM_HI	27
#define USSE1_DST_BANK_LO	USSE1_H(0)
#define USSE1_DST_BANK_HI	USSE1_H(1)
#define USSE1_DST_EXT_POS	USSE1_H(19)
#define USSE1_SRC0_NUM_LO	14
#define USSE1_SRC0_NUM_HI	20
#define USSE1_SRC0_BANK_POS	USSE1_H(2)
#define USSE1_SRC1_NUM_LO	7
#define USSE1_SRC1_NUM_HI	13
#define USSE1_SRC1_BANK_LO	30
#define USSE1_SRC1_BANK_HI	31
#define USSE1_SRC1_EXT_POS	USSE1_H(17)
#define USSE1_SRC2_NUM_LO	0
#define USSE1_SRC2_NUM_HI	6
#define USSE1_SRC2_BANK_LO	28
#define USSE1_SRC2_BANK_HI	29
#define USSE1_SRC2_EXT_POS	USSE1_H(16)
/* src0's extension bit is the class's: efo h6, ima32 h15, smp/ld/st h18, emit and the
 * visibility tests h19; the float classes have none */
#define USSE1_SRC0_EXT_EFO_POS		USSE1_H(6)
#define USSE1_SRC0_EXT_IMA32_POS	USSE1_H(15)
#define USSE1_SRC0_EXT_MEM_POS		USSE1_H(18)
#define USSE1_SRC0_EXT_EMIT_POS		USSE1_H(19)
#define USSE1_SRC0_EXT_NONE		(-1)

/* a register file's size: r, pa, sa and o are 7-bit numbers */
#define USSE1_REGS			128
/* i<n> in a slot that can't name the internal bank is r(124 + n) (ISA.md "Registers") */
#define USSE1_IREG_ALIAS_FIRST		124
#define USSE1_IREGS			4
/* c<n> is n below 64; g<n> is n + 64 on the same bank */
#define USSE1_CONSTS			64
#define USSE1_GREG_FIRST_NUM		64

/* What an operand is. */
enum usse1_kind {
	USSE1_KIND_R,
	USSE1_KIND_O,
	USSE1_KIND_PA,
	USSE1_KIND_SA,
	USSE1_KIND_IX,		/* bank[idx<k>+off] */
	USSE1_KIND_C,		/* a hardware constant c0-c63 */
	USSE1_KIND_G,		/* a special register g<n> */
	USSE1_KIND_IMM,
	USSE1_KIND_I,		/* an internal register i0-i3 */
	USSE1_KIND_IDX,		/* an index register, as a destination */
	USSE1_KIND_NONE,
};

/*
 * How a slot's number reads (sgx.xml's MODE): plain 7-bit numbers, format select
 * (the class's own bit: F16 in the float classes, C10 on test's group-2 ALU ops) or
 * format control (program state, setfc: C10 in the sop/dot/ima8/fpma classes, F16 in
 * efo). Under any of them, bit 6 of the field flags the operand and the number is 6 bits.
 */
enum usse1_mode {
	USSE1_MODE_PLAIN,
	USSE1_MODE_SEL_F16,
	USSE1_MODE_SEL_C10,
	USSE1_MODE_FC_C10,
	USSE1_MODE_FC_F16,
};

enum usse1_fmt {
	USSE1_FMT_F32,		/* a whole 32-bit register (or an integer) */
	USSE1_FMT_F16,		/* a 16-bit half of a register, or an F16-flagged operand */
	USSE1_FMT_C10,		/* a C10 (10-bit color) operand */
};

struct usse1_opnd {
	uint8_t kind;		/* USSE1_KIND_* */
	uint8_t fmt;		/* USSE1_FMT_* */
	uint8_t half;		/* F16 r, o, pa, sa: 0 the low half, 1 the high */
	uint8_t ibank;		/* indexed: USSE1_KIND_R, _O, _PA or _SA */
	uint8_t idx;		/* indexed: 1 or 2 (idx1, idx2) */
	uint32_t num;		/* the register, constant, g number, immediate or offset */
};

/* the format control's two enables (setfc), and their program-start values (ISA.md, MOE op 5) */
#define USSE1_FC_EFO_F16_SHIFT		0
#define USSE1_FC_EFO_F16_FLAG		BIT(USSE1_FC_EFO_F16_SHIFT)
#define USSE1_FC_C10_SHIFT		1
#define USSE1_FC_C10_FLAG		BIT(USSE1_FC_C10_SHIFT)
#define USSE1_FC_START_RAW		USSE1_FC_C10_FLAG

/* the slot's raw bits: number | bank << 7 | extension << 9 (src0: | extension << 8) */
uint32_t usse1_dst_raw(uint64_t w);
uint32_t usse1_src1_raw(uint64_t w);
uint32_t usse1_src2_raw(uint64_t w);
/* @ext_pos: the class's src0 extension bit, or USSE1_SRC0_EXT_NONE */
uint32_t usse1_src0_raw(uint64_t w, int ext_pos);

/* an operand from a slot's raw bits, read in @mode */
struct usse1_opnd usse1_dst(uint32_t raw, enum usse1_mode mode);
struct usse1_opnd usse1_src(uint32_t raw, enum usse1_mode mode);
struct usse1_opnd usse1_src0(uint32_t raw, enum usse1_mode mode);

/* the format-control mode of the sop/dot/ima8/fpma classes and of efo, for task @t */
enum usse1_mode usse1_fc_mode_c10(const struct sgxemu_task *t);
enum usse1_mode usse1_fc_mode_efo(const struct sgxemu_task *t);

/*
 * The 32-bit register an operand names, at repeat @k: a register operand steps by the
 * MOE increment of its operand slot (@slot: 0 dst, 1 src0, 2 src1, 3 src2), or its swizzle
 * picks the register (smlsi). An F16 operand's register is the one holding its half;
 * the class reads or writes the half itself (usse1_half_get(), usse1_half_set()).
 * false: the operand has nothing the model can read (an unmodeled g register, say).
 */
#define USSE1_SLOT_DST			0
#define USSE1_SLOT_SRC0			1
#define USSE1_SLOT_SRC1			2
#define USSE1_SLOT_SRC2			3
#define USSE1_SLOTS			4
bool usse1_read(struct sgxemu *e, struct sgxemu_task *t, const struct usse1_opnd *o,
		unsigned int slot, unsigned int k, uint32_t *v);
bool usse1_write(struct sgxemu *e, struct sgxemu_task *t, const struct usse1_opnd *o,
		 unsigned int slot, unsigned int k, uint32_t v);
/* the register number a register operand @n of slot @slot names at repeat @k, as
 * usse1_read() and usse1_write() step it (before its bank's wrap) */
uint32_t usse1_moe_step(const struct sgxemu_task *t, unsigned int slot, unsigned int k, uint32_t n);

/* an F16 operand's 16 bits in the register usse1_read() gave, and a write of them */
static inline uint16_t usse1_half_get(const struct usse1_opnd *o, uint32_t reg)
{
	return o->half ? (uint16_t)(reg >> 16) : (uint16_t)reg;
}

static inline uint32_t usse1_half_set(const struct usse1_opnd *o, uint32_t reg, uint16_t v)
{
	return o->half ? (reg & 0x0000ffffu) | (uint32_t)v << 16 : (reg & 0xffff0000u) | v;
}

/* the predicate field (PRED3) holds for @t; false with *bad set for pn, which isn't modeled */
bool usse1_pred3(const struct sgxemu_task *t, unsigned int p, bool *bad);
/* the short predicate (PRED2): 0 always, 1 p0, 2 p1, 3 !p0 */
bool usse1_pred2(const struct sgxemu_task *t, unsigned int p);

/* operand text in sgx-disasm's words (r3, pa[idx1+2], c52, g17, #5, i1, r3.f16.hi, pa4.c10) */
int usse1_opnd_text(char *buf, size_t len, const struct usse1_opnd *o);

/* the hardware constant c<n> (ISA.md "Hardware constants"), as its 32 bits */
uint32_t usse1_const(unsigned int n);

/*
 * The BIF requestor bit a USSE access faults as. ISA.md ("Special registers") has a
 * fragment st's fault as BIF_INT_STAT 0x000d0400 (bit 10); model: code fetches, loads
 * and the PDS's reads fault on the same bit, which no doc gives.
 */
#define USSE1_BIF_REQ_USSE_SHIFT	10

/* an emit's fields (ISA.md hw 1f "other", op 3) */
struct usse1_emit {
	unsigned int tgt;		/* 0-3: t0-t3 */
	struct usse1_opnd s0, s1, s2;
	uint32_t imm;			/* the 14-bit immediate */
	unsigned int n;			/* h0-1 + h9 */
	bool f10, f12, f13, f3_20, end;
};

/*
 * The core's side of an emit by task @t: t2 starts a PDS task, t1 and t3 hand a vertex
 * or the state block to the MTE, t0 is the pixel event's. Implemented per family
 * (sgx545.c); false if the model doesn't run the form, and the task then stops.
 */
bool sgxemu_usse1_emit(struct sgxemu *e, struct sgxemu_task *t, const struct usse1_emit *em);

/*
 * usse1.c: the task's entry points, as usse2.c's sgxemu_usse_* (usse2.c calls these on a
 * USSE1 profile). _task_init sets what a USSE1 task starts with (format control, MOE).
 * _format prints any word in sgx-disasm's words, @fc being the format control in force.
 */
void sgxemu_usse1_task_init(struct sgxemu_task *t);
bool sgxemu_usse1_step(struct sgxemu *e, uint64_t *budget);
int sgxemu_usse1_task_step(struct sgxemu *e, struct sgxemu_task *t);
bool sgxemu_usse1_run(struct sgxemu *e, struct sgxemu_task *t, uint64_t budget);
/* usse1_float.c: an IEEE half as f32 bits */
uint32_t sgxemu_usse1_f16_bits(uint16_t h);
uint16_t sgxemu_usse1_f16_of_bits(uint32_t f);
int sgxemu_usse1_format(uint64_t w, uint8_t fc, char *buf, size_t len);

/*
 * usse1_float.c: the float, scalar, dot, min/max, derivative, fmad16, efo, pack,
 * sop2/sop3/sopwm, ima8, dot3/dot4, fpma and fdual classes. _exec runs
 * word @w if it is one of theirs: SGXEMU_FLOAT_NOT_MINE, _RAN, _ENDED or _FAILED (the
 * error is set), as usse2_float.c's do. _format prints it in sgx-disasm's words and
 * returns the length, or -1 if it is not theirs.
 */
int sgxemu_usse1_float_exec(struct sgxemu *e, struct sgxemu_task *t, uint64_t w);
/*
 * usse1_smp.c: run an smp word (ISA.md hw 1c, TEX.md): its predicate already passed.
 * SGXEMU_FLOAT_RAN, _ENDED (its [end]) or _FAILED (the error set).
 */
int sgxemu_usse1_smp_exec(struct sgxemu *e, struct sgxemu_task *t, uint64_t w);
int sgxemu_usse1_float_format(uint64_t w, uint8_t fc, char *buf, size_t len);

/*
 * usse1.c, for the code cache (usse1_jit.c): a word's form, decoded once (an opaque number);
 * the interpreter's run of a word, with its form given or not; a fetch and run of the
 * task's next word (SGXEMU_USSE_FETCH_*, @budget taken one when the fetch worked); the
 * task stopped as the interpreter stops it; and a word's time flags.
 */
int sgxemu_usse1_form(uint64_t w);
bool sgxemu_usse1_exec(struct sgxemu *e, struct sgxemu_task *t, uint64_t w);
bool sgxemu_usse1_exec_form(struct sgxemu *e, struct sgxemu_task *t, uint64_t w, int form);
int sgxemu_usse1_fetch_exec(struct sgxemu *e, struct sgxemu_task *t, uint64_t *budget);
bool sgxemu_usse1_stall(struct sgxemu *e, struct sgxemu_task *t, const char *why);
uint32_t sgxemu_usse1_time_flags(uint64_t w);
/*
 * The forms that reach outside their task, whatever their fields (as usse2_jit.c's
 * reaches_out()): a sample, a derivative, ld and st, and every special word but the
 * branches, the MOE and format-control words, limm, nop, idf, wdf and phas.i.
 */
bool sgxemu_usse1_reaches_out(uint64_t w);
/* the forms that change the MOE state (smlsi, smoa, smr, smbo, imo): the code cache's host
 * code resolves the operands of the words after one at run time, through their handlers */
bool sgxemu_usse1_writes_moe(uint64_t w);

/*
 * The words the code cache runs with handlers of its own: their fields, as usse1.c reads
 * them. A word is described only where its run can't stop the task but by its [end]: every
 * operand is in a bank usse1_read() or usse1_write() always finds, and no field the
 * interpreter stops on is set. Anything else is SGXEMU_USSE1_JIT_OTHER.
 */
#define SGXEMU_USSE1_JIT_OTHER		0
#define SGXEMU_USSE1_JIT_MOV		1	/* mov: d = s1, per iteration */
#define SGXEMU_USSE1_JIT_BITWISE	2	/* and, or, xor, shl, rol, shr, asr */
#define SGXEMU_USSE1_JIT_LIMM		3
#define SGXEMU_USSE1_JIT_BA		4
#define SGXEMU_USSE1_JIT_BR		5
#define SGXEMU_USSE1_JIT_LAPC		6
#define SGXEMU_USSE1_JIT_NOTHING	7	/* nop, idf, wdf */
#define SGXEMU_USSE1_JIT_PHASI		8	/* phas.i: phase 1's address, or the end */
#define SGXEMU_USSE1_JIT_FMAD		9	/* fmad, fadm, fmsa: f32 sources and destination */

/* SGXEMU_USSE1_JIT_FMAD's sub-ops (the word's own numbering) */
#define SGXEMU_USSE1_JIT_FMAD_MAD	0	/* s0 * s1 + s2 */
#define SGXEMU_USSE1_JIT_FMAD_ADM	1	/* (s0 + s1) * s2 */
#define SGXEMU_USSE1_JIT_FMAD_MSA	2	/* s0 * s0 + s1 * s2 */
/* how an fmad operand steps over the repeats: not, by the repeat's number, or by the MOE */
#define SGXEMU_USSE1_JIT_STEP_NONE	0
#define SGXEMU_USSE1_JIT_STEP_ONE	1
#define SGXEMU_USSE1_JIT_STEP_MOE	2
/* an fmad source's modifiers, in jf->mods: absolute value first, then negation */
#define SGXEMU_USSE1_JIT_S0ABS_FLAG	BIT(0)
#define SGXEMU_USSE1_JIT_S0NEG_FLAG	BIT(1)
#define SGXEMU_USSE1_JIT_S1ABS_FLAG	BIT(2)
#define SGXEMU_USSE1_JIT_S1NEG_FLAG	BIT(3)
#define SGXEMU_USSE1_JIT_S2ABS_FLAG	BIT(4)
#define SGXEMU_USSE1_JIT_S2NEG_FLAG	BIT(5)
#define SGXEMU_USSE1_JIT_SRCS		3

struct sgxemu_usse1_jit_form {
	uint8_t kind;			/* SGXEMU_USSE1_JIT_* */
	uint8_t pred;			/* pred3's numbering, 0 always .. 6 !p1 */
	uint8_t op;			/* bitwise: SGXEMU_USSE_BW_* */
	bool end;			/* [end]: the task ends after it (when its predicate holds) */
	bool link;			/* ba, br: the link register takes the next word's address */
	bool inv;			/* bitwise: src2 inverted */
	bool s2_imm;			/* bitwise: src2 is imm */
	bool fa44;			/* phas.i: the event task's opening word (the task's ran_fa44) */
	int form;			/* sgxemu_usse1_form() */
	uint32_t iters;			/* mov, bitwise: the iterations run, as a mask */
	uint32_t imm;			/* limm's value; a bitwise's immediate src2, rotated */
	int32_t target;			/* ba: an instruction index; br: relative, in instructions; phas.i:
					 * phase 1's index */
	uint32_t tflags;		/* sgxemu_usse1_time_flags() */
	uint8_t sub;			/* fmad: SGXEMU_USSE1_JIT_FMAD_* */
	uint8_t mods;			/* fmad: SGXEMU_USSE1_JIT_S*_FLAG */
	uint8_t step[SGXEMU_USSE1_JIT_SRCS];	/* fmad: each source's SGXEMU_USSE1_JIT_STEP_* */
	uint8_t dstep;			/* fmad: the destination's */
	struct usse1_opnd d, s1, s2;
	struct usse1_opnd s0;		/* fmad */
};
bool sgxemu_usse1_jit_describe(const struct sgxemu *e, uint64_t w, struct sgxemu_usse1_jit_form *f);
/*
 * usse1_float.c's part of it: an fmad, fadm or fmsa word's fields (iters, sub, mods,
 * steps, operands, pred), false for any other float word or one whose sources aren't f32
 */
bool sgxemu_usse1_float_describe(const struct sgxemu *e, uint64_t w, struct sgxemu_usse1_jit_form *f);
/* an fmad word's result bits from its sources' bits, as usse1_float.c computes them */
uint32_t sgxemu_usse1_fmad(unsigned int sub, unsigned int mods, uint32_t a, uint32_t b, uint32_t c);

#endif /* SGXEMU_USSE1_H */
