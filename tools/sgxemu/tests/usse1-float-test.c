// SPDX-License-Identifier: MIT
/* Copyright © 2026 Joseph Telaak */

/*
 * libsgxemu's USSE1 float, pack, efo, lowp and fdual tests. The words and their text come
 * from mesa/src/sgx/isa/tests and tools/usc/cleanroom-tests (sgx-disasm's text); a few
 * set one more flag bit on a corpus word. Each word's text is checked against
 * sgxemu_usse1_float_format(), then the word runs on a task set up by hand.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/usse1.h"

#define TEST_WORD_LOW_BITS 32

static int failures, checks;

#define CHECK(cond, ...) do { \
	checks++; \
	if (!(cond)) { \
		failures++; \
		printf("FAIL %s:%d: ", __func__, __LINE__); \
		printf(__VA_ARGS__); \
		printf("\n"); \
	} \
} while (0)

#define CHECK_EQ(got, want, what) CHECK((got) == (want), "%s: 0x%08x, want 0x%08x", what, \
					  (unsigned int)(got), (unsigned int)(want))

/* a word from its two 32-bit halves, as the corpus prints them (low, high) */
#define W(lo, hi) ((uint64_t)(hi) << TEST_WORD_LOW_BITS | (uint32_t)(lo))

enum kind { K_R, K_O, K_PA, K_I, K_PRED, K_SA };

struct finit { unsigned char kind, reg; uint32_t val; };
struct fcheck { unsigned char kind, reg; uint32_t want; };
struct fcase {
	const char *name;
	uint64_t w;
	const char *text;
	unsigned int ninits;
	struct finit inits[10];
	unsigned int nchecks;
	struct fcheck checks[6];
	int ret;		/* SGXEMU_FLOAT_*: 0 means ran */
	const char *err;	/* for a failed word: a piece of the error */
};

#define F32_ONE		0x3f800000u
#define F32_TWO		0x40000000u
#define F32_THREE	0x40400000u
#define F32_FOUR	0x40800000u

