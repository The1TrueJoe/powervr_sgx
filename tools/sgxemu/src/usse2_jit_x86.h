/* SPDX-License-Identifier: MIT */
/* Copyright © 2026 Andrew Haines */

/*
 * The code cache's x86-64 back end (SGXEMU_JIT=2, usse2_jit_x86.c): a private stretch of
 * a code page made into one host function. A word with a translation of its own becomes a
 * few host instructions; any other becomes a call of its handler, so the function does
 * exactly what running the stretch's handlers one after another does. Elsewhere than on
 * an x86-64 host jit_x86_create() gives NULL and the cache stays at SGXEMU_JIT=1.
 */
#ifndef SGXEMU_USSE2_JIT_X86_H
#define SGXEMU_USSE2_JIT_X86_H

#include <stdbool.h>
#include <stdint.h>

struct sgxemu;
struct sgxemu_task;

enum jit_x86_kind {
	JIT_X86_CALL,		/* fn(e, t, arg), with the task's pc and the counter brought up to date */
	JIT_X86_LIMM,		/* d = s2's immediate */
	JIT_X86_BITWISE,	/* d = s1 op s2, rpt + 1 times */
	JIT_X86_NOTHING,	/* nop, wdf and idf */
	JIT_X86_FA44,		/* the task's ran_fa44 */
};

/* the banks an operand lies in: a register file of the task's, the core's sa, an immediate */
enum jit_x86_bank { JIT_X86_BANK_R, JIT_X86_BANK_O, JIT_X86_BANK_PA, JIT_X86_BANK_SA,
		    JIT_X86_BANK_IMM };

struct jit_x86_opnd {
	uint8_t bank;		/* enum jit_x86_bank */
	uint32_t num;		/* the register (a repeat steps it, wrapping in its bank), or the value */
};

/* the bitwise ops: those of SGXEMU_USSE_BW_* the back end translates */
enum jit_x86_bw { JIT_X86_AND, JIT_X86_OR, JIT_X86_XOR, JIT_X86_SHL, JIT_X86_SHR,
		  JIT_X86_ASR, JIT_X86_ROL };

typedef bool (*jit_x86_handler)(struct sgxemu *e, struct sgxemu_task *t, const void *arg);

struct jit_x86_op {
	uint8_t kind;		/* enum jit_x86_kind */
	uint8_t pred;		/* pred3's numbering, 0 always .. 6 !p1 */
	uint8_t bw;		/* JIT_X86_BITWISE: enum jit_x86_bw */
	uint8_t rpt;		/* JIT_X86_BITWISE: repeats after the first */
	bool inv;		/* JIT_X86_BITWISE: s2 inverted first (an immediate s2 comes inverted) */
	struct jit_x86_opnd d, s1, s2;
	jit_x86_handler fn;	/* JIT_X86_CALL */
	const void *arg;
};

typedef void (*jit_x86_stretch)(struct sgxemu *e, struct sgxemu_task *t);

struct jit_x86;
struct jit_x86 *jit_x86_create(void);
void jit_x86_destroy(struct jit_x86 *x);
/*
 * The @n words @ops from device address @pc as one function; NULL when the buffer is
 * full: jit_x86_reset() it, which drops every function made so far.
 */
jit_x86_stretch jit_x86_compile(struct jit_x86 *x, uint32_t pc, const struct jit_x86_op *ops,
				unsigned int n);
void jit_x86_reset(struct jit_x86 *x);

#endif /* SGXEMU_USSE2_JIT_X86_H */
