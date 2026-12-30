/* SPDX-License-Identifier: MIT */
/* Copyright © 2026 Andrew Haines */

/*
 * The code cache's x86-64 back end (SGXEMU_JIT=2, usse2_jit_x86.c): a private stretch of
 * a code page made into one host function. A word with a translation of its own becomes a
 * few host instructions; any other becomes a call of its handler, so the function does
 * exactly what running the stretch's handlers one after another does. Elsewhere than on
 * an x86-64 host jit_x86_create() gives NULL and the cache stays at SGXEMU_JIT=1.
 *
 * A USSE1 word (usse1_jit.c) comes with its operands already resolved for the MOE state
 * it was compiled under, iteration by iteration: the function then starts with a guard that
 * compares the task's MOE state with that one, and returns false, having done nothing, when
 * they differ. Its words also keep the task's history ring, as usse1.c's exec() does.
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
	JIT_X86_RELEASE,	/* release #s2: the lock freed (usse2.c lock_release()) */
	JIT_X86_MOE_SET,	/* smoa, smbo: the task's MOE offsets set to moe_val */
	JIT_X86_U1_ALU,		/* USSE1 mov and bitwise: per lane d = s1, or d = s1 op s2 */
	JIT_X86_U1_BRANCH,	/* USSE1 ba, br and lapc: the stretch's last word */
	JIT_X86_U1_PHASI,	/* USSE1 phas.i with no [end]: phase 1's address */
	JIT_X86_U1_FMAD,	/* USSE1 fmad, fadm, fmsa: per lane d = f(s0, s1, s2), f32 */
};

/* the banks an operand lies in: a register file of the task's, the core's sa, an immediate */
enum jit_x86_bank { JIT_X86_BANK_R, JIT_X86_BANK_O, JIT_X86_BANK_PA, JIT_X86_BANK_SA,
		    JIT_X86_BANK_IMM, JIT_X86_BANK_I };	/* I: a USSE1 task's i0-i3 */

struct jit_x86_opnd {
	uint8_t bank;		/* enum jit_x86_bank */
	uint32_t num;		/* the register (a repeat steps it, wrapping in its bank), or the value */
};

/* the bitwise ops: those of SGXEMU_USSE_BW_* the back end translates */
enum jit_x86_bw { JIT_X86_AND, JIT_X86_OR, JIT_X86_XOR, JIT_X86_SHL, JIT_X86_SHR,
		  JIT_X86_ASR, JIT_X86_ROL, JIT_X86_MOV };	/* MOV: USSE1 lanes, d = s1 */

/* JIT_X86_U1_ALU: one iteration's operands, resolved (a USSE1 word runs up to 16) */
#define JIT_X86_LANES_MAX	16
struct jit_x86_lane {
	struct jit_x86_opnd d, s1, s2;
	struct jit_x86_opnd s0;		/* JIT_X86_U1_FMAD */
};

/* JIT_X86_U1_BRANCH's forms */
enum jit_x86_branch { JIT_X86_BRANCH_BA, JIT_X86_BRANCH_BR, JIT_X86_BRANCH_LAPC };

/* a task's MOE operand offsets (sgxemu_int.h SGXEMU_MOE_OPERANDS) */
#define JIT_X86_MOE_OPERANDS	4

typedef bool (*jit_x86_handler)(struct sgxemu *e, struct sgxemu_task *t, const void *arg);

struct jit_x86_op {
	uint8_t kind;		/* enum jit_x86_kind */
	uint8_t pred;		/* pred3's numbering, 0 always .. 6 !p1 */
	uint8_t bw;		/* JIT_X86_BITWISE: enum jit_x86_bw */
	uint8_t rpt;		/* JIT_X86_BITWISE: repeats after the first */
	bool inv;		/* JIT_X86_BITWISE: s2 inverted first (an immediate s2 comes inverted) */
	struct jit_x86_opnd d, s1, s2;
	int16_t moe_val[JIT_X86_MOE_OPERANDS];	/* JIT_X86_MOE_SET */
	jit_x86_handler fn;	/* JIT_X86_CALL */
	const void *arg;
	/* the USSE1 kinds */
	bool u1;		/* a USSE1 word: it keeps the history ring and its time flags */
	uint8_t lanes;		/* JIT_X86_U1_ALU: its lanes */
	uint8_t branch;		/* JIT_X86_U1_BRANCH: enum jit_x86_branch */
	bool link;		/* JIT_X86_U1_BRANCH: ba and br also set the link register */
	bool fa44;		/* JIT_X86_U1_PHASI: the task's ran_fa44 too */
	bool end;		/* a USSE1 word's [end]: the last op, the task ends if its predicate holds */
	uint8_t fmad;		/* JIT_X86_U1_FMAD: SGXEMU_USSE1_JIT_FMAD_* (usse1.h) */
	uint8_t mods;		/* JIT_X86_U1_FMAD: SGXEMU_USSE1_JIT_S*_FLAG, the sources' modifiers */
	uint32_t tflags;	/* sgxemu_usse1_time_flags() of the word */
	uint32_t target;	/* in bytes: br from the word, ba and phas.i from the code base */
	uint64_t w;		/* the word, for the history ring */
	struct jit_x86_lane lane[JIT_X86_LANES_MAX];
};

/* a function's guard: @len bytes of the task at @off (a multiple of 4, at most 16) */
#define JIT_X86_GUARD_BYTES_MAX	16
struct jit_x86_guard {
	uint32_t off, len;
	uint8_t key[JIT_X86_GUARD_BYTES_MAX];
};

/* what a function gives back: its guard turned it back (nothing ran), it ran, or the task
 * ended at its last word ([end]) */
#define JIT_X86_TURNED_BACK	0
#define JIT_X86_RAN		1
#define JIT_X86_ENDED		2
typedef int (*jit_x86_stretch)(struct sgxemu *e, struct sgxemu_task *t);

struct jit_x86;
struct jit_x86 *jit_x86_create(void);
void jit_x86_destroy(struct jit_x86 *x);
/*
 * The @n words @ops from device address @pc as one function, with guard @g first (NULL:
 * none); NULL when the buffer is full: jit_x86_reset() it, which drops every function
 * made so far.
 */
jit_x86_stretch jit_x86_compile(struct jit_x86 *x, uint32_t pc, const struct jit_x86_op *ops,
				unsigned int n, const struct jit_x86_guard *g);
void jit_x86_reset(struct jit_x86 *x);

#endif /* SGXEMU_USSE2_JIT_X86_H */