static const struct fcase cases[] = {
	{
		.name = "fmad",
		.w = W(0x00004103, 0x00000000), .text = "fmad r0, r1, r2, r3",
		.ninits = 3,
		.inits = { { K_R, 1, F32_TWO }, { K_R, 2, F32_THREE }, { K_R, 3, F32_ONE } },
		.nchecks = 1,
		.checks = { { K_R, 0, 0x40e00000u } },
	},
	{
		/* 2 * -3 + 1 */
		.name = "fmad neg, abs, to o",
		.w = W(0x00004103, 0x00000031), .text = "fmad o0, r1, -r2, |r3|",
		.ninits = 3,
		.inits = { { K_R, 1, F32_TWO }, { K_R, 2, F32_THREE }, { K_R, 3, 0xbf800000u } },
		.nchecks = 1,
		.checks = { { K_O, 0, 0xc0a00000u } },
	},
	{
		/* |-2| * -|-3| - 1 */
		.name = "fmad abs src0, -abs src1, neg src2",
		.w = W(0x00004103, 0x000000e8), .text = "fmad r0, |r1|, -|r2|, -r3",
		.ninits = 3,
		.inits = { { K_R, 1, 0xc0000000u }, { K_R, 2, 0xc0400000u }, { K_R, 3, F32_ONE } },
		.nchecks = 1,
		.checks = { { K_R, 0, 0xc0e00000u } },
	},
	{
		/* (2 + 3) * 2 */
		.name = "fadm",
		.w = W(0x00004103, 0x00000200), .text = "fadm r0, r1, r2, r3",
		.ninits = 3,
		.inits = { { K_R, 1, F32_TWO }, { K_R, 2, F32_THREE }, { K_R, 3, F32_TWO } },
		.nchecks = 1,
		.checks = { { K_R, 0, 0x41200000u } },
	},
	{
		/* 2 * 2 + 3 * 2 */
		.name = "fmsa",
		.w = W(0x00004103, 0x00000400), .text = "fmsa r0, r1, r2, r3",
		.ninits = 3,
		.inits = { { K_R, 1, F32_TWO }, { K_R, 2, F32_THREE }, { K_R, 3, F32_TWO } },
		.nchecks = 1,
		.checks = { { K_R, 0, 0x41200000u } },
	},
	{
		/* halves 2.0, 3.0, 1.0: 2 * 3 + 1 */
		.name = "fmad f16 format-select reads",
		.w = W(0x0070e249, 0x00400000),
		.text = "fmad r3, r1.f16.hi, r2.f16.lo, r4.f16.hi [fmt]",
		.ninits = 3,
		.inits = {
			{ K_R, 1, 0x40000000u }, { K_R, 2, 0x12344200u }, { K_R, 4, 0x3c00abcdu },
		},
		.nchecks = 1,
		.checks = { { K_R, 3, 0x40e00000u } },
	},
	{
		/* r8 doesn't step: 1 * 2 + 1, 2 * 2 + 1, 3 * 2 + 1 */
		.name = "fmad repeat inc0 inc1",
		.w = W(0x01800208, 0x0000e000), .text = "fmad r12, r0, r4, r8 [rpt=3 inc0 inc1]",
		.ninits = 7,
		.inits = {
			{ K_R, 0, F32_ONE }, { K_R, 1, F32_TWO }, { K_R, 2, F32_THREE },
			{ K_R, 4, F32_TWO }, { K_R, 5, F32_TWO }, { K_R, 6, F32_TWO },
			{ K_R, 8, F32_ONE },
		},
		.nchecks = 3,
		.checks = {
			{ K_R, 12, F32_THREE }, { K_R, 13, 0x40a00000u }, { K_R, 14, 0x40e00000u },
		},
	},
	{
		.name = "fmad predicated off",
		.w = W(0x00208184, 0x01000000), .text = "(p0) fmad r1, r2, r3, r4",
		.ninits = 5,
		.inits = {
			{ K_PRED, 0, 0 }, { K_R, 1, 0x11111111u }, { K_R, 2, F32_TWO },
			{ K_R, 3, F32_THREE }, { K_R, 4, F32_ONE },
		},
		.nchecks = 1,
		.checks = { { K_R, 1, 0x11111111u } },
	},
	{
		.name = "fmad predicated on",
		.w = W(0x00208184, 0x01000000), .text = "(p0) fmad r1, r2, r3, r4",
		.ninits = 5,
		.inits = {
			{ K_PRED, 0, 1 }, { K_R, 1, 0x11111111u }, { K_R, 2, F32_TWO },
			{ K_R, 3, F32_THREE }, { K_R, 4, F32_ONE },
		},
		.nchecks = 1,
		.checks = { { K_R, 1, 0x40e00000u } },
	},
	{
		.name = "fmad end",
		.w = W(0x00004103, 0x00040000), .text = "fmad r0, r1, r2, r3 [end]",
		.ninits = 3,
		.inits = { { K_R, 1, F32_TWO }, { K_R, 2, F32_THREE }, { K_R, 3, F32_ONE } },
		.nchecks = 1,
		.checks = { { K_R, 0, 0x40e00000u } },
		.ret = SGXEMU_FLOAT_ENDED,
	},
	{
		/* model: a skipped word is skipped, [end] and all (as usse1.c and emu.py) */
		.name = "fmad predicated off end",
		.w = W(0x00208184, 0x01040000), .text = "(p0) fmad r1, r2, r3, r4 [end]",
		.ninits = 2,
		.inits = { { K_PRED, 0, 0 }, { K_R, 1, 0x11111111u } },
		.nchecks = 1,
		.checks = { { K_R, 1, 0x11111111u } },
		.ret = SGXEMU_FLOAT_RAN,
	},
	{
		.name = "fmad pn",
		.w = W(0x00208184, 0x07000000), .text = "(pn) fmad r1, r2, r3, r4",
		.err = "pn",
	},
	{
		/* min(max(5, 0), 1) */
		.name = "fminmax clamps high",
		.w = W(0xf0004103, 0x18000200), .text = "fminmax r0, r1, sa2, sa3",
		.ninits = 3,
		.inits = { { K_R, 1, 0x40a00000u }, { K_SA, 2, 0 }, { K_SA, 3, F32_ONE } },
		.nchecks = 1,
		.checks = { { K_R, 0, F32_ONE } },
	},
	{
		/* min(max(-2, 0), 1) */
		.name = "fminmax clamps low",
		.w = W(0xf0004103, 0x18000200), .text = "fminmax r0, r1, sa2, sa3",
		.ninits = 3,
		.inits = { { K_R, 1, 0xc0000000u }, { K_SA, 2, 0 }, { K_SA, 3, F32_ONE } },
		.nchecks = 1,
		.checks = { { K_R, 0, 0 } },
	},
	{
		/* max(min(0.5, 1), 0.5) */
		.name = "fmaxmin",
		.w = W(0x30004083, 0x18800000), .text = "fmaxmin r0, r1, r1, sa3 [skipinv]",
		.ninits = 2,
		.inits = { { K_R, 1, 0x3f000000u }, { K_SA, 3, F32_ONE } },
		.nchecks = 1,
		.checks = { { K_R, 0, 0x3f000000u } },
	},
	{
		/* 2.75 - floor(2.75) */
		.name = "fsubflr",
		.w = W(0x00000081, 0x00000600), .text = "fsubflr r0, r1, r1",
		.ninits = 1,
		.inits = { { K_R, 1, 0x40300000u } },
		.nchecks = 1,
		.checks = { { K_R, 0, 0x3f400000u } },
	},
	{
		/* the sum of the four products goes to the last iteration's destination */
		.name = "fdp rpt=4 moe",
		.w = W(0x01800004, 0x10203000), .text = "fdp r12, r0, r4 [rpt=4 moe]",
		.ninits = 8,
		.inits = {
			{ K_R, 0, F32_ONE }, { K_R, 1, F32_TWO }, { K_R, 2, F32_THREE },
			{ K_R, 3, F32_FOUR }, { K_R, 4, F32_ONE }, { K_R, 5, F32_ONE },
			{ K_R, 6, F32_ONE }, { K_R, 7, F32_ONE },
		},
		.nchecks = 2,
		.checks = { { K_R, 15, 0x41200000u }, { K_R, 12, 0 } },
	},
	{
		/* r0 = s0 * s1, i1 = s0 * s2 */
		.name = "fddp",
		.w = W(0x00004103, 0x10080200), .text = "fddp r0, i1, r1, r2, r3",
		.ninits = 3,
		.inits = { { K_R, 1, F32_TWO }, { K_R, 2, F32_THREE }, { K_R, 3, F32_FOUR } },
		.nchecks = 2,
		.checks = { { K_R, 0, 0x40c00000u }, { K_I, 1, 0x41000000u } },
	},
	{
		/* model: no quad, no neighbors, 0 */
		.name = "fdsx outside a quad",
		.w = W(0x00000082, 0x20000000), .text = "fdsx r0, r1, r2",
		.ninits = 2,
		.inits = { { K_R, 0, 0x12345678u }, { K_R, 1, F32_ONE } },
		.nchecks = 1,
		.checks = { { K_R, 0, 0 } },
	},
	{
		.name = "frcp",
		.w = W(0x00000080, 0x08000000), .text = "frcp r0, r1",
		.ninits = 1,
		.inits = { { K_R, 1, F32_FOUR } },
		.nchecks = 1,
		.checks = { { K_R, 0, 0x3e800000u } },
	},
	{
		.name = "frsq",
		.w = W(0x80000080, 0x08800200), .text = "frsq r0, pa1 [skipinv]",
		.ninits = 1,
		.inits = { { K_PA, 1, F32_FOUR } },
		.nchecks = 1,
		.checks = { { K_R, 0, 0x3f000000u } },
	},
	{
		.name = "flog2",
		.w = W(0xc0000080, 0x08000400), .text = "flog2 r0, sa1",
		.ninits = 1,
		.inits = { { K_SA, 1, 0x41000000u } },
		.nchecks = 1,
		.checks = { { K_R, 0, F32_THREE } },
	},
	{
		.name = "fexp2",
		.w = W(0x00000080, 0x08000600), .text = "fexp2 r0, r1",
		.ninits = 1,
		.inits = { { K_R, 1, F32_THREE } },
		.nchecks = 1,
		.checks = { { K_R, 0, 0x41000000u } },
	},
	{
		/* one quarter turn */
		.name = "fsin",
		.w = W(0x00000080, 0x08010200), .text = "fsin r0, r1",
		.ninits = 1,
		.inits = { { K_R, 1, F32_ONE } },
		.nchecks = 1,
		.checks = { { K_R, 0, F32_ONE } },
	},
	{
		.name = "frcp rcnt",
		.w = W(0x00800000, 0x08203000), .text = "frcp r4, r0 [rcnt rpt=4]",
		.ninits = 4,
		.inits = {
			{ K_R, 0, F32_ONE }, { K_R, 1, F32_TWO }, { K_R, 2, F32_FOUR },
			{ K_R, 3, 0x41000000u },
		},
		.nchecks = 4,
		.checks = {
			{ K_R, 4, F32_ONE }, { K_R, 5, 0x3f000000u }, { K_R, 6, 0x3e800000u },
			{ K_R, 7, 0x3e000000u },
		},
	},
	{
		/* iterations 0 and 2 only */
		.name = "frcp mask",
		.w = W(0x00800000, 0x08005000), .text = "frcp r4, r0 [mask=5]",
		.ninits = 3,
		.inits = { { K_R, 0, F32_ONE }, { K_R, 2, F32_FOUR }, { K_R, 5, 0x55555555u } },
		.nchecks = 3,
		.checks = { { K_R, 4, F32_ONE }, { K_R, 5, 0x55555555u }, { K_R, 6, 0x3e800000u } },
	},
	{
		/* an F16 result in the source's half, the other half zeroed */
		.name = "frcp f16 f16d",
		.w = W(0x81200480, 0x0800008e), .text = "frcp pa9, pa9 [f16 chan=1 f16d]",
		.ninits = 1,
		.inits = { { K_PA, 9, 0x40001234u } },
		.nchecks = 1,
		.checks = { { K_PA, 9, 0x38000000u } },
	},
	{
		/* 2 * 3 + 1 per lane */
		.name = "fmad16 swizzles",
		.w = W(0x00004103, 0x30640200),
		.text = "fmad16 r0, r1, r2, r3 [swz0=ll swz1=hh swz2=f32]",
		.ninits = 3,
		.inits = { { K_R, 1, 0x7c004000u }, { K_R, 2, 0x42001111u }, { K_R, 3, F32_ONE } },
		.nchecks = 1,
		.checks = { { K_R, 0, 0x47004700u } },
	},
	{
		/* lanes 1 and 2 take src1 and src2: 1.0 -> 255, 0.25 -> 64 */
		.name = "pck f32 to u8 scale dmask",
		.w = W(0xa124048d, 0x40001c1a), .text = "pck.u8.f32 pa9, pa9, pa13 [dmask=6 scale]",
		.ninits = 2,
		.inits = { { K_PA, 9, F32_ONE }, { K_PA, 13, 0x3e800000u } },
		.nchecks = 1,
		.checks = { { K_PA, 9, 0x3f40ff00u } },
	},
	{
		.name = "pck u8 to f32 scale",
		.w = W(0x21050200, 0x400111bc), .text = "pck.f32.u8 r8, r4.l1, #0 [scale]",
		.ninits = 1,
		.inits = { { K_R, 4, 0x1234ff56u } },
		.nchecks = 1,
		.checks = { { K_R, 8, F32_ONE } },
	},
	{
		/* 1.0 and -2.5 */
		.name = "pck f32 to f16",
		.w = W(0x00000082, 0x40001d7c), .text = "pck.f16.f32 r0, r1, r2",
		.ninits = 2,
		.inits = { { K_R, 1, F32_ONE }, { K_R, 2, 0xc0200000u } },
		.nchecks = 1,
		.checks = { { K_R, 0, 0xc1003c00u } },
	},
	{
		.name = "pck f16 to f32",
		.w = W(0xa0020080, 0x40011bbc), .text = "pck.f32.f16 r0, pa1.l2, #0",
		.ninits = 1,
		.inits = { { K_PA, 1, 0x3800abcdu } },
		.nchecks = 1,
		.checks = { { K_R, 0, 0x3f000000u } },
	},
	{
		/* -2.75 toward zero */
		.name = "pck rint toward zero",
		.w = W(0x201c0080, 0x40011dbc), .text = "pck.f32.f32 r0, r1, #0 [rint rnd=zero]",
		.ninits = 1,
		.inits = { { K_R, 1, 0xc0300000u } },
		.nchecks = 1,
		.checks = { { K_R, 0, 0xc0000000u } },
	},
	{
		/* rgb = s1, a = s2a */
		.name = "sop2 copy",
		.w = W(0x00000082, 0x81000004),
		.text = "sop2 r0, r1, r2 [c1=one c2=zero a1=zero a2=one]",
		.ninits = 2,
		.inits = { { K_R, 1, 0x80402010u }, { K_R, 2, 0xc0aabbccu } },
		.nchecks = 1,
		.checks = { { K_R, 0, 0xc0402010u } },
	},
	{
		/* rgb = s1 * s2, a = s1a * s2a */
		.name = "sop2 modulate",
		.w = W(0x00000082, 0x80200080),
		.text = "sop2 r0, r1, r2 [c1=s2 c2=zero a1=s2a a2=zero]",
		.ninits = 2,
		.inits = { { K_R, 1, 0xff804020u }, { K_R, 2, 0x80ff80ffu } },
		.nchecks = 1,
		.checks = { { K_R, 0, 0x80802020u } },
	},
	{
		/* each lane s1 - s2, clamped at 0 */
		.name = "sopwm subtract",
		.w = W(0x00000082, 0x9110fa00),
		.text = "sopwm r0, r1, r2 [c1=one c2=one cop=sub aop=sub]",
		.ninits = 2,
		.inits = { { K_R, 1, 0x80808080u }, { K_R, 2, 0x10ff2030u } },
		.nchecks = 1,
		.checks = { { K_R, 0, 0x70006050u } },
	},
	{
		/* model: the rgb sum in every lane */
		.name = "dot3",
		.w = W(0x00000082, 0xc0000600), .text = "dot3 r0, r1, r2 [a1=zero a2=x3]",
		.ninits = 2,
		.inits = { { K_R, 1, 0x00ffffffu }, { K_R, 2, 0xff102030u } },
		.nchecks = 1,
		.checks = { { K_R, 0, 0x60606060u } },
	},
	{
		/* rgb = s0 * s1 + s2, a = s0a * s1a + s2a */
		.name = "fpma",
		.w = W(0x00004103, 0xc8000000),
		.text = "fpma r0, r1, r2, r3 [c0=s0 c1=s1 c2=s2 a0=s0a]",
		.ninits = 3,
		.inits = {
			{ K_R, 1, 0xffffffffu }, { K_R, 2, 0x40302010u }, { K_R, 3, 0x01020304u },
		},
		.nchecks = 1,
		.checks = { { K_R, 0, 0x41322314u } },
	},
	{
		/* d = a0 = s0 + s2; no wi bits, so i0 keeps its value */
		.name = "efo",
		.w = W(0x00004103, 0x382b0000),
		.text = "efo r0, r1, r2, r3 [d=a0 i=m0/m1 a=s0+s2/s1+s2]",
		.ninits = 4,
		.inits = {
			{ K_R, 1, F32_ONE }, { K_R, 2, F32_TWO }, { K_R, 3, F32_THREE },
			{ K_I, 0, 0x12345678u },
		},
		.nchecks = 2,
		.checks = { { K_R, 0, F32_FOUR }, { K_I, 0, 0x12345678u } },
	},
	{
		/* the corpus word with wi0 and wi1: i0 = m0 = s0 * s2, i1 = m1 = s1 * s2 */
		.name = "efo wi0 wi1",
		.w = W(0x00004103, 0x382b0600),
		.text = "efo r0, r1, r2, r3 [d=a0 i=m0/m1 a=s0+s2/s1+s2 wi0 wi1]",
		.ninits = 3,
		.inits = { { K_R, 1, F32_ONE }, { K_R, 2, F32_TWO }, { K_R, 3, F32_THREE } },
		.nchecks = 3,
		.checks = { { K_R, 0, F32_FOUR }, { K_I, 0, F32_THREE }, { K_I, 1, 0x40c00000u } },
	},
	{
		.name = "efo f3_10",
		.w = W(0x00004103, 0x382b0100),
		.text = "efo r0, r1, r2, r3 [d=a0 i=m0/m1 a=s0+s2/s1+s2 f3_10]",
		.err = "f3_10",
	},
	{
		/* primary r0 = r1 * r2 + r3; secondary i0 = src1 + i1 */
		.name = "fdual fmad fadd",
		.w = W(0x00004103, 0xd800c6c0),
		.text = "fdual.fmad.fadd r0, r1, r2, r3 [sd=i0 sb=src1 sc=i1]",
		.ninits = 4,
		.inits = {
			{ K_R, 1, F32_TWO }, { K_R, 2, F32_THREE }, { K_R, 3, F32_ONE },
			{ K_I, 1, 0x41200000u },
		},
		.nchecks = 3,
		.checks = {
			{ K_R, 0, 0x40e00000u }, { K_I, 0, 0x41500000u }, { K_I, 1, 0x41200000u },
		},
	},
	{
		/* primary o0 = pa0 * pa0 + pa1 * pa1; secondary i2 = src0 */
		.name = "fdual fssq mov",
		.w = W(0xa0008001, 0xdc2c23c5),
		.text = "fdual.fssq.mov o0, pa2, pa0, pa1 [sd=i2 msrc=src0]",
		.ninits = 3,
		.inits = {
			{ K_PA, 0, F32_THREE }, { K_PA, 1, F32_FOUR }, { K_PA, 2, 0x40490fdbu },
		},
		.nchecks = 2,
		.checks = { { K_O, 0, 0x41c80000u }, { K_I, 2, 0x40490fdbu } },
	},
};

/* text only: words that read constants, or need the efo F16 format control */
static const struct {
	uint64_t w;
	uint8_t fc;
	const char *text;
} texts[] = {
	{ W(0x90800230, 0x00213006), USSE1_FC_START_RAW, "fmad pa4, pa0, pa4, c48 [rpt=4 moe]" },
	{ W(0x50101a30, 0x00430004), USSE1_FC_START_RAW, "fmad r0, pa0.f16.lo, c52, c48 [fmt]" },
	{ W(0x107040b4, 0x38230080), USSE1_FC_START_RAW | USSE1_FC_EFO_F16_FLAG,
	  "efo r3, r0.f16.hi, r1, c52 [d=a0 a=s0+s2/s1+s2]" },
	{ W(0x50601a00, 0xd826a401), USSE1_FC_START_RAW,
	  "fdual.mov.fmad o3, r0, c52, o0 [sd=i2 sb=i2 sc=src2]" },
};

static struct sgxemu_task *task_new(void)
{
	struct sgxemu_task *t = calloc(1, sizeof(*t));

	if (!t) {
		printf("out of memory\n");
		exit(1);
	}
	t->fc = USSE1_FC_START_RAW;
	for (unsigned int i = 0; i < 4; i++)
		t->moe_inc[i] = 1;
	return t;
}

static struct sgxemu *emu_new(void)
{
	struct sgxemu *e = calloc(1, sizeof(*e));

	if (!e) {
		printf("out of memory\n");
		exit(1);
	}
	e->p = sgxemu_profile_find("ce5300");
	return e;
}

static void run_case(const struct fcase *c)
{
	struct sgxemu *e = emu_new();
	struct sgxemu_task *t = task_new();
	int want = c->ret ? c->ret : SGXEMU_FLOAT_RAN;
	char buf[256];
	int n, ret;

	for (unsigned int j = 0; j < c->ninits; j++) {
		const struct finit *in = &c->inits[j];

		switch (in->kind) {
		case K_R: t->r[in->reg] = in->val; break;
		case K_O: t->o[in->reg] = in->val; break;
		case K_PA: t->pa[in->reg] = in->val; break;
		case K_I: t->i[in->reg] = in->val; break;
		case K_PRED: t->p[in->reg] = in->val != 0; break;
		case K_SA: e->sa[0][in->reg] = in->val; break;
		}
	}
	n = sgxemu_usse1_float_format(c->w, t->fc, buf, sizeof(buf));
	CHECK(n >= 0 && strcmp(buf, c->text) == 0, "%s: format '%s', want '%s'",
	      c->name, n >= 0 ? buf : "(none)", c->text);
	ret = sgxemu_usse1_float_exec(e, t, c->w);
	if (c->err) {
		CHECK(ret == SGXEMU_FLOAT_FAILED, "%s: returned %d, want failed", c->name, ret);
		CHECK(strstr(e->err, c->err) != NULL, "%s: error '%s', want '%s'",
		      c->name, e->err, c->err);
	} else {
		CHECK(ret == want, "%s: returned %d, want %d (%s)", c->name, ret, want, e->err);
		for (unsigned int j = 0; j < c->nchecks; j++) {
			const struct fcheck *ck = &c->checks[j];
			uint32_t got = 0;

			switch (ck->kind) {
			case K_R: got = t->r[ck->reg]; break;
			case K_O: got = t->o[ck->reg]; break;
			case K_PA: got = t->pa[ck->reg]; break;
			case K_I: got = t->i[ck->reg]; break;
			}
			CHECK_EQ(got, ck->want, c->name);
		}
	}
	free(t);
	free(e);
}

static void run_texts(void)
{
	char buf[256];

	for (unsigned int i = 0; i < sizeof(texts) / sizeof(texts[0]); i++) {
		int n = sgxemu_usse1_float_format(texts[i].w, texts[i].fc, buf, sizeof(buf));

		CHECK(n >= 0 && strcmp(buf, texts[i].text) == 0, "format '%s', want '%s'",
		      n >= 0 ? buf : "(none)", texts[i].text);
	}
}

/* a class this file doesn't run is left to the caller */
static void run_not_mine(void)
{
	struct sgxemu *e = emu_new();
	struct sgxemu_task *t = task_new();
	uint64_t w = (uint64_t)USSE1_CLASS_VAL_MOV << USSE1_CLASS_LO;
	char buf[64];

	CHECK(sgxemu_usse1_float_exec(e, t, w) == SGXEMU_FLOAT_NOT_MINE, "mov: not mine");
	CHECK(sgxemu_usse1_float_format(w, t->fc, buf, sizeof(buf)) < 0, "mov: no text");
	free(t);
	free(e);
}

int main(void)
{
	for (unsigned int i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
		run_case(&cases[i]);
	run_texts();
	run_not_mine();
	printf("usse1-float: %d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
