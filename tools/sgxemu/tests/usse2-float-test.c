// SPDX-License-Identifier: MIT
/* Copyright © 2026 Andrew Haines */

/*
 * libsgxemu's float-class execution and formatting tests: the words come from
 * sgx2-asm, and the expected register values from tools/usc/usse_sim.py run
 * on sgx2-disasm's text of the same words (except where noted). Each word's
 * text is also checked against sgxemu_usse2_float_format().
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/sgxemu_int.h"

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

/* kind: 0 r, 1 o, 2 pa, 4 a predicate, 5 core 0's sa, 6 an internal register's lane (reg = i * 4 + lane) */
struct finit { unsigned char kind, reg; uint32_t val; };
struct fcheck { unsigned char kind, reg, lane; uint32_t want; };
struct fword { uint64_t w; const char *text; };
struct fcase {
	const char *name;
	unsigned int ncode;
	struct fword code[4];
	unsigned int ninits;
	struct finit inits[16];
	unsigned int nchecks;
	struct fcheck checks[6];
	const char *err;
	const char *guess;	/* a guess switch set to 1 for the case */
	bool ends;		/* the last word ends the program (SGXEMU_FLOAT_ENDED) */
};

static const struct fcase cases[] = {
	{
		/* a vertex program's x + y (dEQP discard): o8 = r0 * r2 + pa4, lane 0 only */
		.name = "fma scalar to o, pa addend",
		.ncode = 1,
		.code = {
			{ 0x0080808121000042ull, "fma o8.x, r0.x, r2.x, pa4" },
		},
		.ninits = 3,
		.inits = {
			{ 0, 0, 0x40000000u },
			{ 0, 2, 0x3f800000u },
			{ 2, 4, 0x40400000u },
		},
		.nchecks = 1,
		.checks = {
			{ 1, 8, 0, 0x40a00000u },
		},
		.err = NULL,
	},
	{
		.name = "fma basic probe",
		.ncode = 1,
		.code = {
			{ 0x00a0918100000000ull, "fma o0, r0, r0, r0" },
		},
		.ninits = 2,
		.inits = {
			{ 0, 0, 0x40000000u },
			{ 0, 1, 0x40400000u },
		},
		.nchecks = 2,
		.checks = {
			{ 1, 0, 0, 0x40c00000u },
			{ 1, 1, 0, 0x41400000u },
		},
		.err = NULL,
	},
	{
		.name = "fma pair 1",
		.ncode = 1,
		.code = {
			{ 0x00a0918100001041ull, "fma o0, r2, r2, r2" },
		},
		.ninits = 2,
		.inits = {
			{ 0, 2, 0x41200000u },
			{ 0, 3, 0xbf800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 1, 0, 0, 0x42dc0000u },
			{ 1, 1, 0, 0x00000000u },
		},
		.err = NULL,
	},
	{
		.name = "fma x broadcast",
		.ncode = 1,
		.code = {
			{ 0x0080118000800001ull, "fma r4, r0.x, r0, r2.x" },
		},
		.ninits = 4,
		.inits = {
			{ 0, 0, 0x40000000u },
			{ 0, 1, 0x40400000u },
			{ 0, 2, 0x3f000000u },
			{ 0, 3, 0x40a00000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 4, 0, 0x40900000u },
			{ 0, 5, 0, 0x40d00000u },
		},
		.err = NULL,
	},
	{
		.name = "fma y broadcast",
		.ncode = 1,
		.code = {
			{ 0x0080018000a40001ull, "fma r4, r0.y, r0.y, r2.x" },
		},
		.ninits = 4,
		.inits = {
			{ 0, 0, 0x40000000u },
			{ 0, 1, 0x40400000u },
			{ 0, 2, 0x3f000000u },
			{ 0, 3, 0x40a00000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 4, 0, 0x41180000u },
			{ 0, 5, 0, 0x41180000u },
		},
		.err = NULL,
	},
	{
		.name = "fma srca vy lane 0",
		.ncode = 1,
		.code = {
			{ 0x00a0108000a40001ull, "fma r4.x, r0.vy, r0.vy, r2.x" },
		},
		.ninits = 4,
		.inits = {
			{ 0, 0, 0x40000000u },
			{ 0, 1, 0x40400000u },
			{ 0, 2, 0x3f000000u },
			{ 0, 5, 0x429a0000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 4, 0, 0x41180000u },
			{ 0, 5, 0, 0x429a0000u },
		},
		.err = NULL,
	},
	{
		.name = "fma srcb vy",
		.ncode = 1,
		.code = {
			{ 0x00a0118000a00001ull, "fma r4, r0, r0.vy, r2.x" },
		},
		.ninits = 3,
		.inits = {
			{ 0, 0, 0x40000000u },
			{ 0, 1, 0x40400000u },
			{ 0, 2, 0x3f000000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 4, 0, 0x40d00000u },
			{ 0, 5, 0, 0x41180000u },
		},
		.err = NULL,
	},
	{
		.name = "fma neg and abs",
		.ncode = 1,
		.code = {
			{ 0x00a491f800800001ull, "fma r4, -|r0|, |r0|, -|r2|" },
		},
		.ninits = 4,
		.inits = {
			{ 0, 0, 0xc0000000u },
			{ 0, 1, 0x40400000u },
			{ 0, 2, 0x40800000u },
			{ 0, 3, 0xc0a00000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 4, 0, 0xc1000000u },
			{ 0, 5, 0, 0xc1600000u },
		},
		.err = NULL,
	},
	{
		.name = "fma write mask x",
		.ncode = 1,
		.code = {
			{ 0x00a0908000800000ull, "fma r4.x, r0, r0, r0" },
		},
		.ninits = 4,
		.inits = {
			{ 0, 0, 0x40000000u },
			{ 0, 1, 0x40400000u },
			{ 0, 4, 0x42c60000u },
			{ 0, 5, 0x429a0000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 4, 0, 0x40c00000u },
			{ 0, 5, 0, 0x429a0000u },
		},
		.err = NULL,
	},
	{
		.name = "fma write mask y",
		.ncode = 1,
		.code = {
			{ 0x00a0910000800000ull, "fma r4.y, r0, r0, r0" },
		},
		.ninits = 4,
		.inits = {
			{ 0, 0, 0x40000000u },
			{ 0, 1, 0x40400000u },
			{ 0, 4, 0x42c60000u },
			{ 0, 5, 0x429a0000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 4, 0, 0x42c60000u },
			{ 0, 5, 0, 0x41400000u },
		},
		.err = NULL,
	},
	{
		.name = "fma write mask none",
		.ncode = 1,
		.code = {
			{ 0x00a0900000800000ull, "fma r4._, r0, r0, r0" },
		},
		.ninits = 4,
		.inits = {
			{ 0, 0, 0x40000000u },
			{ 0, 1, 0x40400000u },
			{ 0, 4, 0x42c60000u },
			{ 0, 5, 0x429a0000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 4, 0, 0x42c60000u },
			{ 0, 5, 0, 0x429a0000u },
		},
		.err = NULL,
	},
	{
		.name = "fma in place",
		.ncode = 1,
		.code = {
			{ 0x00a0918000000000ull, "fma r0, r0, r0, r0" },
		},
		.ninits = 2,
		.inits = {
			{ 0, 0, 0x40000000u },
			{ 0, 1, 0x40400000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 0, 0, 0x40c00000u },
			{ 0, 1, 0, 0x41400000u },
		},
		.err = NULL,
	},
	{
		.name = "fma banks pa and o",
		.ncode = 1,
		.code = {
			{ 0x00a0918290000081ull, "fma pa0, r0, pa4, o2" },
		},
		.ninits = 6,
		.inits = {
			{ 0, 0, 0x40000000u },
			{ 0, 1, 0x40400000u },
			{ 2, 4, 0x40a00000u },
			{ 2, 5, 0x40e00000u },
			{ 1, 2, 0x3f800000u },
			{ 1, 3, 0x40800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 2, 0, 0, 0x41300000u },
			{ 2, 1, 0, 0x41c80000u },
		},
		.err = NULL,
	},
	{
		.name = "fma srca pa",
		.ncode = 1,
		.code = {
			{ 0x00a0918520000001ull, "fma o0, pa0, r0, pa2" },
		},
		.ninits = 6,
		.inits = {
			{ 2, 0, 0x40800000u },
			{ 2, 1, 0x40a00000u },
			{ 2, 2, 0x3f800000u },
			{ 2, 3, 0x40000000u },
			{ 0, 0, 0x40000000u },
			{ 0, 1, 0x40400000u },
		},
		.nchecks = 2,
		.checks = {
			{ 1, 0, 0, 0x41100000u },
			{ 1, 1, 0, 0x41880000u },
		},
		.err = NULL,
	},
	{
		.name = "fmul",
		.ncode = 1,
		.code = {
			{ 0x08a4418400840040ull, "fmul r4, r0, r2" },
		},
		.ninits = 4,
		.inits = {
			{ 0, 0, 0x3f800000u },
			{ 0, 1, 0x40000000u },
			{ 0, 2, 0x40400000u },
			{ 0, 3, 0x40800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 4, 0, 0x40400000u },
			{ 0, 5, 0, 0x41000000u },
		},
		.err = NULL,
	},
	{
		.name = "fadd",
		.ncode = 1,
		.code = {
			{ 0x08a4418400841040ull, "fadd r4, r0, r2" },
		},
		.ninits = 4,
		.inits = {
			{ 0, 0, 0x3f800000u },
			{ 0, 1, 0x40000000u },
			{ 0, 2, 0x40400000u },
			{ 0, 3, 0x40800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 4, 0, 0x40800000u },
			{ 0, 5, 0, 0x40c00000u },
		},
		.err = NULL,
	},
	{
		.name = "fsub",
		.ncode = 1,
		.code = {
			{ 0x08a441a400841040ull, "fsub r4, r0, r2" },
		},
		.ninits = 4,
		.inits = {
			{ 0, 0, 0x3f800000u },
			{ 0, 1, 0x40000000u },
			{ 0, 2, 0x40400000u },
			{ 0, 3, 0x40800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 4, 0, 0xc0000000u },
			{ 0, 5, 0, 0xc0000000u },
		},
		.err = NULL,
	},
	{
		.name = "fmin",
		.ncode = 1,
		.code = {
			{ 0x08a4418400845040ull, "fmin r4, r0, r2" },
		},
		.ninits = 4,
		.inits = {
			{ 0, 0, 0x3f800000u },
			{ 0, 1, 0x40000000u },
			{ 0, 2, 0x40400000u },
			{ 0, 3, 0x40800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 4, 0, 0x3f800000u },
			{ 0, 5, 0, 0x40000000u },
		},
		.err = NULL,
	},
	{
		.name = "fmax",
		.ncode = 1,
		.code = {
			{ 0x08a4418400846040ull, "fmax r4, r0, r2" },
		},
		.ninits = 4,
		.inits = {
			{ 0, 0, 0x3f800000u },
			{ 0, 1, 0x40000000u },
			{ 0, 2, 0x40400000u },
			{ 0, 3, 0x40800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 4, 0, 0x40400000u },
			{ 0, 5, 0, 0x40800000u },
		},
		.err = NULL,
	},
	{
		.name = "fmin negated srcb",
		.ncode = 1,
		.code = {
			{ 0x08a441a400845040ull, "fmin r4, r0, -r2" },
		},
		.ninits = 4,
		.inits = {
			{ 0, 0, 0x3f800000u },
			{ 0, 1, 0x40000000u },
			{ 0, 2, 0x40400000u },
			{ 0, 3, 0x40800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 4, 0, 0xc0400000u },
			{ 0, 5, 0, 0xc0800000u },
		},
		.err = NULL,
	},
	{
		.name = "ffrc",
		.ncode = 1,
		.code = {
			{ 0x08a4418400842000ull, "ffrc r4, r0, r0" },
		},
		.ninits = 2,
		.inits = {
			{ 0, 0, 0x40100000u },
			{ 0, 1, 0xbfc00000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 4, 0, 0x3e800000u },
			{ 0, 5, 0, 0x3f000000u },
		},
		.err = NULL,
	},
	{
		.name = "falu select w then z",
		.ncode = 1,
		.code = {
			{ 0x08a4418400c99002ull, "fadd r6, r4, r0.x [l15_17=3 l19_21=1]" },
		},
		.ninits = 6,
		.inits = {
			{ 0, 0, 0x3f800000u },
			{ 0, 1, 0x40000000u },
			{ 0, 2, 0x40400000u },
			{ 0, 3, 0x40800000u },
			{ 0, 4, 0x41200000u },
			{ 0, 5, 0x41a00000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0x41600000u },
			{ 0, 7, 0, 0x41b80000u },
		},
		.err = NULL,
	},
	{
		.name = "falu select odd pair",
		.ncode = 1,
		.code = {
			{ 0x08a4418400c19042ull, "fadd r6, r4, r2.x [l15_17=3]" },
		},
		.ninits = 6,
		.inits = {
			{ 0, 0, 0x3f800000u },
			{ 0, 1, 0x40000000u },
			{ 0, 2, 0x40400000u },
			{ 0, 3, 0x40800000u },
			{ 0, 4, 0x41200000u },
			{ 0, 5, 0x41a00000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0x41f00000u },
			{ 0, 7, 0, 0x41b80000u },
		},
		.err = NULL,
	},
	{
		.name = "falu select y then w",
		.ncode = 1,
		.code = {
			{ 0x08a4418400cc8002ull, "fmul r6, r4, r0 [l15_17=1 l19_21=1]" },
		},
		.ninits = 6,
		.inits = {
			{ 0, 0, 0x3f800000u },
			{ 0, 1, 0x40000000u },
			{ 0, 2, 0x40400000u },
			{ 0, 3, 0x40800000u },
			{ 0, 4, 0x41200000u },
			{ 0, 5, 0x41a00000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0x41a00000u },
			{ 0, 7, 0, 0x42a00000u },
		},
		.err = NULL,
	},
	{
		.name = "falu scalar addend",
		.ncode = 1,
		.code = {
			{ 0x08a4118400c41002ull, "fadd r6, r4, r0 [h12=1 h14=0]" },
		},
		.ninits = 6,
		.inits = {
			{ 0, 0, 0x3f800000u },
			{ 0, 1, 0x40000000u },
			{ 0, 2, 0x40400000u },
			{ 0, 3, 0x40800000u },
			{ 0, 4, 0x41200000u },
			{ 0, 5, 0x41a00000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0x41a80000u },
			{ 0, 7, 0, 0x41b00000u },
		},
		.err = NULL,
	},
	{
		.name = "falu abs addend",
		.ncode = 1,
		.code = {
			{ 0x08a4419400c41002ull, "fadd r6, r4, r0 [h4=1]" },
		},
		.ninits = 4,
		.inits = {
			{ 0, 0, 0xbf800000u },
			{ 0, 1, 0x40000000u },
			{ 0, 4, 0xc1200000u },
			{ 0, 5, 0x41a00000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0x41100000u },
			{ 0, 7, 0, 0x41b00000u },
		},
		.err = NULL,
	},
	{
		.name = "falu abs srcb",
		.ncode = 1,
		.code = {
			{ 0x08a441c400c41002ull, "fadd r6, r4, r0 [h6=1]" },
		},
		.ninits = 4,
		.inits = {
			{ 0, 0, 0xbf800000u },
			{ 0, 1, 0xc0000000u },
			{ 0, 4, 0x41200000u },
			{ 0, 5, 0x41a00000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0x41300000u },
			{ 0, 7, 0, 0x41b00000u },
		},
		.err = NULL,
	},
	{
		.name = "falu write mask x",
		.ncode = 1,
		.code = {
			{ 0x08a4408400c41002ull, "fadd r6, r4, r0 [h7_8=1]" },
		},
		.ninits = 6,
		.inits = {
			{ 0, 0, 0x3f800000u },
			{ 0, 1, 0x40000000u },
			{ 0, 4, 0x41200000u },
			{ 0, 5, 0x41a00000u },
			{ 0, 6, 0x42c60000u },
			{ 0, 7, 0x42c60000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0x41300000u },
			{ 0, 7, 0, 0x42c60000u },
		},
		.err = NULL,
	},
	{
		.name = "falu write mask y",
		.ncode = 1,
		.code = {
			{ 0x08a4410400c41002ull, "fadd r6, r4, r0 [h7_8=2]" },
		},
		.ninits = 6,
		.inits = {
			{ 0, 0, 0x3f800000u },
			{ 0, 1, 0x40000000u },
			{ 0, 4, 0x41200000u },
			{ 0, 5, 0x41a00000u },
			{ 0, 6, 0x42c60000u },
			{ 0, 7, 0x42c60000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0x42c60000u },
			{ 0, 7, 0, 0x41b00000u },
		},
		.err = NULL,
	},
	{
		.name = "falu four lanes into i0",
		.ncode = 1,
		.code = {
			{ 0x08a40f840f040002ull, "fmul r120, r4, r0 [h9_11=7 h14=0]" },
		},
		.ninits = 6,
		.inits = {
			{ 0, 0, 0x3f800000u },
			{ 0, 1, 0x40000000u },
			{ 0, 2, 0x40400000u },
			{ 0, 3, 0x40800000u },
			{ 0, 4, 0x41200000u },
			{ 0, 5, 0x41a00000u },
		},
		.nchecks = 4,
		.checks = {
			{ 3, 0, 0, 0x41200000u },
			{ 3, 0, 1, 0x41a00000u },
			{ 3, 0, 2, 0x41f00000u },
			{ 3, 0, 3, 0x42200000u },
		},
		.err = NULL,
	},
	{
		.name = "falu four lanes read i0",
		.ncode = 2,
		.code = {
			{ 0x08a40f840f040002ull, "fmul r120, r4, r0 [h9_11=7 h14=0]" },
			{ 0x08a4018400c59f02ull, "fadd r6, r4, r120 [l15_17=3 h14=0]" },
		},
		.ninits = 6,
		.inits = {
			{ 0, 0, 0x3f800000u },
			{ 0, 1, 0x40000000u },
			{ 0, 2, 0x40400000u },
			{ 0, 3, 0x40800000u },
			{ 0, 4, 0x41200000u },
			{ 0, 5, 0x41a00000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0x42480000u },
			{ 0, 7, 0, 0x41f00000u },
		},
		.err = NULL,
	},
	{
		.name = "falu four lanes internal addend",
		.ncode = 2,
		.code = {
			{ 0x40c00dbc0f998002ull, "movi i0, r0.xyzw, r2" },
			{ 0x08a44f840f04103cull, "fadd r120, r120, r0 [h9_11=7]" },
		},
		.ninits = 4,
		.inits = {
			{ 0, 0, 0x3f800000u },
			{ 0, 1, 0x40000000u },
			{ 0, 2, 0x40400000u },
			{ 0, 3, 0x40800000u },
		},
		.nchecks = 4,
		.checks = {
			{ 3, 0, 0, 0x40000000u },
			{ 3, 0, 1, 0x40800000u },
			{ 3, 0, 2, 0x40c00000u },
			{ 3, 0, 3, 0x41000000u },
		},
		.err = NULL,
	},
	{
		.name = "frcp x",
		.ncode = 1,
		.code = {
			{ 0x3080000000000081ull, "frcp r0.x, r2.x" },
		},
		.ninits = 2,
		.inits = {
			{ 0, 2, 0x40800000u },
			{ 0, 1, 0x42c60000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 0, 0, 0x3e800000u },
			{ 0, 1, 0, 0x42c60000u },
		},
		.err = NULL,
	},
	{
		.name = "frcp y",
		.ncode = 1,
		.code = {
			{ 0x3080000800000082ull, "frcp r0.y, r2.y" },
		},
		.ninits = 3,
		.inits = {
			{ 0, 2, 0x42c60000u },
			{ 0, 3, 0x41800000u },
			{ 0, 0, 0x429a0000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 0, 0, 0x429a0000u },
			{ 0, 1, 0, 0x3d800000u },
		},
		.err = NULL,
	},
	{
		/* h21: an F16 result in both halves of the first register (hardware, A31 2026-12-27) */
		.name = "frcp f16 h21",
		.ncode = 1,
		.code = {
			{ 0x30a0000000000083ull, "frcp r0, r2.x [h11_22=1024]" },
		},
		.ninits = 2,
		.inits = {
			{ 0, 2, 0x3eb851ecu },
			{ 0, 1, 0x11111111u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 0, 0, 0x418e418eu },
			{ 0, 1, 0, 0x11111111u },
		},
		.err = NULL,
	},
	{
		.name = "frsq f16 h21",
		.ncode = 1,
		.code = {
			{ 0x30a0020000000083ull, "frsq r0, r2.x [h11_22=1024]" },
		},
		.ninits = 1,
		.inits = {
			{ 0, 2, 0x3eb851ecu },
		},
		.nchecks = 1,
		.checks = {
			{ 0, 0, 0, 0x3eab3eabu },
		},
		.err = NULL,
	},
	{
		/* h18 ends the program; whether it writes was not seen: by default nothing */
		.name = "frcp h18 ends",
		.ncode = 1,
		.code = {
			{ 0x3084000000000083ull, "frcp r0, r2.x [h11_22=128]" },
		},
		.ninits = 2,
		.inits = {
			{ 0, 2, 0x40800000u },
			{ 0, 0, 0x22222222u },
		},
		.nchecks = 1,
		.checks = {
			{ 0, 0, 0, 0x22222222u },
		},
		.err = NULL,
		.ends = true,
	},
	{
		.name = "frcp h20 stops",
		.ncode = 1,
		.code = {
			{ 0x3090000000000083ull, "frcp r0, r2.x [h11_22=512]" },
		},
		.ninits = 0,
		.nchecks = 0,
		.err = "h20",
	},
	{
		.name = "frcp both lanes",
		.ncode = 1,
		.code = {
			{ 0x3080000000000083ull, "frcp r0, r2.x" },
		},
		.ninits = 1,
		.inits = {
			{ 0, 2, 0x40800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 0, 0, 0x3e800000u },
			{ 0, 1, 0, 0x3e800000u },
		},
		.err = NULL,
	},
	{
		.name = "frcp in place pair",
		.ncode = 1,
		.code = {
			{ 0x3080000005c01703ull, "frcp r92, r92.x" },
		},
		.ninits = 1,
		.inits = {
			{ 0, 92, 0x40800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 92, 0, 0x3e800000u },
			{ 0, 93, 0, 0x40800000u },
		},
		.err = NULL,
	},
	{
		.name = "frsq",
		.ncode = 1,
		.code = {
			{ 0x3080020000000081ull, "frsq r0.x, r2.x" },
		},
		.ninits = 1,
		.inits = {
			{ 0, 2, 0x41800000u },
		},
		.nchecks = 1,
		.checks = {
			{ 0, 0, 0, 0x3e800000u },
		},
		.err = NULL,
	},
	/* rcp and rsq as the hardware rounds them (2026-12-27, A31; S4 and Fire the same) */
	{
		.name = "frsq hw rounding 101",
		.ncode = 1,
		.code = {
			{ 0x3080020000000081ull, "frsq r0.x, r2.x" },
		},
		.ninits = 1,
		.inits = {
			{ 0, 2, 0x42ca0000u },
		},
		.nchecks = 1,
		.checks = {
			{ 0, 0, 0, 0x3dcbc89au },
		},
		.err = NULL,
	},
	{
		.name = "frsq hw rounding 2",
		.ncode = 1,
		.code = {
			{ 0x3080020000000081ull, "frsq r0.x, r2.x" },
		},
		.ninits = 1,
		.inits = {
			{ 0, 2, 0x40000000u },
		},
		.nchecks = 1,
		.checks = {
			{ 0, 0, 0, 0x3f3504f1u },
		},
		.err = NULL,
	},
	{
		.name = "frsq hw rounding 3",
		.ncode = 1,
		.code = {
			{ 0x3080020000000081ull, "frsq r0.x, r2.x" },
		},
		.ninits = 1,
		.inits = {
			{ 0, 2, 0x40400000u },
		},
		.nchecks = 1,
		.checks = {
			{ 0, 0, 0, 0x3f13cd39u },
		},
		.err = NULL,
	},
	{
		.name = "frsq hw negative",
		.ncode = 1,
		.code = {
			{ 0x3080020000000081ull, "frsq r0.x, r2.x" },
		},
		.ninits = 1,
		.inits = {
			{ 0, 2, 0xbf800000u },
		},
		.nchecks = 1,
		.checks = {
			{ 0, 0, 0, 0x7fffffffu },
		},
		.err = NULL,
	},
	{
		.name = "frsq hw nan",
		.ncode = 1,
		.code = {
			{ 0x3080020000000081ull, "frsq r0.x, r2.x" },
		},
		.ninits = 1,
		.inits = {
			{ 0, 2, 0x7fc00000u },
		},
		.nchecks = 1,
		.checks = {
			{ 0, 0, 0, 0x7fffffffu },
		},
		.err = NULL,
	},
	{
		.name = "frsq hw denormal",
		.ncode = 1,
		.code = {
			{ 0x3080020000000081ull, "frsq r0.x, r2.x" },
		},
		.ninits = 1,
		.inits = {
			{ 0, 2, 0x00000001u },
		},
		.nchecks = 1,
		.checks = {
			{ 0, 0, 0, 0x7f800000u },
		},
		.err = NULL,
	},
	{
		.name = "frsq hw +inf",
		.ncode = 1,
		.code = {
			{ 0x3080020000000081ull, "frsq r0.x, r2.x" },
		},
		.ninits = 1,
		.inits = {
			{ 0, 2, 0x7f800000u },
		},
		.nchecks = 1,
		.checks = {
			{ 0, 0, 0, 0x00000000u },
		},
		.err = NULL,
	},
	{
		.name = "frcp hw rounding 101",
		.ncode = 1,
		.code = {
			{ 0x3080000000000081ull, "frcp r0.x, r2.x" },
		},
		.ninits = 1,
		.inits = {
			{ 0, 2, 0x42ca0000u },
		},
		.nchecks = 1,
		.checks = {
			{ 0, 0, 0, 0x3c2237c3u },
		},
		.err = NULL,
	},
	{
		.name = "frcp hw rounding 3",
		.ncode = 1,
		.code = {
			{ 0x3080000000000081ull, "frcp r0.x, r2.x" },
		},
		.ninits = 1,
		.inits = {
			{ 0, 2, 0x40400000u },
		},
		.nchecks = 1,
		.checks = {
			{ 0, 0, 0, 0x3eaaaaabu },
		},
		.err = NULL,
	},
	{
		.name = "frcp hw -0",
		.ncode = 1,
		.code = {
			{ 0x3080000000000081ull, "frcp r0.x, r2.x" },
		},
		.ninits = 1,
		.inits = {
			{ 0, 2, 0x80000000u },
		},
		.nchecks = 1,
		.checks = {
			{ 0, 0, 0, 0xff800000u },
		},
		.err = NULL,
	},
	{
		.name = "frcp hw -inf",
		.ncode = 1,
		.code = {
			{ 0x3080000000000081ull, "frcp r0.x, r2.x" },
		},
		.ninits = 1,
		.inits = {
			{ 0, 2, 0xff800000u },
		},
		.nchecks = 1,
		.checks = {
			{ 0, 0, 0, 0x80000000u },
		},
		.err = NULL,
	},
	{
		.name = "frcp hw max float",
		.ncode = 1,
		.code = {
			{ 0x3080000000000081ull, "frcp r0.x, r2.x" },
		},
		.ninits = 1,
		.inits = {
			{ 0, 2, 0x7f7fffffu },
		},
		.nchecks = 1,
		.checks = {
			{ 0, 0, 0, 0x00000000u },
		},
		.err = NULL,
	},
	{
		.name = "frsq zero",
		.ncode = 1,
		.code = {
			{ 0x3080020000000081ull, "frsq r0.x, r2.x" },
		},
		.ninits = 1,
		.inits = {
			{ 0, 2, 0x00000000u },
		},
		.nchecks = 1,
		.checks = {
			{ 0, 0, 0, 0x7f800000u },
		},
		.err = NULL,
	},
	{
		.name = "flog2",
		.ncode = 1,
		.code = {
			{ 0x3080040000000081ull, "flog2 r0.x, r2.x" },
		},
		.ninits = 1,
		.inits = {
			{ 0, 2, 0x41000000u },
		},
		.nchecks = 1,
		.checks = {
			{ 0, 0, 0, 0x40400000u },
		},
		.err = NULL,
	},
	{
		.name = "flog2 negative",
		.ncode = 1,
		.code = {
			{ 0x3080040000000081ull, "flog2 r0.x, r2.x" },
		},
		.ninits = 1,
		.inits = {
			{ 0, 2, 0xc0800000u },
		},
		.nchecks = 1,
		.checks = {
			{ 0, 0, 0, 0x7fc00000u },
		},
		.err = NULL,
	},
	{
		.name = "fexp2",
		.ncode = 1,
		.code = {
			{ 0x3080060000000081ull, "fexp2 r0.x, r2.x" },
		},
		.ninits = 1,
		.inits = {
			{ 0, 2, 0x40000000u },
		},
		.nchecks = 1,
		.checks = {
			{ 0, 0, 0, 0x40800000u },
		},
		.err = NULL,
	},
	{
		.name = "dot of four",
		.ncode = 2,
		.code = {
			{ 0x40c00dbc0f824083ull, "movi i0, r0.wzyx, r2" },
			{ 0x189180800091a200ull, "fdp4 r4.x, r0.xyzw, i0.xyzw" },
		},
		.ninits = 5,
		.inits = {
			{ 0, 0, 0x3f800000u },
			{ 0, 1, 0x40000000u },
			{ 0, 2, 0x40400000u },
			{ 0, 3, 0x40800000u },
			{ 0, 5, 0x429a0000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 4, 0, 0x41a00000u },
			{ 0, 5, 0, 0x429a0000u },
		},
		.err = NULL,
	},
	{
		.name = "dot of three",
		.ncode = 2,
		.code = {
			{ 0x40c00dbc0f998002ull, "movi i0, r0.xyzw, r2" },
			{ 0x188180800091a200ull, "fdp3 r4.x, r0.xyzw, i0.xyzw" },
		},
		.ninits = 4,
		.inits = {
			{ 0, 0, 0x3f800000u },
			{ 0, 1, 0x40000000u },
			{ 0, 2, 0x40400000u },
			{ 0, 3, 0x40800000u },
		},
		.nchecks = 1,
		.checks = {
			{ 0, 4, 0, 0x41600000u },
		},
		.err = NULL,
	},
	{
		.name = "dot zero select and neg",
		.ncode = 2,
		.code = {
			{ 0x40c00dbc0f998002ull, "movi i0, r0.xyzw, r2" },
			{ 0x189180c00091c300ull, "fdp4 r4.x, -r0.0y0w, i0.xyzw" },
		},
		.ninits = 4,
		.inits = {
			{ 0, 0, 0x3f800000u },
			{ 0, 1, 0x40000000u },
			{ 0, 2, 0x40400000u },
			{ 0, 3, 0x40800000u },
		},
		.nchecks = 1,
		.checks = {
			{ 0, 4, 0, 0xc1a00000u },
		},
		.err = NULL,
	},
	{
		.name = "dot abs",
		.ncode = 2,
		.code = {
			{ 0x40c00dbc0f998002ull, "movi i0, r0.xyzw, r2" },
			{ 0x1891c0a00091a200ull, "fdp4 r4.x, |r0.xyzw|, |i0.xyzw|" },
		},
		.ninits = 4,
		.inits = {
			{ 0, 0, 0xbf800000u },
			{ 0, 1, 0x40000000u },
			{ 0, 2, 0xc0400000u },
			{ 0, 3, 0x40800000u },
		},
		.nchecks = 1,
		.checks = {
			{ 0, 4, 0, 0x41f00000u },
		},
		.err = NULL,
	},
	{
		.name = "dot order and swizzle",
		.ncode = 2,
		.code = {
			{ 0x40c00dbc0f998002ull, "movi i0, r0.xyzw, r2" },
			{ 0x1891818000a93040ull, "fdp4 r4, r0.yxwz, i0.zxyw" },
		},
		.ninits = 6,
		.inits = {
			{ 0, 0, 0x3f800000u },
			{ 0, 1, 0x40000000u },
			{ 0, 2, 0x40400000u },
			{ 0, 3, 0x40800000u },
			{ 0, 4, 0x42c60000u },
			{ 0, 5, 0x429a0000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 4, 0, 0x41d80000u },
			{ 0, 5, 0, 0x41d80000u },
		},
		.err = NULL,
	},
	{
		.name = "dot pa bank",
		.ncode = 2,
		.code = {
			{ 0x40c00dbcaf998002ull, "movi i0, pa0.xyzw, pa2" },
			{ 0x189180808091a200ull, "fdp4 r4.x, pa0.xyzw, i0.xyzw" },
		},
		.ninits = 4,
		.inits = {
			{ 2, 0, 0x3f800000u },
			{ 2, 1, 0x40000000u },
			{ 2, 2, 0x40400000u },
			{ 2, 3, 0x40800000u },
		},
		.nchecks = 1,
		.checks = {
			{ 0, 4, 0, 0x41f00000u },
		},
		.err = NULL,
	},
	{
		.name = "dot mask y",
		.ncode = 2,
		.code = {
			{ 0x40c00dbc0f998002ull, "movi i0, r0.xyzw, r2" },
			{ 0x189181000091a200ull, "fdp4 r4.y, r0.xyzw, i0.xyzw" },
		},
		.ninits = 6,
		.inits = {
			{ 0, 0, 0x3f800000u },
			{ 0, 1, 0x40000000u },
			{ 0, 2, 0x40400000u },
			{ 0, 3, 0x40800000u },
			{ 0, 4, 0x42c60000u },
			{ 0, 5, 0x429a0000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 4, 0, 0x42c60000u },
			{ 0, 5, 0, 0x41f00000u },
		},
		.err = NULL,
	},
	{
		.name = "fmad4 pair",
		.ncode = 3,
		.code = {
			{ 0x40c00dbc0f998002ull, "movi i0, r0.xyzw, r2" },
			{ 0x40c00dbc0fb98100ull, "movi i1, r2.xyzw, r0" },
			{ 0x18b1898000d11100ull, "fmad4 r6, r0.p4, i0.p4, i1.p4 [h11=1]" },
		},
		.ninits = 4,
		.inits = {
			{ 0, 0, 0x3f800000u },
			{ 0, 1, 0x40000000u },
			{ 0, 2, 0x40400000u },
			{ 0, 3, 0x40800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0x40800000u },
			{ 0, 7, 0, 0x41000000u },
		},
		.err = NULL,
	},
	{
		.name = "fmad4 neg addend",
		.ncode = 3,
		.code = {
			{ 0x40c00dbc0f998002ull, "movi i0, r0.xyzw, r2" },
			{ 0x40c00dbc0fb98100ull, "movi i1, r2.xyzw, r0" },
			{ 0x18b1899000d11100ull, "fmad4 r6, r0.p4, i0.p4, -i1.p4 [h11=1]" },
		},
		.ninits = 4,
		.inits = {
			{ 0, 0, 0x3f800000u },
			{ 0, 1, 0x40000000u },
			{ 0, 2, 0x40400000u },
			{ 0, 3, 0x40800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0xc0000000u },
			{ 0, 7, 0, 0x00000000u },
		},
		.err = NULL,
	},
	{
		.name = "fmad4 neg product",
		.ncode = 3,
		.code = {
			{ 0x40c00dbc0f998002ull, "movi i0, r0.xyzw, r2" },
			{ 0x40c00dbc0fb98100ull, "movi i1, r2.xyzw, r0" },
			{ 0x18b189c000d11100ull, "fmad4 r6, -r0.p4, i0.p4, i1.p4 [h11=1]" },
		},
		.ninits = 4,
		.inits = {
			{ 0, 0, 0x3f800000u },
			{ 0, 1, 0x40000000u },
			{ 0, 2, 0x40400000u },
			{ 0, 3, 0x40800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0x40000000u },
			{ 0, 7, 0, 0x00000000u },
		},
		.err = NULL,
	},
	{
		.name = "fmad4 abs",
		.ncode = 3,
		.code = {
			{ 0x40c00dbc0f998002ull, "movi i0, r0.xyzw, r2" },
			{ 0x40c00dbc0fb98100ull, "movi i1, r2.xyzw, r0" },
			{ 0x18b1c9a000d11100ull, "fmad4 r6, |r0.p4|, |i0.p4|, i1.p4 [h11=1]" },
		},
		.ninits = 4,
		.inits = {
			{ 0, 0, 0xbf800000u },
			{ 0, 1, 0x40000000u },
			{ 0, 2, 0xc0400000u },
			{ 0, 3, 0x40800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0xc0000000u },
			{ 0, 7, 0, 0x41000000u },
		},
		.err = NULL,
	},
	{
		.name = "fmad4 mask x",
		.ncode = 3,
		.code = {
			{ 0x40c00dbc0f998002ull, "movi i0, r0.xyzw, r2" },
			{ 0x40c00dbc0fb98100ull, "movi i1, r2.xyzw, r0" },
			{ 0x18b1888000d11100ull, "fmad4 r6.x, r0.p4, i0.p4, i1.p4 [h11=1]" },
		},
		.ninits = 6,
		.inits = {
			{ 0, 0, 0x3f800000u },
			{ 0, 1, 0x40000000u },
			{ 0, 2, 0x40400000u },
			{ 0, 3, 0x40800000u },
			{ 0, 6, 0x42c60000u },
			{ 0, 7, 0x42c60000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0x40800000u },
			{ 0, 7, 0, 0x42c60000u },
		},
		.err = NULL,
	},
	{
		.name = "fmad4 A broadcast w",
		.ncode = 3,
		.code = {
			{ 0x40c00dbc0f998002ull, "movi i0, r0.xyzw, r2" },
			{ 0x40c00dbc0fb98100ull, "movi i1, r2.xyzw, r0" },
			{ 0x18b1898000d110c0ull, "fmad4 r6, r0.p3, i0.p4, i1.p4 [h11=1]" },
		},
		.ninits = 4,
		.inits = {
			{ 0, 0, 0x3f800000u },
			{ 0, 1, 0x40000000u },
			{ 0, 2, 0x40400000u },
			{ 0, 3, 0x40800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0x40e00000u },
			{ 0, 7, 0, 0x41400000u },
		},
		.err = NULL,
	},
	{
		.name = "fmad4 B and C swapped",
		.ncode = 3,
		.code = {
			{ 0x40c00dbc0f998002ull, "movi i0, r0.xyzw, r2" },
			{ 0x40c00dbc0fb98100ull, "movi i1, r2.xyzw, r0" },
			{ 0x18b1898010d10100ull, "fmad4 r6, r0.p4, i1.p4, i0.p4 [h11=1]" },
		},
		.ninits = 4,
		.inits = {
			{ 0, 0, 0x3f800000u },
			{ 0, 1, 0x40000000u },
			{ 0, 2, 0x40400000u },
			{ 0, 3, 0x40800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0x40800000u },
			{ 0, 7, 0, 0x41200000u },
		},
		.err = NULL,
	},
	{
		.name = "fmad4 four lanes into i1",
		.ncode = 3,
		.code = {
			{ 0x08a40f840f040002ull, "fmul r120, r4, r0 [h9_11=7 h14=0]" },
			{ 0x18b18f800f510100ull, "fmad4 r122, r0.p4, i0.p4, i0.p4 [h9_10=3 h11=1]" },
			{ 0x08a4318400c41f7dull, "fadd r6, r122, r122 [h12=1 h13=1 h14=0]" },
		},
		.ninits = 6,
		.inits = {
			{ 0, 0, 0x3f800000u },
			{ 0, 1, 0x40000000u },
			{ 0, 2, 0x40400000u },
			{ 0, 3, 0x40800000u },
			{ 0, 4, 0x41200000u },
			{ 0, 5, 0x41a00000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0x435c0000u },
			{ 0, 7, 0, 0x43820000u },
		},
		.err = NULL,
	},
	{
		.name = "fmul4 xyz into i1",
		.ncode = 3,
		.code = {
			{ 0x08a40f840f040002ull, "fmul r120, r4, r0 [h9_11=7 h14=0]" },
			{ 0x18e18b800f518100ull, "fmul4 r122, r0.p4, i0.p4 [h9_10=1 h11=1]" },
			{ 0x08a4018400c51f42ull, "fadd r6, r4, r122 [l15_17=2 h14=0]" },
		},
		.ninits = 6,
		.inits = {
			{ 0, 0, 0x3f800000u },
			{ 0, 1, 0x40000000u },
			{ 0, 2, 0x40400000u },
			{ 0, 3, 0x40800000u },
			{ 0, 4, 0x41200000u },
			{ 0, 5, 0x41a00000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0x42c80000u },
			{ 0, 7, 0, 0x42480000u },
		},
		.err = NULL,
	},
	{
		.name = "fadd4 xyz into i1",
		.ncode = 3,
		.code = {
			{ 0x08a40f840f040002ull, "fmul r120, r4, r0 [h9_11=7 h14=0]" },
			{ 0x18a18b840f5d0100ull, "fadd4 r122, r0.p4, i0.p4 [h9_10=1 h11=1]" },
			{ 0x08a4018400c51f42ull, "fadd r6, r4, r122 [l15_17=2 h14=0]" },
		},
		.ninits = 6,
		.inits = {
			{ 0, 0, 0x3f800000u },
			{ 0, 1, 0x40000000u },
			{ 0, 2, 0x40400000u },
			{ 0, 3, 0x40800000u },
			{ 0, 4, 0x41200000u },
			{ 0, 5, 0x41a00000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0x422c0000u },
			{ 0, 7, 0, 0x42000000u },
		},
		.err = NULL,
	},
	{
		.name = "fadd4 negated C",
		.ncode = 3,
		.code = {
			{ 0x08a40f840f040002ull, "fmul r120, r4, r0 [h9_11=7 h14=0]" },
			{ 0x18a18b940f5d0100ull, "fadd4 r122, r0.p4, -i0.p4 [h9_10=1 h11=1]" },
			{ 0x08a4018400c51f42ull, "fadd r6, r4, r122 [l15_17=2 h14=0]" },
		},
		.ninits = 6,
		.inits = {
			{ 0, 0, 0x3f800000u },
			{ 0, 1, 0x40000000u },
			{ 0, 2, 0x40400000u },
			{ 0, 3, 0x40800000u },
			{ 0, 4, 0x41200000u },
			{ 0, 5, 0x41a00000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0xc1880000u },
			{ 0, 7, 0, 0xc1000000u },
		},
		.err = NULL,
	},
	{
		.name = "fmad4 B = i2",
		.ncode = 4,
		.code = {
			{ 0x40c00dbc0f998002ull, "movi i0, r0.xyzw, r2" },
			{ 0x40c00dbc0fa00000ull, "movi i1, r0.xxxx, r0" },
			{ 0x40c00dbc0fc94001ull, "movi i2, r0.yyyy, r0" },
			{ 0x18b1818020801080ull, "fmad4 r4, r0.p2, i2.p0, i1.p0" },
		},
		.ninits = 4,
		.inits = {
			{ 0, 0, 0x3f800000u },
			{ 0, 1, 0x40000000u },
			{ 0, 2, 0x40400000u },
			{ 0, 3, 0x40800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 4, 0, 0x40e00000u },
			{ 0, 5, 0, 0x40e00000u },
		},
		.err = NULL,
	},
	{
		.name = "color pck probe",
		.ncode = 1,
		.code = {
			{ 0x40800c3d001d8002ull, "pck o0, r0.xyzw, r2" },
		},
		.ninits = 4,
		.inits = {
			{ 0, 0, 0x3f800000u },
			{ 0, 1, 0x3f000000u },
			{ 0, 2, 0x3e800000u },
			{ 0, 3, 0x00000000u },
		},
		.nchecks = 1,
		.checks = {
			{ 1, 0, 0, 0x004080ffu },
		},
		.err = NULL,
	},
	{
		/* h18: the write is made, then the program ends */
		.name = "color pck end",
		.ncode = 1,
		.code = {
			{ 0x40840c3d001d8002ull, "pck o0, r0.xyzw, r2 [end]" },
		},
		.ninits = 5,
		.inits = {
			{ 0, 0, 0x3f800000u },
			{ 0, 1, 0x3f000000u },
			{ 0, 2, 0x3e800000u },
			{ 0, 3, 0x00000000u },
			{ 1, 0, 0x12345678u },
		},
		.nchecks = 1,
		.checks = {
			{ 1, 0, 0, 0x004080ffu },
		},
		.err = NULL,
		.ends = true,
	},
	{
		/* the fields beside h18 do not end it */
		.name = "color pck h17, h19-21",
		.ncode = 1,
		.code = {
			{ 0x40aa0c3d001d8002ull, "pck o0, r0.xyzw, r2 [h17=1 h19_21=5]" },
		},
		.ninits = 1,
		.inits = {
			{ 0, 0, 0x3f800000u },
		},
		.nchecks = 1,
		.checks = {
			{ 1, 0, 0, 0x000000ffu },
		},
		.err = NULL,
	},
	{
		.name = "color pck swizzle",
		.ncode = 1,
		.code = {
			{ 0x40800c3c00864083ull, "pck r4, r0.wzyx, r2" },
		},
		.ninits = 4,
		.inits = {
			{ 0, 0, 0x3f800000u },
			{ 0, 1, 0x3f000000u },
			{ 0, 2, 0x3e800000u },
			{ 0, 3, 0x00000000u },
		},
		.nchecks = 1,
		.checks = {
			{ 0, 4, 0, 0xff804000u },
		},
		.err = NULL,
	},
	{
		.name = "color pck clamp and nan",
		.ncode = 1,
		.code = {
			{ 0x40800c3c009d8002ull, "pck r4, r0.xyzw, r2" },
		},
		.ninits = 4,
		.inits = {
			{ 0, 0, 0xbf800000u },
			{ 0, 1, 0x40000000u },
			{ 0, 2, 0x7fc00000u },
			{ 0, 3, 0x3f000000u },
		},
		.nchecks = 1,
		.checks = {
			{ 0, 4, 0, 0x8000ff00u },
		},
		.err = NULL,
	},
	{
		.name = "conv pck f16 low half",
		.ncode = 1,
		.code = {
			{ 0x40810b84a0040000ull, "pck r0.x, pa0.xxxx, pa0 [h7_8=3 h9_11=5 h16=1]" },
		},
		.ninits = 2,
		.inits = {
			{ 2, 0, 0x3e004000u },
			{ 0, 1, 0x42c60000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 0, 0, 0x40000000u },
			{ 0, 1, 0, 0x42c60000u },
		},
		.err = NULL,
	},
	{
		.name = "conv pck f16 high half",
		.ncode = 1,
		.code = {
			{ 0x40810b84a00d4001ull, "pck r0.x, pa0.yyyy, pa0 [h7_8=3 h9_11=5 h16=1]" },
		},
		.ninits = 1,
		.inits = {
			{ 2, 0, 0x3e004000u },
		},
		.nchecks = 1,
		.checks = {
			{ 0, 0, 0, 0x3fc00000u },
		},
		.err = NULL,
	},
	{
		.name = "conv pck f16 odd second pair",
		.ncode = 1,
		.code = {
			{ 0x40810b84a0040002ull, "pck r0.x, pa0.xxxx, pa2 [h7_8=3 h9_11=5 h16=1]" },
		},
		.ninits = 2,
		.inits = {
			{ 2, 0, 0x3e004000u },
			{ 2, 1, 0x3f000000u },
		},
		.nchecks = 1,
		.checks = {
			{ 0, 0, 0, 0x00000000u },
		},
		.err = NULL,
	},
	/* the color pack from F16 halves (usse2-isa.md, superopt2/superopt3 probe f16 on the A31) */
	{
		.name = "color pck f16 pair form",
		.ncode = 1,
		.code = {
			{ 0x40800a3ca0dd8000ull, "pck r6, pa0.xyzw, pa0 [h9_11=5]" },
		},
		.ninits = 2,
		.inits = {
			{ 2, 0, 0x38003c00u },
			{ 2, 1, 0x30003400u },
		},
		.nchecks = 1,
		.checks = {
			{ 0, 6, 0, 0x204080ffu },
		},
		.err = NULL,
	},
	{
		.name = "color pck f16 bgra",
		.ncode = 1,
		.code = {
			{ 0x40800a3ca0dd0002ull, "pck r6, pa0.xyxw, pa2 [h9_11=5]" },
		},
		.ninits = 2,
		.inits = {
			{ 2, 0, 0x38003c00u },
			{ 2, 1, 0x30003400u },
		},
		.nchecks = 1,
		.checks = {
			{ 0, 6, 0, 0x20ff8040u },
		},
		.err = NULL,
	},
	{
		.name = "color pck f16 from r, lane 0 at r3",
		.ncode = 1,
		.code = {
			{ 0x40800a3c00dd8102ull, "pck r6, r2.xyzw, r2 [h9_11=5]" },
		},
		.ninits = 2,
		.inits = {
			{ 0, 2, 0x38003c00u },
			{ 0, 3, 0x30003400u },
		},
		.nchecks = 1,
		.checks = {
			{ 0, 6, 0, 0x20408040u },
		},
		.err = NULL,
	},
	{
		.name = "color pck f16 clamps, +inf to 0xff",
		.ncode = 1,
		.code = {
			{ 0x40800a3ca0dd8000ull, "pck r6, pa0.xyzw, pa0 [h9_11=5]" },
		},
		.ninits = 2,
		.inits = {
			{ 2, 0, 0xbc004000u },
			{ 2, 1, 0x7c001804u },
		},
		.nchecks = 1,
		.checks = {
			{ 0, 6, 0, 0xff0000ffu },
		},
		.err = NULL,
	},
	{
		.name = "conv pck u8 byte 0",
		.ncode = 1,
		.code = {
			{ 0x40810184a0040000ull, "pck r0.x, pa0.xxxx, pa0 [h7_8=3 h9_11=0 h16=1]" },
		},
		.ninits = 1,
		.inits = {
			{ 2, 0, 0x00000080u },
		},
		.nchecks = 1,
		.checks = {
			{ 0, 0, 0, 0x3f008081u },
		},
		.err = NULL,
	},
	{
		.name = "conv pck usual h9_11 is u8",
		.ncode = 1,
		.code = {
			{ 0x40810d84a0040000ull, "pck r0.x, pa0.xxxx, pa0 [h7_8=3 h16=1]" },
		},
		.ninits = 1,
		.inits = {
			{ 2, 0, 0x00000080u },
		},
		.nchecks = 1,
		.checks = {
			{ 0, 0, 0, 0x3f008081u },
		},
		.err = NULL,
	},
	{
		.name = "conv pck u8 byte 1",
		.ncode = 1,
		.code = {
			{ 0x40810184a00d4001ull, "pck r0.x, pa0.yyyy, pa0 [h7_8=3 h9_11=0 h16=1]" },
		},
		.ninits = 1,
		.inits = {
			{ 2, 0, 0x0000ab80u },
		},
		.nchecks = 1,
		.checks = {
			{ 0, 0, 0, 0x3f2babacu },
		},
		.err = NULL,
	},
	{
		.name = "conv pck dst y",
		.ncode = 1,
		.code = {
			{ 0x40810b88a0040000ull, "pck r0.y, pa0.xxxx, pa0 [h7_8=3 h9_11=5 h16=1]" },
		},
		.ninits = 2,
		.inits = {
			{ 2, 0, 0x00004000u },
			{ 0, 0, 0x42c60000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 0, 0, 0x42c60000u },
			{ 0, 1, 0, 0x40000000u },
		},
		.err = NULL,
	},
	{
		.name = "movi swizzle",
		.ncode = 1,
		.code = {
			{ 0x40c00dbc0f824083ull, "movi i0, r0.wzyx, r2" },
		},
		.ninits = 4,
		.inits = {
			{ 0, 0, 0x3f800000u },
			{ 0, 1, 0x40000000u },
			{ 0, 2, 0x40400000u },
			{ 0, 3, 0x40800000u },
		},
		.nchecks = 4,
		.checks = {
			{ 3, 0, 0, 0x40800000u },
			{ 3, 0, 1, 0x40400000u },
			{ 3, 0, 2, 0x40000000u },
			{ 3, 0, 3, 0x3f800000u },
		},
		.err = NULL,
	},
	{
		.name = "movi mask xy into i1",
		.ncode = 1,
		.code = {
			{ 0x40c00d8c0fb98002ull, "movi i1.xy, r0.xyzw, r2" },
		},
		.ninits = 4,
		.inits = {
			{ 0, 0, 0x3f800000u },
			{ 0, 1, 0x40000000u },
			{ 0, 2, 0x40400000u },
			{ 0, 3, 0x40800000u },
		},
		.nchecks = 4,
		.checks = {
			{ 3, 1, 0, 0x3f800000u },
			{ 3, 1, 1, 0x40000000u },
			{ 3, 1, 2, 0x00000000u },
			{ 3, 1, 3, 0x00000000u },
		},
		.err = NULL,
	},
	{
		.name = "movi i2 from pa",
		.ncode = 1,
		.code = {
			{ 0x40c00dbcafd0c005ull, "movi i2, pa0.yxwz, pa4" },
		},
		.ninits = 4,
		.inits = {
			{ 2, 0, 0x41200000u },
			{ 2, 1, 0x41a00000u },
			{ 2, 4, 0x41f00000u },
			{ 2, 5, 0x42200000u },
		},
		.nchecks = 4,
		.checks = {
			{ 3, 2, 0, 0x41a00000u },
			{ 3, 2, 1, 0x41200000u },
			{ 3, 2, 2, 0x42200000u },
			{ 3, 2, 3, 0x41f00000u },
		},
		.err = NULL,
	},
	{
		.name = "fma bank 3 reads sa2",
		.ncode = 1,
		.code = {
			{ 0x00a08180c0800040ull, "fma r4, r0, b3_2.x, r0" },
		},
		.ninits = 3,
		.inits = {
			{ 0, 0, 0x40000000u },
			{ 0, 1, 0x3f800000u },
			{ 5, 2, 0x40800000u },
		},
		.nchecks = 1,
		.checks = {
			{ 0, 4, 0, 0x41200000u },
		},
		.err = NULL,
	},
	{
		.name = "falu bank 3 reads sa2",
		.ncode = 1,
		.code = {
			{ 0x08a44184c0801040ull, "fadd r4, r0, b3_2.x" },
		},
		.ninits = 3,
		.inits = {
			{ 0, 0, 0x40000000u },
			{ 0, 1, 0x3f800000u },
			{ 5, 2, 0x40800000u },
		},
		.nchecks = 1,
		.checks = {
			{ 0, 4, 0, 0x40c00000u },
		},
		.err = NULL,
	},
	{
		.name = "fscalar bank 3 reads sa2",
		.ncode = 1,
		.code = {
			{ 0x30800000c0000081ull, "frcp r0.x, b3_2.x" },
		},
		.ninits = 3,
		.inits = {
			{ 0, 0, 0x40000000u },
			{ 0, 1, 0x3f800000u },
			{ 5, 2, 0x40800000u },
		},
		.nchecks = 1,
		.checks = {
			{ 0, 0, 0, 0x3e800000u },
		},
		.err = NULL,
	},
	{
		.name = "fma lane clash",
		.ncode = 1,
		.code = {
			{ 0x0080918000000000ull, "fma r0, r0.x, r0, r0" },
		},
		.ninits = 2,
		.inits = {
			{ 0, 0, 0x3f800000u },
			{ 0, 1, 0x40000000u },
		},
		.nchecks = 0,
		.err = "fma lane reads",
	},
	{
		.name = "fma srca vy lane 1",
		.ncode = 1,
		.code = {
			{ 0x00a0118000840001ull, "fma r4, r0.vy, r0, r2.x" },
		},
		.ninits = 3,
		.inits = {
			{ 0, 0, 0x40000000u },
			{ 0, 1, 0x40400000u },
			{ 0, 2, 0x3f000000u },
		},
		.nchecks = 0,
		.err = ".vy",
	},
	{
		.name = "falu lane clash",
		.ncode = 1,
		.code = {
			{ 0x08a4418400001002ull, "fadd r0, r4, r0.x" },
		},
		.ninits = 2,
		.inits = {
			{ 0, 4, 0x41200000u },
			{ 0, 0, 0x3f800000u },
		},
		.nchecks = 0,
		.err = "class 0x01 lane reads",
	},
	{
		.name = "falu fdsx",
		.ncode = 1,
		.code = {
			{ 0x08a4418400843040ull, "fdsx r4, r0, r2" },
		},
		.ninits = 0,
		.nchecks = 0,
		.err = "fdsx",
	},
	{
		.name = "falu fdsy",
		.ncode = 1,
		.code = {
			{ 0x08a4418400844040ull, "fdsy r4, r0, r2" },
		},
		.ninits = 0,
		.nchecks = 0,
		.err = "fdsy",
	},
	{
		/* fdp2, sub-op 7 (hardware, A31 2026-12-27): (8, 0.25) . (4, 0.5) in both lanes */
		.name = "falu fdp2",
		.ncode = 1,
		.code = {
			{ 0x08a4418400447002ull, "fdp2 r2, r4, r0" },
		},
		.ninits = 4,
		.inits = {
			{ 0, 4, 0x41000000u },
			{ 0, 5, 0x3e800000u },
			{ 0, 0, 0x40800000u },
			{ 0, 1, 0x3f000000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 2, 0, 0x42008000u },
			{ 0, 3, 0, 0x42008000u },
		},
		.err = NULL,
	},
	{
		/* l18 clear broadcasts b.x: -3 * 0.7 + 2.5 * 0.7 = -0.35 (hardware) */
		.name = "falu fdp2 b.x",
		.ncode = 1,
		.code = {
			{ 0x08a4418400407002ull, "fdp2 r2, r4, r0.x" },
		},
		.ninits = 4,
		.inits = {
			{ 0, 4, 0xc0400000u },
			{ 0, 5, 0x40200000u },
			{ 0, 0, 0x3f333333u },
			{ 0, 1, 0xc0c00000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 2, 0, 0xbeb33333u },
			{ 0, 3, 0, 0xbeb33333u },
		},
		.err = NULL,
	},
	{
		/* h5 negates b: -(-3 * 0.7 + 2.5 * -6) = 17.1 (hardware) */
		.name = "falu fdp2 -b",
		.ncode = 1,
		.code = {
			{ 0x08a441a400447002ull, "fdp2 r2, r4, -r0" },
		},
		.ninits = 4,
		.inits = {
			{ 0, 4, 0xc0400000u },
			{ 0, 5, 0x40200000u },
			{ 0, 0, 0x3f333333u },
			{ 0, 1, 0xc0c00000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 2, 0, 0x4188cccdu },
			{ 0, 3, 0, 0x4188cccdu },
		},
		.err = NULL,
	},
	{
		/* h8 clear: lane 0 only, r3 kept (hardware) */
		.name = "falu fdp2 mask x",
		.ncode = 1,
		.code = {
			{ 0x08a4408400447002ull, "fdp2 r2, r4, r0 [h7_8=1]" },
		},
		.ninits = 5,
		.inits = {
			{ 0, 4, 0x41000000u },
			{ 0, 5, 0x3e800000u },
			{ 0, 0, 0x40800000u },
			{ 0, 1, 0x3f000000u },
			{ 0, 3, 0x11111111u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 2, 0, 0x42008000u },
			{ 0, 3, 0, 0x11111111u },
		},
		.err = NULL,
	},
	{
		/* a form not run: b in an internal register (pair 60, i0) */
		.name = "falu fdp2 not run",
		.ncode = 1,
		.code = {
			{ 0x08a4418400447000ull | 60u << 6, "fdp2 r2, r0, r120" },
		},
		.ninits = 0,
		.nchecks = 0,
		.err = "fdp2 in a form",
	},
	{
		.name = "falu third select bits",
		.ncode = 1,
		.code = {
			{ 0x08a4418400861040ull, "fadd r4, r0, r2 [l15_17=4]" },
		},
		.ninits = 0,
		.nchecks = 0,
		.err = "third select bits",
	},
	{
		.name = "falu four-lane run addend",
		.ncode = 1,
		.code = {
			{ 0x08a44f840f041002ull, "fadd r120, r4, r0 [h9_11=7]" },
		},
		.ninits = 0,
		.nchecks = 0,
		.err = "four lanes from a register run addend",
	},
	{
		.name = "falu unsupported addend code",
		.ncode = 2,
		.code = {
			{ 0x40c00dbc0f998002ull, "movi i0, r0.xyzw, r2" },
			{ 0x08a4cf840f04103cull, "fadd r120, r120, r0 [h9_11=7 h15=1]" },
		},
		.ninits = 0,
		.nchecks = 0,
		.err = "addend code 12",
	},
	{
		.name = "fdp select 5",
		.ncode = 2,
		.code = {
			{ 0x40c00dbc0f998002ull, "movi i0, r0.xyzw, r2" },
			{ 0x1891808000924a00ull, "fdp4 r4.x, r0.x500, i0.xyzw" },
		},
		.ninits = 0,
		.nchecks = 0,
		.err = "select code 5",
	},
	{
		.name = "fdp3 select 5 in fourth",
		.ncode = 2,
		.code = {
			{ 0x40c00dbc0f998002ull, "movi i0, r0.xyzw, r2" },
			{ 0x188180800092c200ull, "fdp3 r4.x, r0.xy05, i0.xyzw" },
		},
		.ninits = 0,
		.nchecks = 0,
		.err = "select code 5",
	},
	{
		.name = "fmad4 unsupported code",
		.ncode = 1,
		.code = {
			{ 0x18b1818000911180ull, "fmad4 r4, r0.p6, i0.p4, i1.p4" },
		},
		.ninits = 0,
		.nchecks = 0,
		.err = "A code 6",
	},
	{
		.name = "fmad4 four lanes non-internal",
		.ncode = 2,
		.code = {
			{ 0x40c00dbc0f998002ull, "movi i0, r0.xyzw, r2" },
			{ 0x18b1878000910100ull, "fmad4 r4, r0.p4, i0.p4, i0.p4 [h9_10=3]" },
		},
		.ninits = 0,
		.nchecks = 0,
		.err = "not internal",
	},
	{
		.name = "fmul4 mask none",
		.ncode = 1,
		.code = {
			{ 0x18e180000f118100ull, "fmul4 r120._, r0.p4, i0.p4" },
		},
		.ninits = 0,
		.nchecks = 0,
		.err = "write mask ._",
	},
	{
		.name = "pck conversion format",
		.ncode = 1,
		.code = {
			{ 0x40800604a0040000ull, "pck r0.x, pa0.xxxx, pa0 [h9_11=3]" },
		},
		.ninits = 0,
		.nchecks = 0,
		.err = "conversion format",
	},
	{
		.name = "sel not modeled",
		.ncode = 1,
		.code = {
			{ 0x28c40010df941b85ull, "sel r124" },
		},
		.ninits = 0,
		.nchecks = 0,
		.err = "sel:",
	},
	{
		/* round 5 (the S4): gl_Position = a's move copies pa0-pa3 to its slot's o */
		.name = "move 0x07 vec4 copy, slot 0",
		.ncode = 1,
		.code = {
			{ 0x3880152183000000ull, "move.xy [db=1 d=0 sb=2 sv=0 c=0 rpt=1 h5=1 h11=0]" },
		},
		.ninits = 4,
		.inits = {
			{ 2, 0, 0x0a0a0000u }, { 2, 1, 0x0a0a0001u },
			{ 2, 2, 0x0a0a0002u }, { 2, 3, 0x0a0a0003u },
		},
		.nchecks = 4,
		.checks = {
			{ 1, 0, 0, 0x0a0a0000u }, { 1, 1, 0, 0x0a0a0001u },
			{ 1, 2, 0, 0x0a0a0002u }, { 1, 3, 0, 0x0a0a0003u },
		},
	},
	{
		.name = "move 0x07 vec4 copy, slot 1",
		.ncode = 1,
		.code = {
			{ 0x3880152183080000ull, "move.xy [db=1 d=2 sb=2 sv=0 c=0 rpt=1 h5=1 h11=0]" },
		},
		.ninits = 2,
		.inits = { { 2, 0, 0x0a0a0000u }, { 2, 3, 0x0a0a0003u } },
		.nchecks = 3,
		.checks = {
			{ 1, 4, 0, 0x0a0a0000u }, { 1, 7, 0, 0x0a0a0003u }, { 1, 0, 0, 0u },
		},
	},
	{
		/* the same word with h12-13 = 3 (a varying's move): move's h5 is probable */
		.name = "move h5 probable",
		.ncode = 1,
		.code = {
			{ 0x3880352183000000ull, "move.xy [db=1 d=0 sb=2 sv=0 c=0 rpt=3 h5=1 h11=0]" },
		},
		.ninits = 0,
		.nchecks = 0,
		.err = "move with h5",
	},
	{
		/* ... which SGXEMU_GUESS_MOVE07 runs: pa0-pa7 into o0-o7, pair by pair */
		.name = "move h5 guess",
		.ncode = 1,
		.code = {
			{ 0x3880352183000000ull, "move.xy [db=1 d=0 sb=2 sv=0 c=0 rpt=3 h5=1 h11=0]" },
		},
		.ninits = 2,
		.inits = { { 2, 1, 0x0a0a0001u }, { 2, 7, 0x0a0a0007u } },
		.nchecks = 2,
		.checks = { { 1, 1, 0, 0x0a0a0001u }, { 1, 7, 0, 0x0a0a0007u } },
		.guess = "SGXEMU_GUESS_MOVE07",
	},
	/*
	 * class 0x07, the lane move: mesa/src/sgx/isa/tests/sgx2/usse2.txt's hardware vectors
	 * (2026-12-27: the A31's event task, the pixel task on the A31, the S4
	 * and the Fire)
	 */
	{
		.name = "move r3 broadcast into i0",
		.ncode = 1,
		.code = { { 0x38800d080ff00040ull, "move.xyzw [db=0 d=60 sb=0 sv=0 c=3 rpt=0]" } },
		.ninits = 1,
		.inits = { { 0, 3, 0x40a00000u } },
		.nchecks = 4,
		.checks = { { 3, 0, 0, 0x40a00000u }, { 3, 0, 1, 0x40a00000u }, { 3, 0, 2, 0x40a00000u },
			    { 3, 0, 3, 0x40a00000u } },
	},
	{
		.name = "move rpt into i0.w i1.w i2.w",
		.ncode = 1,
		.code = { { 0x38803d0008f00000ull, "move.w [db=0 d=60 sb=0 sv=0 c=0 rpt=3]" } },
		.ninits = 4,
		.inits = { { 0, 0, 0x3f800000u }, { 0, 2, 0x40000000u }, { 0, 4, 0x40400000u },
			   { 0, 6, 0x40800000u } },
		.nchecks = 4,
		.checks = { { 3, 0, 3, 0x3f800000u }, { 3, 1, 3, 0x40000000u }, { 3, 2, 3, 0x40400000u },
			    { 3, 3, 3, 0x40800000u } },
	},
	{
		.name = "move into an r pair",
		.ncode = 1,
		.code = { { 0x38800d000f100000ull, "move.xyzw [db=0 d=4 sb=0 sv=0 c=0 rpt=0]" } },
		.ninits = 3,
		.inits = { { 0, 0, 0x40400000u }, { 0, 10, 0x11111111u }, { 0, 11, 0x22222222u } },
		.nchecks = 4,
		.checks = { { 0, 8, 0, 0x40400000u }, { 0, 9, 0, 0x40400000u }, { 0, 10, 0, 0x11111111u },
			    { 0, 11, 0, 0x22222222u } },
	},
	{
		.name = "move pa0 broadcast",
		.ncode = 1,
		.code = { { 0x38800d008ff00000ull, "move.xyzw [db=0 d=60 sb=2 sv=0 c=0 rpt=0]" } },
		.ninits = 1,
		.inits = { { 2, 0, 0x40400000u } },
		.nchecks = 1,
		.checks = { { 3, 0, 2, 0x40400000u } },
	},
	{
		.name = "move the constant bank",
		.ncode = 1,
		.code = { { 0x38800d00c1f00000ull, "move.x [db=0 d=60 sb=3 sv=0 c=0 rpt=0]" } },
		.ninits = 1,
		.inits = { { 5, 0, 0x7c001804u } },
		.nchecks = 1,
		.checks = { { 3, 0, 0, 0x7c001804u } },
	},
	{
		.name = "move x1",
		.ncode = 1,
		.code = { { 0x38800f080ff00080ull, "move.xyzw [db=0 d=60 sb=0 sv=1 c=1 rpt=0 x1]" } },
		.ninits = 2,
		.inits = { { 0, 3, 0x40a00000u }, { 6, 1, 0x12345678u } },
		.nchecks = 2,
		.checks = { { 3, 0, 0, 0x40a00000u }, { 3, 0, 1, 0x12345678u } },
	},
	{
		.name = "move f16",
		.ncode = 1,
		.code = { { 0x38800c0008f00040ull, "move.w [db=0 d=60 sb=0 sv=0 c=2 rpt=0 f16]" } },
		.ninits = 1,
		.inits = { { 0, 2, 0x3c004000u } },
		.nchecks = 1,
		.checks = { { 3, 0, 3, 0x40000000u } },
	},
	{
		.name = "move into pa",
		.ncode = 1,
		.code = { { 0x38800d0203040080ull, "move.xy [db=2 d=1 sb=0 sv=1 c=0 rpt=0]" } },
		.ninits = 1,
		.inits = { { 0, 4, 0x40400000u } },
		.nchecks = 2,
		.checks = { { 2, 2, 0, 0x40400000u }, { 2, 3, 0, 0x40400000u } },
	},
	{
		.name = "move into o0 ends",
		.ncode = 1,
		.code = { { 0x38840d0101000040ull, "move.x [db=1 d=0 sb=0 sv=0 c=2 rpt=0 end]" } },
		.ninits = 1,
		.inits = { { 0, 2, 0x11223344u } },
		.nchecks = 1,
		.checks = { { 1, 0, 0, 0x11223344u } },
		.ends = true,
	},
	{
		.name = "move h4 open",
		.ncode = 1,
		.code = { { 0x38800d1008f00000ull, "move.w [db=0 d=60 sb=0 sv=0 c=0 rpt=0 h4=1]" } },
		.ninits = 0,
		.nchecks = 0,
		.err = "move with an open bit",
	},
	{
		.name = "move h24 skips (guess)",
		.ncode = 1,
		.code = { { 0x39800d0008f00000ull, "move.w [db=0 d=60 sb=0 sv=0 c=0 rpt=0 h24=1]" } },
		.ninits = 2,
		.inits = { { 0, 0, 0x40400000u }, { 6, 3, 0x77777777u } },
		.nchecks = 1,
		.checks = { { 3, 0, 3, 0x77777777u } },
		.guess = "SGXEMU_GUESS_MOVE07",
	},
	{
		.name = "movp pa2 pa3 into i1.xy",
		.ncode = 1,
		.code = { { 0x38c04da0e3f7c2c1ull, "movp.xy [db=0 d=61 sb=2 s=1 rpt=0]" } },
		.ninits = 2,
		.inits = { { 2, 2, 0x40400000u }, { 2, 3, 0x40a00000u } },
		.nchecks = 2,
		.checks = { { 3, 1, 0, 0x40400000u }, { 3, 1, 1, 0x40a00000u } },
	},
	{
		.name = "movp rpt",
		.ncode = 1,
		.code = { { 0x38c05da0e3f7c2c1ull, "movp.xy [db=0 d=61 sb=2 s=1 rpt=1]" } },
		.ninits = 2,
		.inits = { { 2, 4, 0x40400000u }, { 2, 5, 0x40a00000u } },
		.nchecks = 2,
		.checks = { { 3, 2, 0, 0x40400000u }, { 3, 2, 1, 0x40a00000u } },
	},
	{
		.name = "movp r pair, z and w 0",
		.ncode = 1,
		.code = { { 0x38c04da0cff3c0c1ull, "movp.xyzw [db=0 d=60 sb=0 s=1 rpt=0 l6_13=3]" } },
		.ninits = 4,
		.inits = { { 0, 2, 0x40400000u }, { 0, 3, 0x40a00000u }, { 6, 2, 0x5u }, { 6, 3, 0x6u } },
		.nchecks = 4,
		.checks = { { 3, 0, 0, 0x40400000u }, { 3, 0, 1, 0x40a00000u }, { 3, 0, 2, 0u },
			    { 3, 0, 3, 0u } },
	},
	{
		.name = "movp f16 halves",
		.ncode = 1,
		.code = { { 0x38c04ca0c3f3c0c1ull, "movp.xy [db=0 d=60 sb=0 s=1 rpt=0 f16 l6_13=3]" } },
		.ninits = 1,
		.inits = { { 0, 2, 0x3c004000u } },
		.nchecks = 2,
		.checks = { { 3, 0, 0, 0x40000000u }, { 3, 0, 1, 0x3f800000u } },
	},
	{
		.name = "movp l14-17 open",
		.ncode = 1,
		.code = { { 0x38c04da0c3f000c1ull, "movp.xy [db=0 d=60 sb=0 s=1 rpt=0 l6_13=3 l14_17=0]" } },
		.ninits = 0,
		.nchecks = 0,
		.err = "movp with an open bit",
	},
	{
		.name = "vmov not modeled",
		.ncode = 1,
		.code = {
			{ 0x40c00dbc00824083ull, "vmov r4, r0.wzyx, r2" },
		},
		.ninits = 0,
		.nchecks = 0,
		.err = "vmov:",
	},
	{
		.name = "c03 width 4",
		.ncode = 1,
		.code = {
			{ 0x18c1808000524202ull, "c03 r2.x, r4.xy00, i0.xyzw [h20_22=4]" },
		},
		.ninits = 0,
		.nchecks = 0,
		.err = "c03 width 4",
	},
	{
		.name = "smp not modeled",
		.ncode = 1,
		.code = {
			{ 0xe0010484e0000000ull, "smp.2d pa0, pa0, sa0" },
		},
		.ninits = 0,
		.nchecks = 0,
		.err = "smp: a read outside a pixel or vertex task",
	},
	{
		.name = "smp pn predicate",
		.ncode = 1,
		.code = {
			{ 0xe7010484e0000000ull, "(pn) smp.2d pa0, pa0, sa0" },
		},
		.ninits = 0,
		.nchecks = 0,
		.err = "predicate pn",
	},
	{
		.name = "smp pred false skipped",
		.ncode = 1,
		.code = {
			{ 0xe1010484e0000000ull, "(p0) smp.2d pa0, pa0, sa0" },
		},
		.ninits = 1,
		.inits = {
			{ 4, 0, 0x00000000u },
		},
		.nchecks = 0,
		.err = NULL,
	},
	{
		.name = "smp not p1 runs",
		.ncode = 1,
		.code = {
			{ 0xe6010484e0000000ull, "(!p1) smp.2d pa0, pa0, sa0" },
		},
		.ninits = 1,
		.inits = {
			{ 4, 1, 0x00000000u },
		},
		.nchecks = 0,
		.err = "smp: a read outside a pixel or vertex task",
	},
	/*
	 * fmul16 and fadd16 (class 0x02): mesa/src/sgx/isa/tests/sgx2/usse2.txt's hardware vectors
	 * (A31 pixel tasks, 2026-12-28), on the probes' inputs: r2, r3 (and pa0, pa1) = the F16
	 * halves (1.5, -2.25), (3.0, 0.125), r4, r5 = (2.0, 4.0), (0.5, -1.0), and the destination
	 * marked, so an unwritten lane shows its mark.
	 */
	{
		.name = "f16 fmul16 r6, r2.xyzw, r4.xyzw",
		.ncode = 1,
		.code = {
			{ 0x10a4478400c40081ull, "fmul16 r6, r2.xyzw, r4.xyzw" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xc0803e00u },
			{ 0, 3, 0x30004200u },
			{ 0, 4, 0x44004000u },
			{ 0, 5, 0xbc003800u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xc0803e00u },
			{ 2, 1, 0x30004200u },
			{ 5, 20, 0x40800000u },
			{ 5, 21, 0x3f800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0xc8804200u },
			{ 0, 7, 0, 0xb0003e00u },
		},
	},
	{
		.name = "f16 fadd16 r6, r2.xyzw, r4.xyzw",
		.ncode = 1,
		.code = {
			{ 0x10a4478400c41081ull, "fadd16 r6, r2.xyzw, r4.xyzw" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xc0803e00u },
			{ 0, 3, 0x30004200u },
			{ 0, 4, 0x44004000u },
			{ 0, 5, 0xbc003800u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xc0803e00u },
			{ 2, 1, 0x30004200u },
			{ 5, 20, 0x40800000u },
			{ 5, 21, 0x3f800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0x3f004300u },
			{ 0, 7, 0, 0xbb004300u },
		},
	},
	{
		.name = "f16 fmul16 r6, pa0.xyzw, r4.xyzw",
		.ncode = 1,
		.code = {
			{ 0x10a4478420c40080ull, "fmul16 r6, pa0.xyzw, r4.xyzw" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xc0803e00u },
			{ 0, 3, 0x30004200u },
			{ 0, 4, 0x44004000u },
			{ 0, 5, 0xbc003800u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xc0803e00u },
			{ 2, 1, 0x30004200u },
			{ 5, 20, 0x40800000u },
			{ 5, 21, 0x3f800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0xc8804200u },
			{ 0, 7, 0, 0xb0003e00u },
		},
	},
	{
		.name = "f16 fmul16 r6, r2.xyzw, b3_20.xyzw",
		.ncode = 1,
		.code = {
			{ 0x10a44784c0c40281ull, "fmul16 r6, r2.xyzw, b3_20.xyzw" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xc0803e00u },
			{ 0, 3, 0x30004200u },
			{ 0, 4, 0x44004000u },
			{ 0, 5, 0xbc003800u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xc0803e00u },
			{ 2, 1, 0x30004200u },
			{ 5, 20, 0x40800000u },
			{ 5, 21, 0x3f800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0xc5100000u },
			{ 0, 7, 0, 0x33800000u },
		},
	},
	{
		.name = "f16 fmul16 pa6, r2.xyzw, r4.xyzw",
		.ncode = 1,
		.code = {
			{ 0x10a4478600c40081ull, "fmul16 pa6, r2.xyzw, r4.xyzw" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xc0803e00u },
			{ 0, 3, 0x30004200u },
			{ 0, 4, 0x44004000u },
			{ 0, 5, 0xbc003800u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xc0803e00u },
			{ 2, 1, 0x30004200u },
			{ 5, 20, 0x40800000u },
			{ 5, 21, 0x3f800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 2, 6, 0, 0xc8804200u },
			{ 2, 7, 0, 0xb0003e00u },
		},
	},
	{
		.name = "f16 fmul16 r6, r2.xyzw, r4.yyzw",
		.ncode = 1,
		.code = {
			{ 0x10a4478400c48081ull, "fmul16 r6, r2.xyzw, r4.yyzw" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xc0803e00u },
			{ 0, 3, 0x30004200u },
			{ 0, 4, 0x44004000u },
			{ 0, 5, 0xbc003800u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xc0803e00u },
			{ 2, 1, 0x30004200u },
			{ 5, 20, 0x40800000u },
			{ 5, 21, 0x3f800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0xc8804600u },
			{ 0, 7, 0, 0xb0003e00u },
		},
	},
	{
		.name = "f16 fmul16 r6, r2.xyzw, r4.xxzw",
		.ncode = 1,
		.code = {
			{ 0x10a4478400c00081ull, "fmul16 r6, r2.xyzw, r4.xxzw" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xc0803e00u },
			{ 0, 3, 0x30004200u },
			{ 0, 4, 0x44004000u },
			{ 0, 5, 0xbc003800u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xc0803e00u },
			{ 2, 1, 0x30004200u },
			{ 5, 20, 0x40800000u },
			{ 5, 21, 0x3f800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0xc4804200u },
			{ 0, 7, 0, 0xb0003e00u },
		},
	},
	{
		.name = "f16 fmul16 r6, r2.xyzw, r4.xyww",
		.ncode = 1,
		.code = {
			{ 0x10a4478400e40081ull, "fmul16 r6, r2.xyzw, r4.xyww" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xc0803e00u },
			{ 0, 3, 0x30004200u },
			{ 0, 4, 0x44004000u },
			{ 0, 5, 0xbc003800u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xc0803e00u },
			{ 2, 1, 0x30004200u },
			{ 5, 20, 0x40800000u },
			{ 5, 21, 0x3f800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0xc8804200u },
			{ 0, 7, 0, 0xb000c200u },
		},
	},
	{
		.name = "f16 fmul16 r6, r2.xyzw, r4.zyzw",
		.ncode = 1,
		.code = {
			{ 0x10a4478400c50081ull, "fmul16 r6, r2.xyzw, r4.zyzw" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xc0803e00u },
			{ 0, 3, 0x30004200u },
			{ 0, 4, 0x44004000u },
			{ 0, 5, 0xbc003800u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xc0803e00u },
			{ 2, 1, 0x30004200u },
			{ 5, 20, 0x40800000u },
			{ 5, 21, 0x3f800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0xc8803a00u },
			{ 0, 7, 0, 0xb0003e00u },
		},
	},
	{
		.name = "f16 fmul16 r6, r2.xyzw, r4.0yzw",
		.ncode = 1,
		.code = {
			{ 0x10a4478400c60081ull, "fmul16 r6, r2.xyzw, r4.0yzw" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xc0803e00u },
			{ 0, 3, 0x30004200u },
			{ 0, 4, 0x44004000u },
			{ 0, 5, 0xbc003800u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xc0803e00u },
			{ 2, 1, 0x30004200u },
			{ 5, 20, 0x40800000u },
			{ 5, 21, 0x3f800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0xc8800000u },
			{ 0, 7, 0, 0xb0003e00u },
		},
	},
	{
		.name = "f16 fmul16 r6, r2.xyzw, r4.xwzw",
		.ncode = 1,
		.code = {
			{ 0x10a4478400cc0081ull, "fmul16 r6, r2.xyzw, r4.xwzw" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xc0803e00u },
			{ 0, 3, 0x30004200u },
			{ 0, 4, 0x44004000u },
			{ 0, 5, 0xbc003800u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xc0803e00u },
			{ 2, 1, 0x30004200u },
			{ 5, 20, 0x40800000u },
			{ 5, 21, 0x3f800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0x40804200u },
			{ 0, 7, 0, 0xb0003e00u },
		},
	},
	{
		.name = "f16 fmul16 r6, r2.xyzw, r4.x1zw",
		.ncode = 1,
		.code = {
			{ 0x10a4478400d40081ull, "fmul16 r6, r2.xyzw, r4.x1zw" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xc0803e00u },
			{ 0, 3, 0x30004200u },
			{ 0, 4, 0x44004000u },
			{ 0, 5, 0xbc003800u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xc0803e00u },
			{ 2, 1, 0x30004200u },
			{ 5, 20, 0x40800000u },
			{ 5, 21, 0x3f800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0xc0804200u },
			{ 0, 7, 0, 0xb0003e00u },
		},
	},
	{
		.name = "f16 fmul16 r6, r2.xyzw, r4.xyxw",
		.ncode = 1,
		.code = {
			{ 0x10a4478000c40081ull, "fmul16 r6, r2.xyzw, r4.xyxw" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xc0803e00u },
			{ 0, 3, 0x30004200u },
			{ 0, 4, 0x44004000u },
			{ 0, 5, 0xbc003800u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xc0803e00u },
			{ 2, 1, 0x30004200u },
			{ 5, 20, 0x40800000u },
			{ 5, 21, 0x3f800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0xc8804200u },
			{ 0, 7, 0, 0xb0004600u },
		},
	},
	{
		.name = "f16 fmul16 r6, r2.xyzw, r4.xy2w",
		.ncode = 1,
		.code = {
			{ 0x10a4478c00c40081ull, "fmul16 r6, r2.xyzw, r4.xy2w" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xc0803e00u },
			{ 0, 3, 0x30004200u },
			{ 0, 4, 0x44004000u },
			{ 0, 5, 0xbc003800u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xc0803e00u },
			{ 2, 1, 0x30004200u },
			{ 5, 20, 0x40800000u },
			{ 5, 21, 0x3f800000u },
		},
		.nchecks = 0,
		.err = "select 6 is probably 2.0",
	},
	{
		.name = "f16 fmul16 r6, r2.xyzw, r4.xy2w, guessed",
		.ncode = 1,
		.code = {
			{ 0x10a4478c00c40081ull, "fmul16 r6, r2.xyzw, r4.xy2w" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xc0803e00u },
			{ 0, 3, 0x30004200u },
			{ 0, 4, 0x44004000u },
			{ 0, 5, 0xbc003800u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xc0803e00u },
			{ 2, 1, 0x30004200u },
			{ 5, 20, 0x40800000u },
			{ 5, 21, 0x3f800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0xc8804200u },
			{ 0, 7, 0, 0xb0004600u },
		},
		.guess = "SGXEMU_GUESS_F16",
	},
	{
		.name = "f16 fmul16 r6, r2.xyzw, r4.xyzz",
		.ncode = 1,
		.code = {
			{ 0x10a0478400c40081ull, "fmul16 r6, r2.xyzw, r4.xyzz" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xc0803e00u },
			{ 0, 3, 0x30004200u },
			{ 0, 4, 0x44004000u },
			{ 0, 5, 0xbc003800u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xc0803e00u },
			{ 2, 1, 0x30004200u },
			{ 5, 20, 0x40800000u },
			{ 5, 21, 0x3f800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0xc8804200u },
			{ 0, 7, 0, 0x2c003e00u },
		},
	},
	{
		.name = "f16 fmul16 r6, r2.xyzw, r4.xyzy",
		.ncode = 1,
		.code = {
			{ 0x1084478400c40081ull, "fmul16 r6, r2.xyzw, r4.xyzy" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xc0803e00u },
			{ 0, 3, 0x30004200u },
			{ 0, 4, 0x44004000u },
			{ 0, 5, 0xbc003800u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xc0803e00u },
			{ 2, 1, 0x30004200u },
			{ 5, 20, 0x40800000u },
			{ 5, 21, 0x3f800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0xc8804200u },
			{ 0, 7, 0, 0x38003e00u },
		},
	},
	{
		.name = "f16 fmul16 r6, r2.xyzw, r4.xyzh",
		.ncode = 1,
		.code = {
			{ 0x10e4478400c40081ull, "fmul16 r6, r2.xyzw, r4.xyzh" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xc0803e00u },
			{ 0, 3, 0x30004200u },
			{ 0, 4, 0x44004000u },
			{ 0, 5, 0xbc003800u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xc0803e00u },
			{ 2, 1, 0x30004200u },
			{ 5, 20, 0x40800000u },
			{ 5, 21, 0x3f800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0xc8804200u },
			{ 0, 7, 0, 0x2c003e00u },
		},
	},
	{
		.name = "f16 fmul16 r6, |r2.xyzw|, r4.xyzw",
		.ncode = 1,
		.code = {
			{ 0x10a4479400c40081ull, "fmul16 r6, |r2.xyzw|, r4.xyzw" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xc0803e00u },
			{ 0, 3, 0x30004200u },
			{ 0, 4, 0x44004000u },
			{ 0, 5, 0xbc003800u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xc0803e00u },
			{ 2, 1, 0x30004200u },
			{ 5, 20, 0x40800000u },
			{ 5, 21, 0x3f800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0x48804200u },
			{ 0, 7, 0, 0xb0003e00u },
		},
	},
	{
		.name = "f16 fmul16 r6, -r2.xyzw, r4.xyzw",
		.ncode = 1,
		.code = {
			{ 0x10a447a400c40081ull, "fmul16 r6, -r2.xyzw, r4.xyzw" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xc0803e00u },
			{ 0, 3, 0x30004200u },
			{ 0, 4, 0x44004000u },
			{ 0, 5, 0xbc003800u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xc0803e00u },
			{ 2, 1, 0x30004200u },
			{ 5, 20, 0x40800000u },
			{ 5, 21, 0x3f800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0x4880c200u },
			{ 0, 7, 0, 0x3000be00u },
		},
	},
	{
		.name = "f16 fmul16 r6, r2.xyzw, |r4.xyzw|",
		.ncode = 1,
		.code = {
			{ 0x10a447c400c40081ull, "fmul16 r6, r2.xyzw, |r4.xyzw|" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xc0803e00u },
			{ 0, 3, 0x30004200u },
			{ 0, 4, 0x44004000u },
			{ 0, 5, 0xbc003800u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xc0803e00u },
			{ 2, 1, 0x30004200u },
			{ 5, 20, 0x40800000u },
			{ 5, 21, 0x3f800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0xc8804200u },
			{ 0, 7, 0, 0x30003e00u },
		},
	},
	{
		.name = "f16 fmul16 r6.yzw, r2.xyzw, r4.xyzw",
		.ncode = 1,
		.code = {
			{ 0x10a4470400c40081ull, "fmul16 r6.yzw, r2.xyzw, r4.xyzw" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xc0803e00u },
			{ 0, 3, 0x30004200u },
			{ 0, 4, 0x44004000u },
			{ 0, 5, 0xbc003800u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xc0803e00u },
			{ 2, 1, 0x30004200u },
			{ 5, 20, 0x40800000u },
			{ 5, 21, 0x3f800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0xc8800006u },
			{ 0, 7, 0, 0xb0003e00u },
		},
	},
	{
		.name = "f16 fmul16 r6.xzw, r2.xyzw, r4.xyzw",
		.ncode = 1,
		.code = {
			{ 0x10a4468400c40081ull, "fmul16 r6.xzw, r2.xyzw, r4.xyzw" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xc0803e00u },
			{ 0, 3, 0x30004200u },
			{ 0, 4, 0x44004000u },
			{ 0, 5, 0xbc003800u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xc0803e00u },
			{ 2, 1, 0x30004200u },
			{ 5, 20, 0x40800000u },
			{ 5, 21, 0x3f800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0x7e7e4200u },
			{ 0, 7, 0, 0xb0003e00u },
		},
	},
	{
		.name = "f16 fmul16 r6.xyw, r2.xyzw, r4.xyzw",
		.ncode = 1,
		.code = {
			{ 0x10a4458400c40081ull, "fmul16 r6.xyw, r2.xyzw, r4.xyzw" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xc0803e00u },
			{ 0, 3, 0x30004200u },
			{ 0, 4, 0x44004000u },
			{ 0, 5, 0xbc003800u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xc0803e00u },
			{ 2, 1, 0x30004200u },
			{ 5, 20, 0x40800000u },
			{ 5, 21, 0x3f800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0xc8804200u },
			{ 0, 7, 0, 0xb0000007u },
		},
	},
	{
		.name = "f16 fmul16 r6.xyz, r2.xyzw, r4.xyzw",
		.ncode = 1,
		.code = {
			{ 0x10a4438400c40081ull, "fmul16 r6.xyz, r2.xyzw, r4.xyzw" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xc0803e00u },
			{ 0, 3, 0x30004200u },
			{ 0, 4, 0x44004000u },
			{ 0, 5, 0xbc003800u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xc0803e00u },
			{ 2, 1, 0x30004200u },
			{ 5, 20, 0x40800000u },
			{ 5, 21, 0x3f800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0xc8804200u },
			{ 0, 7, 0, 0x7e7e3e00u },
		},
	},
	{
		.name = "f16 fmul16 r6, r2.xxxx, r4.xyzw",
		.ncode = 1,
		.code = {
			{ 0x10a4078400c40081ull, "fmul16 r6, r2.xxxx, r4.xyzw" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xc0803e00u },
			{ 0, 3, 0x30004200u },
			{ 0, 4, 0x44004000u },
			{ 0, 5, 0xbc003800u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xc0803e00u },
			{ 2, 1, 0x30004200u },
			{ 5, 20, 0x40800000u },
			{ 5, 21, 0x3f800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0x46004200u },
			{ 0, 7, 0, 0xbe003a00u },
		},
	},
	{
		.name = "f16 fmul16 r6, r2.yzww, r4.xyzw",
		.ncode = 1,
		.code = {
			{ 0x10a4578400c40081ull, "fmul16 r6, r2.yzww, r4.xyzw" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xc0803e00u },
			{ 0, 3, 0x30004200u },
			{ 0, 4, 0x44004000u },
			{ 0, 5, 0xbc003800u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xc0803e00u },
			{ 2, 1, 0x30004200u },
			{ 5, 20, 0x40800000u },
			{ 5, 21, 0x3f800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0x4a00c480u },
			{ 0, 7, 0, 0xb0002c00u },
		},
	},
	{
		.name = "f16 fmul16 r6, r2.yzxz, r4.xyzw",
		.ncode = 1,
		.code = {
			{ 0x10a4c78400c40081ull, "fmul16 r6, r2.yzxz, r4.xyzw" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xc0803e00u },
			{ 0, 3, 0x30004200u },
			{ 0, 4, 0x44004000u },
			{ 0, 5, 0xbc003800u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xc0803e00u },
			{ 2, 1, 0x30004200u },
			{ 5, 20, 0x40800000u },
			{ 5, 21, 0x3f800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0x4a00c480u },
			{ 0, 7, 0, 0xc2003a00u },
		},
	},
	{
		.name = "f16 fmul16 r6, r2, r4.xyzw [asw=6]",
		.ncode = 1,
		.code = {
			{ 0x10a4678400c40081ull, "fmul16 r6, r2, r4.xyzw [asw=6]" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xc0803e00u },
			{ 0, 3, 0x30004200u },
			{ 0, 4, 0x44004000u },
			{ 0, 5, 0xbc003800u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xc0803e00u },
			{ 2, 1, 0x30004200u },
			{ 5, 20, 0x40800000u },
			{ 5, 21, 0x3f800000u },
		},
		.nchecks = 0,
		.err = "swizzle code 6 is not known",
	},
	{
		.name = "f16 fmul16 r6, r2, r4.xyzw [asw=20]",
		.ncode = 1,
		.code = {
			{ 0x10a5478400c40081ull, "fmul16 r6, r2, r4.xyzw [asw=20]" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xc0803e00u },
			{ 0, 3, 0x30004200u },
			{ 0, 4, 0x44004000u },
			{ 0, 5, 0xbc003800u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xc0803e00u },
			{ 2, 1, 0x30004200u },
			{ 5, 20, 0x40800000u },
			{ 5, 21, 0x3f800000u },
		},
		.nchecks = 0,
		.err = "swizzle code 20 is not known",
	},
	{
		/* the A31, 2026-12-28: l12-14 every value, set 1 (r2, r3 = (1.5, -2.25), (3.0, 0.125);
		 * r4, r5 = (2.0, 4.0), (0.5, -1.0)) and set 2 (r2, r3 = (2.75, -1.5), (0.25, -3.25);
		 * r4, r5 = (1.0, 0.5), (-2.0, 8.0)) */
		.name = "f16 fsubfl16 r6, r2.xyzw, r4.xyzw",
		.ncode = 1,
		.code = {
			{ 0x10a4478400c42081ull, "fsubfl16 r6, r2.xyzw, r4.xyzw" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xc0803e00u },
			{ 0, 3, 0x30004200u },
			{ 0, 4, 0x44004000u },
			{ 0, 5, 0xbc003800u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xc0803e00u },
			{ 2, 1, 0x30004200u },
			{ 5, 20, 0x40800000u },
			{ 5, 21, 0x3f800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0x47003c00u },
			{ 0, 7, 0, 0xbc00c100u },
		},
	},
	{
		.name = "f16 fsub16b r6, r2.xyzw, r4.xyzw",
		.ncode = 1,
		.code = {
			{ 0x10a4478400c43081ull, "fsub16b r6, r2.xyzw, r4.xyzw" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xc0803e00u },
			{ 0, 3, 0x30004200u },
			{ 0, 4, 0x44004000u },
			{ 0, 5, 0xbc003800u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xc0803e00u },
			{ 2, 1, 0x30004200u },
			{ 5, 20, 0x40800000u },
			{ 5, 21, 0x3f800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0x46403800u },
			{ 0, 7, 0, 0xbc80c100u },
		},
	},
	{
		.name = "f16 fsub16 r6, r2.xyzw, r4.xyzw",
		.ncode = 1,
		.code = {
			{ 0x10a4478400c44081ull, "fsub16 r6, r2.xyzw, r4.xyzw" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xc0803e00u },
			{ 0, 3, 0x30004200u },
			{ 0, 4, 0x44004000u },
			{ 0, 5, 0xbc003800u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xc0803e00u },
			{ 2, 1, 0x30004200u },
			{ 5, 20, 0x40800000u },
			{ 5, 21, 0x3f800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0x46403800u },
			{ 0, 7, 0, 0xbc80c100u },
		},
	},
	{
		.name = "f16 fmin16 r6, r2.xyzw, r4.xyzw",
		.ncode = 1,
		.code = {
			{ 0x10a4478400c45081ull, "fmin16 r6, r2.xyzw, r4.xyzw" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xc0803e00u },
			{ 0, 3, 0x30004200u },
			{ 0, 4, 0x44004000u },
			{ 0, 5, 0xbc003800u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xc0803e00u },
			{ 2, 1, 0x30004200u },
			{ 5, 20, 0x40800000u },
			{ 5, 21, 0x3f800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0xc0803e00u },
			{ 0, 7, 0, 0xbc003800u },
		},
	},
	{
		.name = "f16 fmax16 r6, r2.xyzw, r4.xyzw",
		.ncode = 1,
		.code = {
			{ 0x10a4478400c46081ull, "fmax16 r6, r2.xyzw, r4.xyzw" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xc0803e00u },
			{ 0, 3, 0x30004200u },
			{ 0, 4, 0x44004000u },
			{ 0, 5, 0xbc003800u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xc0803e00u },
			{ 2, 1, 0x30004200u },
			{ 5, 20, 0x40800000u },
			{ 5, 21, 0x3f800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0x44004000u },
			{ 0, 7, 0, 0x30004200u },
		},
	},
	{
		.name = "f16 fdp4_16 r6, r2.xyzw, r4.xyzw",
		.ncode = 1,
		.code = {
			{ 0x10a4478400c47081ull, "fdp4_16 r6, r2.xyzw, r4.xyzw" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xc0803e00u },
			{ 0, 3, 0x30004200u },
			{ 0, 4, 0x44004000u },
			{ 0, 5, 0xbc003800u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xc0803e00u },
			{ 2, 1, 0x30004200u },
			{ 5, 20, 0x40800000u },
			{ 5, 21, 0x3f800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0xc4a0c4a0u },
			{ 0, 7, 0, 0xc4a0c4a0u },
		},
	},
	{
		/* constructed: the dot in the lanes x and z, the other two keep their marks */
		.name = "f16 fdp4_16 r6.xz, r2.xyzw, r4.xyzw",
		.ncode = 1,
		.code = {
			{ 0x10a4428400c47081ull, "fdp4_16 r6.xz, r2.xyzw, r4.xyzw" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xc0803e00u },
			{ 0, 3, 0x30004200u },
			{ 0, 4, 0x44004000u },
			{ 0, 5, 0xbc003800u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xc0803e00u },
			{ 2, 1, 0x30004200u },
			{ 5, 20, 0x40800000u },
			{ 5, 21, 0x3f800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0x7e7ec4a0u },
			{ 0, 7, 0, 0x7e7ec4a0u },
		},
	},
	{
		.name = "f16 fmul16 set 2",
		.ncode = 1,
		.code = {
			{ 0x10a4478400c40081ull, "fmul16 r6, r2.xyzw, r4.xyzw" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xbe004180u },
			{ 0, 3, 0xc2803400u },
			{ 0, 4, 0x38003c00u },
			{ 0, 5, 0x4800c000u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xbe004180u },
			{ 2, 1, 0xc2803400u },
			{ 5, 20, 0x38003c00u },
			{ 5, 21, 0x4800c000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0xba004180u },
			{ 0, 7, 0, 0xce80b800u },
		},
	},
	{
		.name = "f16 fadd16 set 2",
		.ncode = 1,
		.code = {
			{ 0x10a4478400c41081ull, "fadd16 r6, r2.xyzw, r4.xyzw" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xbe004180u },
			{ 0, 3, 0xc2803400u },
			{ 0, 4, 0x38003c00u },
			{ 0, 5, 0x4800c000u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xbe004180u },
			{ 2, 1, 0xc2803400u },
			{ 5, 20, 0x38003c00u },
			{ 5, 21, 0x4800c000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0xbc004380u },
			{ 0, 7, 0, 0x44c0bf00u },
		},
	},
	{
		.name = "f16 fsubfl16 set 2",
		.ncode = 1,
		.code = {
			{ 0x10a4478400c42081ull, "fsubfl16 r6, r2.xyzw, r4.xyzw" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xbe004180u },
			{ 0, 3, 0xc2803400u },
			{ 0, 4, 0x38003c00u },
			{ 0, 5, 0x4800c000u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xbe004180u },
			{ 2, 1, 0xc2803400u },
			{ 5, 20, 0x38003c00u },
			{ 5, 21, 0x4800c000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0x4100bc00u },
			{ 0, 7, 0, 0x4a00c000u },
		},
	},
	{
		.name = "f16 fsub16b set 2",
		.ncode = 1,
		.code = {
			{ 0x10a4478400c43081ull, "fsub16b r6, r2.xyzw, r4.xyzw" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xbe004180u },
			{ 0, 3, 0xc2803400u },
			{ 0, 4, 0x38003c00u },
			{ 0, 5, 0x4800c000u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xbe004180u },
			{ 2, 1, 0xc2803400u },
			{ 5, 20, 0x38003c00u },
			{ 5, 21, 0x4800c000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0x4000bf00u },
			{ 0, 7, 0, 0x49a0c080u },
		},
	},
	{
		.name = "f16 fsub16 set 2",
		.ncode = 1,
		.code = {
			{ 0x10a4478400c44081ull, "fsub16 r6, r2.xyzw, r4.xyzw" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xbe004180u },
			{ 0, 3, 0xc2803400u },
			{ 0, 4, 0x38003c00u },
			{ 0, 5, 0x4800c000u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xbe004180u },
			{ 2, 1, 0xc2803400u },
			{ 5, 20, 0x38003c00u },
			{ 5, 21, 0x4800c000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0x4000bf00u },
			{ 0, 7, 0, 0x49a0c080u },
		},
	},
	{
		.name = "f16 fmin16 set 2",
		.ncode = 1,
		.code = {
			{ 0x10a4478400c45081ull, "fmin16 r6, r2.xyzw, r4.xyzw" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xbe004180u },
			{ 0, 3, 0xc2803400u },
			{ 0, 4, 0x38003c00u },
			{ 0, 5, 0x4800c000u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xbe004180u },
			{ 2, 1, 0xc2803400u },
			{ 5, 20, 0x38003c00u },
			{ 5, 21, 0x4800c000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0xbe003c00u },
			{ 0, 7, 0, 0xc280c000u },
		},
	},
	{
		.name = "f16 fmax16 set 2",
		.ncode = 1,
		.code = {
			{ 0x10a4478400c46081ull, "fmax16 r6, r2.xyzw, r4.xyzw" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xbe004180u },
			{ 0, 3, 0xc2803400u },
			{ 0, 4, 0x38003c00u },
			{ 0, 5, 0x4800c000u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xbe004180u },
			{ 2, 1, 0xc2803400u },
			{ 5, 20, 0x38003c00u },
			{ 5, 21, 0x4800c000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0x38004180u },
			{ 0, 7, 0, 0x48003400u },
		},
	},
	{
		.name = "f16 fdp4_16 set 2",
		.ncode = 1,
		.code = {
			{ 0x10a4478400c47081ull, "fdp4_16 r6, r2.xyzw, r4.xyzw" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xbe004180u },
			{ 0, 3, 0xc2803400u },
			{ 0, 4, 0x38003c00u },
			{ 0, 5, 0x4800c000u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xbe004180u },
			{ 2, 1, 0xc2803400u },
			{ 5, 20, 0x38003c00u },
			{ 5, 21, 0x4800c000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0xce20ce20u },
			{ 0, 7, 0, 0xce20ce20u },
		},
	},
	{
		.name = "f16 fsub16 with h5",
		.ncode = 1,
		.code = {
			{ 0x10a447a400c44081ull, "fsub16 r6, -r2.xyzw, r4.xyzw" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xc0803e00u },
			{ 0, 3, 0x30004200u },
			{ 0, 4, 0x44004000u },
			{ 0, 5, 0xbc003800u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xc0803e00u },
			{ 2, 1, 0x30004200u },
			{ 5, 20, 0x40800000u },
			{ 5, 21, 0x3f800000u },
		},
		.nchecks = 0,
		.err = "h5 outside a multiply was not run",
	},
	{
		.name = "f16 fmul16 r6, r2.xyzw, r4.xyzw [h11=1]",
		.ncode = 1,
		.code = {
			{ 0x10a44f8400c40081ull, "fmul16 r6, r2.xyzw, r4.xyzw [h11=1]" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xc0803e00u },
			{ 0, 3, 0x30004200u },
			{ 0, 4, 0x44004000u },
			{ 0, 5, 0xbc003800u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xc0803e00u },
			{ 2, 1, 0x30004200u },
			{ 5, 20, 0x40800000u },
			{ 5, 21, 0x3f800000u },
		},
		.nchecks = 0,
		.err = "with an open bit",
	},
	{
		.name = "f16 fmul16 r6, r2.xyzw, r4.xyzw [h17=1]",
		.ncode = 1,
		.code = {
			{ 0x10a6478400c40081ull, "fmul16 r6, r2.xyzw, r4.xyzw [h17=1]" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xc0803e00u },
			{ 0, 3, 0x30004200u },
			{ 0, 4, 0x44004000u },
			{ 0, 5, 0xbc003800u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xc0803e00u },
			{ 2, 1, 0x30004200u },
			{ 5, 20, 0x40800000u },
			{ 5, 21, 0x3f800000u },
		},
		.nchecks = 0,
		.err = "with an open bit",
	},
	{
		.name = "f16 fadd16 with h5",
		.ncode = 1,
		.code = {
			{ 0x10a447a400c41081ull, "fadd16 r6, -r2.xyzw, r4.xyzw" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xc0803e00u },
			{ 0, 3, 0x30004200u },
			{ 0, 4, 0x44004000u },
			{ 0, 5, 0xbc003800u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xc0803e00u },
			{ 2, 1, 0x30004200u },
			{ 5, 20, 0x40800000u },
			{ 5, 21, 0x3f800000u },
		},
		.nchecks = 0,
		.err = "h5 in an add was not run",
	},
	{
		.name = "f16 fadd16 with h5, guessed",
		.ncode = 1,
		.code = {
			{ 0x10a447a400c41081ull, "fadd16 r6, -r2.xyzw, r4.xyzw" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xc0803e00u },
			{ 0, 3, 0x30004200u },
			{ 0, 4, 0x44004000u },
			{ 0, 5, 0xbc003800u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xc0803e00u },
			{ 2, 1, 0x30004200u },
			{ 5, 20, 0x40800000u },
			{ 5, 21, 0x3f800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 6, 0, 0x46403800u },
			{ 0, 7, 0, 0xbc80c100u },
		},
		.guess = "SGXEMU_GUESS_F16",
	},
	{
		.name = "f16 h5 beside A's abs",
		.ncode = 1,
		.code = {
			{ 0x10a447b400c40081ull, "fmul16 r6, -|r2.xyzw|, r4.xyzw" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xc0803e00u },
			{ 0, 3, 0x30004200u },
			{ 0, 4, 0x44004000u },
			{ 0, 5, 0xbc003800u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xc0803e00u },
			{ 2, 1, 0x30004200u },
			{ 5, 20, 0x40800000u },
			{ 5, 21, 0x3f800000u },
		},
		.nchecks = 0,
		.err = "h5 beside A's abs was not run",
	},
	{
		.name = "f16 A bank 3",
		.ncode = 1,
		.code = {
			{ 0x10a4478430c40081ull, "fmul16 r6, b3_2.xyzw, r4.xyzw" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xc0803e00u },
			{ 0, 3, 0x30004200u },
			{ 0, 4, 0x44004000u },
			{ 0, 5, 0xbc003800u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xc0803e00u },
			{ 2, 1, 0x30004200u },
			{ 5, 20, 0x40800000u },
			{ 5, 21, 0x3f800000u },
		},
		.nchecks = 0,
		.err = "bank 3 on A was not run",
	},
	{
		.name = "f16 dst bank 3",
		.ncode = 1,
		.code = {
			{ 0x10a4478700c40081ull, "fmul16 b3_6, r2.xyzw, r4.xyzw" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xc0803e00u },
			{ 0, 3, 0x30004200u },
			{ 0, 4, 0x44004000u },
			{ 0, 5, 0xbc003800u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xc0803e00u },
			{ 2, 1, 0x30004200u },
			{ 5, 20, 0x40800000u },
			{ 5, 21, 0x3f800000u },
		},
		.nchecks = 0,
		.err = "bank 3 on the destination was not run",
	},
	{
		.name = "f16 dst over B",
		.ncode = 1,
		.code = {
			{ 0x10a4478400840081ull, "fmul16 r4, r2.xyzw, r4.xyzw" },
		},
		.ninits = 10,
		.inits = {
			{ 0, 2, 0xc0803e00u },
			{ 0, 3, 0x30004200u },
			{ 0, 4, 0x44004000u },
			{ 0, 5, 0xbc003800u },
			{ 0, 6, 0x7e7e0006u },
			{ 0, 7, 0x7e7e0007u },
			{ 2, 0, 0xc0803e00u },
			{ 2, 1, 0x30004200u },
			{ 5, 20, 0x40800000u },
			{ 5, 21, 0x3f800000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 4, 0, 0xc8804200u },
			{ 0, 5, 0, 0xb0003e00u },
		},
	},
	{
		/* ASSUMPTION: 1200 * 1200 clamps to 65504, as class 0x00's F16 form does */
		.name = "f16 clamp",
		.ncode = 1,
		.code = {
			{ 0x10a4478400c40081ull, "fmul16 r6, r2.xyzw, r4.xyzw" },
		},
		.ninits = 4,
		.inits = {
			{ 0, 2, 0xdcb05cb0u },
			{ 0, 3, 0x00000000u },
			{ 0, 4, 0x5cb05cb0u },
			{ 0, 5, 0x00000000u },
		},
		.nchecks = 1,
		.checks = {
			{ 0, 6, 0, 0xfbff7bffu },
		},
	},
	/*
	 * fdual (class 0x04): mesa/src/sgx/isa/tests/sgx2/usse2.txt's hardware vectors (A31 event
	 * and pixel tasks, S4 and Fire pixel tasks, 2026-12-27), on the probes' inputs: i0-i2 and
	 * r0, r1 as the probes set them. The rsq vector's i1.x is the model's
	 * 1/sqrt(101) rounded to nearest (0x3dcbc89b); the hardware read 0x3dcbc89a, one ulp
	 * lower, as the scalar unit's frsq may too (the model's frsq rounds the same way).
	 */
	{
		.name = "fdual census mul.rcp",
		.ncode = 1,
		.code = {
			{ 0x20807148100c0080ull, "fdual.mul.rcp r0, r0 [ai=0 asw=5 bi=0 bsw=2 sd=1 smask=1 route=0]" },
		},
		.ninits = 14,
		.inits = {
			{ 6, 0, 0x40000000u },
			{ 6, 1, 0x40400000u },
			{ 6, 2, 0x40a00000u },
			{ 6, 3, 0x40e00000u },
			{ 6, 4, 0x41300000u },
			{ 6, 5, 0x41500000u },
			{ 6, 6, 0x41880000u },
			{ 6, 7, 0x41980000u },
			{ 6, 8, 0x41b80000u },
			{ 6, 9, 0x41e80000u },
			{ 6, 10, 0x41f80000u },
			{ 6, 11, 0x42140000u },
			{ 0, 0, 0x42ca0000u },
			{ 0, 1, 0x42ce0000u },
		},
		.nchecks = 3,
		.checks = {
			{ 0, 0, 0, 0x41700000u },
			{ 0, 1, 0, 0x41c80000u },
			{ 3, 1, 0, 0x3c2237c3u },
		},
		.err = NULL,
	},
	{
		.name = "fdual pixel mul.rcp into r2",
		.ncode = 1,
		.code = {
			{ 0x20807148102c0080ull, "fdual.mul.rcp r2, r0 [ai=0 asw=5 bi=0 bsw=2 sd=1 smask=1 route=0]" },
		},
		.ninits = 16,
		.inits = {
			{ 6, 0, 0x40400000u },
			{ 6, 1, 0x40a00000u },
			{ 6, 2, 0x40400000u },
			{ 6, 3, 0x40a00000u },
			{ 6, 4, 0x41b80000u },
			{ 6, 5, 0x41e80000u },
			{ 6, 6, 0x41f80000u },
			{ 6, 7, 0x42140000u },
			{ 6, 8, 0x40400000u },
			{ 6, 9, 0x40a00000u },
			{ 6, 10, 0x40400000u },
			{ 6, 11, 0x40a00000u },
			{ 0, 0, 0x42ca0000u },
			{ 0, 1, 0x42ce0000u },
			{ 0, 2, 0x00000000u },
			{ 0, 3, 0x00000000u },
		},
		.nchecks = 3,
		.checks = {
			{ 0, 2, 0, 0x41700000u },
			{ 0, 3, 0, 0x41100000u },
			{ 3, 1, 0, 0x3c2237c3u },
		},
		.err = NULL,
	},
	{
		.name = "fdual pixel dp3.rsq",
		.ncode = 1,
		.code = {
			{ 0x2080614810440080ull, "fdual.dp3.rsq r2, r0 [ai=0 asw=5 bi=0 bsw=2 sd=1 smask=1 route=0]" },
		},
		.ninits = 16,
		.inits = {
			{ 6, 0, 0x40400000u },
			{ 6, 1, 0x40a00000u },
			{ 6, 2, 0x40400000u },
			{ 6, 3, 0x40a00000u },
			{ 6, 4, 0x41b80000u },
			{ 6, 5, 0x41e80000u },
			{ 6, 6, 0x41f80000u },
			{ 6, 7, 0x42140000u },
			{ 6, 8, 0x40400000u },
			{ 6, 9, 0x40a00000u },
			{ 6, 10, 0x40400000u },
			{ 6, 11, 0x40a00000u },
			{ 0, 0, 0x42ca0000u },
			{ 0, 1, 0x42ce0000u },
			{ 0, 2, 0x00000000u },
			{ 0, 3, 0x00000000u },
		},
		.nchecks = 3,
		.checks = {
			{ 0, 2, 0, 0x421c0000u },
			{ 0, 3, 0, 0x00000000u },
			{ 3, 1, 0, 0x3dcbc89au },	/* rsq(101) as the A31 gave it (probes3); exact 0x3dcbc89b */
		},
		.err = NULL,
	},
	{
		.name = "fdual pixel mad.mov",
		.ncode = 1,
		.code = {
			{ 0x2080594810400080ull, "fdual.mad.mov r2, r0 [ai=0 asw=5 bi=0 bsw=2 sd=1 smask=1 route=0]" },
		},
		.ninits = 16,
		.inits = {
			{ 6, 0, 0x40400000u },
			{ 6, 1, 0x40a00000u },
			{ 6, 2, 0x40400000u },
			{ 6, 3, 0x40a00000u },
			{ 6, 4, 0x41b80000u },
			{ 6, 5, 0x41e80000u },
			{ 6, 6, 0x41f80000u },
			{ 6, 7, 0x42140000u },
			{ 6, 8, 0x40400000u },
			{ 6, 9, 0x40a00000u },
			{ 6, 10, 0x40400000u },
			{ 6, 11, 0x40a00000u },
			{ 0, 0, 0x42ca0000u },
			{ 0, 1, 0x42ce0000u },
			{ 0, 2, 0x00000000u },
			{ 0, 3, 0x00000000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 2, 0, 0x41900000u },
			{ 3, 1, 0, 0x42ca0000u },
		},
		.err = NULL,
	},
	{
		.name = "fdual ssq",
		.ncode = 1,
		.code = {
			{ 0x2080714810080080ull, "fdual.ssq.rcp r0, r0 [ai=0 asw=5 bi=0 bsw=2 sd=1 smask=1 route=0]" },
		},
		.ninits = 14,
		.inits = {
			{ 6, 0, 0x41300000u },
			{ 6, 1, 0x41500000u },
			{ 6, 2, 0x41880000u },
			{ 6, 3, 0x41980000u },
			{ 6, 4, 0x41b80000u },
			{ 6, 5, 0x41e80000u },
			{ 6, 6, 0x41f80000u },
			{ 6, 7, 0x42140000u },
			{ 6, 8, 0x42240000u },
			{ 6, 9, 0x422c0000u },
			{ 6, 10, 0x423c0000u },
			{ 6, 11, 0x42540000u },
			{ 0, 0, 0x42ca0000u },
			{ 0, 1, 0x42ce0000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 0, 0, 0x444cc000u },
			{ 0, 1, 0, 0x42ce0000u },
		},
		.err = NULL,
	},
	{
		.name = "fdual add",
		.ncode = 1,
		.code = {
			{ 0x2080794810040080ull, "fdual.add.rcp r0, r0 [ai=0 asw=5 bi=0 bsw=2 sd=1 smask=1 route=0]" },
		},
		.ninits = 14,
		.inits = {
			{ 6, 0, 0x41300000u },
			{ 6, 1, 0x41500000u },
			{ 6, 2, 0x41880000u },
			{ 6, 3, 0x41980000u },
			{ 6, 4, 0x41b80000u },
			{ 6, 5, 0x41e80000u },
			{ 6, 6, 0x41f80000u },
			{ 6, 7, 0x42140000u },
			{ 6, 8, 0x42240000u },
			{ 6, 9, 0x422c0000u },
			{ 6, 10, 0x423c0000u },
			{ 6, 11, 0x42540000u },
			{ 0, 0, 0x42ca0000u },
			{ 0, 1, 0x42ce0000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 0, 0, 0x41f00000u },
			{ 0, 1, 0, 0x42ce0000u },
		},
		.err = NULL,
	},
	{
		.name = "fdual mul1",
		.ncode = 1,
		.code = {
			{ 0x2080794810080080ull, "fdual.mul1.rcp r0, r0 [ai=0 asw=5 bi=0 bsw=2 sd=1 smask=1 route=0]" },
		},
		.ninits = 14,
		.inits = {
			{ 6, 0, 0x41300000u },
			{ 6, 1, 0x41500000u },
			{ 6, 2, 0x41880000u },
			{ 6, 3, 0x41980000u },
			{ 6, 4, 0x41b80000u },
			{ 6, 5, 0x41e80000u },
			{ 6, 6, 0x41f80000u },
			{ 6, 7, 0x42140000u },
			{ 6, 8, 0x42240000u },
			{ 6, 9, 0x422c0000u },
			{ 6, 10, 0x423c0000u },
			{ 6, 11, 0x42540000u },
			{ 0, 0, 0x42ca0000u },
			{ 0, 1, 0x42ce0000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 0, 0, 0x435d0000u },
			{ 0, 1, 0, 0x42ce0000u },
		},
		.err = NULL,
	},
	{
		.name = "fdual sub",
		.ncode = 1,
		.code = {
			{ 0x20807948100c0080ull, "fdual.sub.rcp r0, r0 [ai=0 asw=5 bi=0 bsw=2 sd=1 smask=1 route=0]" },
		},
		.ninits = 14,
		.inits = {
			{ 6, 0, 0x41300000u },
			{ 6, 1, 0x41500000u },
			{ 6, 2, 0x41880000u },
			{ 6, 3, 0x41980000u },
			{ 6, 4, 0x41b80000u },
			{ 6, 5, 0x41e80000u },
			{ 6, 6, 0x41f80000u },
			{ 6, 7, 0x42140000u },
			{ 6, 8, 0x42240000u },
			{ 6, 9, 0x422c0000u },
			{ 6, 10, 0x423c0000u },
			{ 6, 11, 0x42540000u },
			{ 0, 0, 0x42ca0000u },
			{ 0, 1, 0x42ce0000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 0, 0, 0xc0800000u },
			{ 0, 1, 0, 0x42ce0000u },
		},
		.err = NULL,
	},
	{
		.name = "fdual S = r1",
		.ncode = 1,
		.code = {
			{ 0x20807148100c0081ull, "fdual.mul.rcp r0, r1 [ai=0 asw=5 bi=0 bsw=2 sd=1 smask=1 route=0]" },
		},
		.ninits = 14,
		.inits = {
			{ 6, 0, 0x40000000u },
			{ 6, 1, 0x40400000u },
			{ 6, 2, 0x40a00000u },
			{ 6, 3, 0x40e00000u },
			{ 6, 4, 0x41300000u },
			{ 6, 5, 0x41500000u },
			{ 6, 6, 0x41880000u },
			{ 6, 7, 0x41980000u },
			{ 6, 8, 0x41b80000u },
			{ 6, 9, 0x41e80000u },
			{ 6, 10, 0x41f80000u },
			{ 6, 11, 0x42140000u },
			{ 0, 0, 0x42ca0000u },
			{ 0, 1, 0x42ce0000u },
		},
		.nchecks = 1,
		.checks = {
			{ 3, 1, 0, 0x3c1f1166u },
		},
		.err = NULL,
	},
	{
		.name = "fdual sd = i0",
		.ncode = 1,
		.code = {
			{ 0x20807148000c0080ull, "fdual.mul.rcp r0, r0 [ai=0 asw=5 bi=0 bsw=2 sd=0 smask=1 route=0]" },
		},
		.ninits = 14,
		.inits = {
			{ 6, 0, 0x40000000u },
			{ 6, 1, 0x40400000u },
			{ 6, 2, 0x40a00000u },
			{ 6, 3, 0x40e00000u },
			{ 6, 4, 0x41300000u },
			{ 6, 5, 0x41500000u },
			{ 6, 6, 0x41880000u },
			{ 6, 7, 0x41980000u },
			{ 6, 8, 0x41b80000u },
			{ 6, 9, 0x41e80000u },
			{ 6, 10, 0x41f80000u },
			{ 6, 11, 0x42140000u },
			{ 0, 0, 0x42ca0000u },
			{ 0, 1, 0x42ce0000u },
		},
		.nchecks = 2,
		.checks = {
			{ 3, 0, 0, 0x3c2237c3u },
			{ 3, 1, 0, 0x41300000u },
		},
		.err = NULL,
	},
	{
		.name = "fdual sd = i2",
		.ncode = 1,
		.code = {
			{ 0x20807148200c0080ull, "fdual.mul.rcp r0, r0 [ai=0 asw=5 bi=0 bsw=2 sd=2 smask=1 route=0]" },
		},
		.ninits = 14,
		.inits = {
			{ 6, 0, 0x40000000u },
			{ 6, 1, 0x40400000u },
			{ 6, 2, 0x40a00000u },
			{ 6, 3, 0x40e00000u },
			{ 6, 4, 0x41300000u },
			{ 6, 5, 0x41500000u },
			{ 6, 6, 0x41880000u },
			{ 6, 7, 0x41980000u },
			{ 6, 8, 0x41b80000u },
			{ 6, 9, 0x41e80000u },
			{ 6, 10, 0x41f80000u },
			{ 6, 11, 0x42140000u },
			{ 0, 0, 0x42ca0000u },
			{ 0, 1, 0x42ce0000u },
		},
		.nchecks = 2,
		.checks = {
			{ 3, 2, 0, 0x3c2237c3u },
			{ 3, 1, 0, 0x41300000u },
		},
		.err = NULL,
	},
	{
		.name = "fdual smask xyz",
		.ncode = 1,
		.code = {
			{ 0x20807148100c0380ull, "fdual.mul.rcp r0, r0 [ai=0 asw=5 bi=0 bsw=2 sd=1 smask=7 route=0]" },
		},
		.ninits = 14,
		.inits = {
			{ 6, 0, 0x40000000u },
			{ 6, 1, 0x40400000u },
			{ 6, 2, 0x40a00000u },
			{ 6, 3, 0x40e00000u },
			{ 6, 4, 0x41300000u },
			{ 6, 5, 0x41500000u },
			{ 6, 6, 0x41880000u },
			{ 6, 7, 0x41980000u },
			{ 6, 8, 0x41b80000u },
			{ 6, 9, 0x41e80000u },
			{ 6, 10, 0x41f80000u },
			{ 6, 11, 0x42140000u },
			{ 0, 0, 0x42ca0000u },
			{ 0, 1, 0x42ce0000u },
		},
		.nchecks = 4,
		.checks = {
			{ 3, 1, 0, 0x3c2237c3u },
			{ 3, 1, 1, 0x3c2237c3u },
			{ 3, 1, 2, 0x3c2237c3u },
			{ 3, 1, 3, 0x41980000u },
		},
		.err = NULL,
	},
	{
		.name = "fdual ai = 1",
		.ncode = 1,
		.code = {
			{ 0x20807148100c0480ull, "fdual.mul.rcp r0, r0 [ai=1 asw=5 bi=0 bsw=2 sd=1 smask=1 route=0]" },
		},
		.ninits = 14,
		.inits = {
			{ 6, 0, 0x40000000u },
			{ 6, 1, 0x40400000u },
			{ 6, 2, 0x40a00000u },
			{ 6, 3, 0x40e00000u },
			{ 6, 4, 0x41300000u },
			{ 6, 5, 0x41500000u },
			{ 6, 6, 0x41880000u },
			{ 6, 7, 0x41980000u },
			{ 6, 8, 0x41b80000u },
			{ 6, 9, 0x41e80000u },
			{ 6, 10, 0x41f80000u },
			{ 6, 11, 0x42140000u },
			{ 0, 0, 0x42ca0000u },
			{ 0, 1, 0x42ce0000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 0, 0, 0x42820000u },
			{ 0, 1, 0, 0x42aa0000u },
		},
		.err = NULL,
	},
	{
		.name = "fdual bi = 1",
		.ncode = 1,
		.code = {
			{ 0x20807148100c1080ull, "fdual.mul.rcp r0, r0 [ai=0 asw=5 bi=1 bsw=2 sd=1 smask=1 route=0]" },
		},
		.ninits = 14,
		.inits = {
			{ 6, 0, 0x40000000u },
			{ 6, 1, 0x40400000u },
			{ 6, 2, 0x40a00000u },
			{ 6, 3, 0x40e00000u },
			{ 6, 4, 0x41300000u },
			{ 6, 5, 0x41500000u },
			{ 6, 6, 0x41880000u },
			{ 6, 7, 0x41980000u },
			{ 6, 8, 0x41b80000u },
			{ 6, 9, 0x41e80000u },
			{ 6, 10, 0x41f80000u },
			{ 6, 11, 0x42140000u },
			{ 0, 0, 0x42ca0000u },
			{ 0, 1, 0x42ce0000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 0, 0, 0x424c0000u },
			{ 0, 1, 0, 0x42aa0000u },
		},
		.err = NULL,
	},
	{
		.name = "fdual asw 4",
		.ncode = 1,
		.code = {
			{ 0x20807108100c0080ull, "fdual.mul.rcp r0, r0 [ai=0 asw=4 bi=0 bsw=2 sd=1 smask=1 route=0]" },
		},
		.ninits = 14,
		.inits = {
			{ 6, 0, 0x40000000u },
			{ 6, 1, 0x40400000u },
			{ 6, 2, 0x40a00000u },
			{ 6, 3, 0x40e00000u },
			{ 6, 4, 0x41300000u },
			{ 6, 5, 0x41500000u },
			{ 6, 6, 0x41880000u },
			{ 6, 7, 0x41980000u },
			{ 6, 8, 0x41b80000u },
			{ 6, 9, 0x41e80000u },
			{ 6, 10, 0x41f80000u },
			{ 6, 11, 0x42140000u },
			{ 0, 0, 0x42ca0000u },
			{ 0, 1, 0x42ce0000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 0, 0, 0x41200000u },
			{ 0, 1, 0, 0x41700000u },
		},
		.err = NULL,
	},
	{
		.name = "fdual asw 1",
		.ncode = 1,
		.code = {
			{ 0x20807048100c0080ull, "fdual.mul.rcp r0, r0 [ai=0 asw=1 bi=0 bsw=2 sd=1 smask=1 route=0]" },
		},
		.ninits = 14,
		.inits = {
			{ 6, 0, 0x40000000u },
			{ 6, 1, 0x40400000u },
			{ 6, 2, 0x40a00000u },
			{ 6, 3, 0x40e00000u },
			{ 6, 4, 0x41300000u },
			{ 6, 5, 0x41500000u },
			{ 6, 6, 0x41880000u },
			{ 6, 7, 0x41980000u },
			{ 6, 8, 0x41b80000u },
			{ 6, 9, 0x41e80000u },
			{ 6, 10, 0x41f80000u },
			{ 6, 11, 0x42140000u },
			{ 0, 0, 0x42ca0000u },
			{ 0, 1, 0x42ce0000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 0, 0, 0x41700000u },
			{ 0, 1, 0, 0x41700000u },
		},
		.err = NULL,
	},
	{
		.name = "fdual bsw 3",
		.ncode = 1,
		.code = {
			{ 0x2080714c100c0080ull, "fdual.mul.rcp r0, r0 [ai=0 asw=5 bi=0 bsw=3 sd=1 smask=1 route=0]" },
		},
		.ninits = 14,
		.inits = {
			{ 6, 0, 0x40000000u },
			{ 6, 1, 0x40400000u },
			{ 6, 2, 0x40a00000u },
			{ 6, 3, 0x40e00000u },
			{ 6, 4, 0x41300000u },
			{ 6, 5, 0x41500000u },
			{ 6, 6, 0x41880000u },
			{ 6, 7, 0x41980000u },
			{ 6, 8, 0x41b80000u },
			{ 6, 9, 0x41e80000u },
			{ 6, 10, 0x41f80000u },
			{ 6, 11, 0x42140000u },
			{ 0, 0, 0x42ca0000u },
			{ 0, 1, 0x42ce0000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 0, 0, 0x41a80000u },
			{ 0, 1, 0, 0x420c0000u },
		},
		.err = NULL,
	},
	{
		.name = "fdual bsw 0",
		.ncode = 1,
		.code = {
			{ 0x20807140100c0080ull, "fdual.mul.rcp r0, r0 [ai=0 asw=5 bi=0 bsw=0 sd=1 smask=1 route=0]" },
		},
		.ninits = 14,
		.inits = {
			{ 6, 0, 0x40000000u },
			{ 6, 1, 0x40400000u },
			{ 6, 2, 0x40a00000u },
			{ 6, 3, 0x40e00000u },
			{ 6, 4, 0x41300000u },
			{ 6, 5, 0x41500000u },
			{ 6, 6, 0x41880000u },
			{ 6, 7, 0x41980000u },
			{ 6, 8, 0x41b80000u },
			{ 6, 9, 0x41e80000u },
			{ 6, 10, 0x41f80000u },
			{ 6, 11, 0x42140000u },
			{ 0, 0, 0x42ca0000u },
			{ 0, 1, 0x42ce0000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 0, 0, 0x40c00000u },
			{ 0, 1, 0, 0x41200000u },
		},
		.err = NULL,
	},
	{
		.name = "fdual bsw 10",
		.ncode = 1,
		.code = {
			{ 0x20807168100c0080ull, "fdual.mul.rcp r0, r0 [ai=0 asw=5 bi=0 bsw=10 sd=1 smask=1 route=0]" },
		},
		.ninits = 14,
		.inits = {
			{ 6, 0, 0x40000000u },
			{ 6, 1, 0x40400000u },
			{ 6, 2, 0x40a00000u },
			{ 6, 3, 0x40e00000u },
			{ 6, 4, 0x41300000u },
			{ 6, 5, 0x41500000u },
			{ 6, 6, 0x41880000u },
			{ 6, 7, 0x41980000u },
			{ 6, 8, 0x41b80000u },
			{ 6, 9, 0x41e80000u },
			{ 6, 10, 0x41f80000u },
			{ 6, 11, 0x42140000u },
			{ 0, 0, 0x42ca0000u },
			{ 0, 1, 0x42ce0000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 0, 0, 0x41700000u },
			{ 0, 1, 0, 0x41200000u },
		},
		.err = NULL,
	},
	{
		.name = "fdual route 1",
		.ncode = 1,
		.code = {
			{ 0x20807148100d0080ull, "fdual.mul.rcp r0, r0 [ai=0 asw=5 bi=0 bsw=2 sd=1 smask=1 route=1]" },
		},
		.ninits = 14,
		.inits = {
			{ 6, 0, 0x40000000u },
			{ 6, 1, 0x40400000u },
			{ 6, 2, 0x40a00000u },
			{ 6, 3, 0x40e00000u },
			{ 6, 4, 0x41300000u },
			{ 6, 5, 0x41500000u },
			{ 6, 6, 0x41880000u },
			{ 6, 7, 0x41980000u },
			{ 6, 8, 0x41b80000u },
			{ 6, 9, 0x41e80000u },
			{ 6, 10, 0x41f80000u },
			{ 6, 11, 0x42140000u },
			{ 0, 0, 0x42ca0000u },
			{ 0, 1, 0x42ce0000u },
		},
		.nchecks = 3,
		.checks = {
			{ 0, 0, 0, 0x43fc8000u },
			{ 0, 1, 0, 0x43fc8000u },
			{ 3, 1, 0, 0x3eaaaaabu },
		},
		.err = NULL,
	},
	{
		.name = "fdual route 2",
		.ncode = 1,
		.code = {
			{ 0x20807148100e0080ull, "fdual.mul.rcp r0, r0 [ai=0 asw=5 bi=0 bsw=2 sd=1 smask=1 route=2]" },
		},
		.ninits = 14,
		.inits = {
			{ 6, 0, 0x40000000u },
			{ 6, 1, 0x40400000u },
			{ 6, 2, 0x40a00000u },
			{ 6, 3, 0x40e00000u },
			{ 6, 4, 0x41300000u },
			{ 6, 5, 0x41500000u },
			{ 6, 6, 0x41880000u },
			{ 6, 7, 0x41980000u },
			{ 6, 8, 0x41b80000u },
			{ 6, 9, 0x41e80000u },
			{ 6, 10, 0x41f80000u },
			{ 6, 11, 0x42140000u },
			{ 0, 0, 0x42ca0000u },
			{ 0, 1, 0x42ce0000u },
		},
		.nchecks = 3,
		.checks = {
			{ 0, 0, 0, 0x43978000u },
			{ 0, 1, 0, 0x43fc8000u },
			{ 3, 1, 0, 0x3e4ccccdu },
		},
		.err = NULL,
	},
	{
		.name = "fdual route 3",
		.ncode = 1,
		.code = {
			{ 0x20807148100f0080ull, "fdual.mul.rcp r0, r0 [ai=0 asw=5 bi=0 bsw=2 sd=1 smask=1 route=3]" },
		},
		.ninits = 14,
		.inits = {
			{ 6, 0, 0x41300000u },
			{ 6, 1, 0x41500000u },
			{ 6, 2, 0x41880000u },
			{ 6, 3, 0x41980000u },
			{ 6, 4, 0x41b80000u },
			{ 6, 5, 0x41e80000u },
			{ 6, 6, 0x41f80000u },
			{ 6, 7, 0x42140000u },
			{ 6, 8, 0x42240000u },
			{ 6, 9, 0x422c0000u },
			{ 6, 10, 0x423c0000u },
			{ 6, 11, 0x42540000u },
			{ 0, 0, 0x42ca0000u },
			{ 0, 1, 0x42ce0000u },
		},
		.nchecks = 3,
		.checks = {
			{ 0, 0, 0, 0x44d6a000u },
			{ 0, 1, 0, 0x44d6a000u },
			{ 3, 1, 0, 0x3cc7ce0cu },
		},
		.err = NULL,
	},
	{
		.name = "fdual sneg",
		.ncode = 1,
		.code = {
			{ 0x2080f148100c0080ull, "fdual.mul.rcp r0, -r0 [ai=0 asw=5 bi=0 bsw=2 sd=1 smask=1 route=0]" },
		},
		.ninits = 14,
		.inits = {
			{ 6, 0, 0x40000000u },
			{ 6, 1, 0x40400000u },
			{ 6, 2, 0x40a00000u },
			{ 6, 3, 0x40e00000u },
			{ 6, 4, 0x41300000u },
			{ 6, 5, 0x41500000u },
			{ 6, 6, 0x41880000u },
			{ 6, 7, 0x41980000u },
			{ 6, 8, 0x41b80000u },
			{ 6, 9, 0x41e80000u },
			{ 6, 10, 0x41f80000u },
			{ 6, 11, 0x42140000u },
			{ 0, 0, 0x42ca0000u },
			{ 0, 1, 0x42ce0000u },
		},
		.nchecks = 1,
		.checks = {
			{ 3, 1, 0, 0xbc2237c3u },
		},
		.err = NULL,
	},
	{
		.name = "fdual neg",
		.ncode = 1,
		.code = {
			{ 0x24807148100c0080ull, "fdual.mul.rcp r0, r0 [ai=0 asw=5 bi=0 bsw=2 sd=1 smask=1 route=0 neg]" },
		},
		.ninits = 14,
		.inits = {
			{ 6, 0, 0x40000000u },
			{ 6, 1, 0x40400000u },
			{ 6, 2, 0x40a00000u },
			{ 6, 3, 0x40e00000u },
			{ 6, 4, 0x41300000u },
			{ 6, 5, 0x41500000u },
			{ 6, 6, 0x41880000u },
			{ 6, 7, 0x41980000u },
			{ 6, 8, 0x41b80000u },
			{ 6, 9, 0x41e80000u },
			{ 6, 10, 0x41f80000u },
			{ 6, 11, 0x42140000u },
			{ 0, 0, 0x42ca0000u },
			{ 0, 1, 0x42ce0000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 0, 0, 0xc1700000u },
			{ 0, 1, 0, 0xc1c80000u },
		},
		.err = NULL,
	},
	{
		.name = "fdual mul.add (guess)",
		.ncode = 1,
		.code = {
			{ 0x20804148100c0080ull, "fdual.mul.add r0, r0 [ai=0 asw=5 bi=0 bsw=2 sd=1 smask=1 route=0]" },
		},
		.ninits = 14,
		.inits = {
			{ 6, 0, 0x41300000u },
			{ 6, 1, 0x41500000u },
			{ 6, 2, 0x41880000u },
			{ 6, 3, 0x41980000u },
			{ 6, 4, 0x41b80000u },
			{ 6, 5, 0x41e80000u },
			{ 6, 6, 0x41f80000u },
			{ 6, 7, 0x42140000u },
			{ 6, 8, 0x42240000u },
			{ 6, 9, 0x422c0000u },
			{ 6, 10, 0x423c0000u },
			{ 6, 11, 0x42540000u },
			{ 0, 0, 0x42ca0000u },
			{ 0, 1, 0x42ce0000u },
		},
		.nchecks = 3,
		.checks = {
			{ 3, 1, 0, 0x42ec0000u },
			{ 0, 0, 0, 0x430f0000u },
			{ 0, 1, 0, 0x435d0000u },
		},
		.err = NULL,
		.guess = "SGXEMU_GUESS_FDUAL",
	},
	{
		.name = "fdual mul.mul (guess)",
		.ncode = 1,
		.code = {
			{ 0x20803148100c0080ull, "fdual.mul.mul r0, r0 [ai=0 asw=5 bi=0 bsw=2 sd=1 smask=1 route=0]" },
		},
		.ninits = 14,
		.inits = {
			{ 6, 0, 0x41300000u },
			{ 6, 1, 0x41500000u },
			{ 6, 2, 0x41880000u },
			{ 6, 3, 0x41980000u },
			{ 6, 4, 0x41b80000u },
			{ 6, 5, 0x41e80000u },
			{ 6, 6, 0x41f80000u },
			{ 6, 7, 0x42140000u },
			{ 6, 8, 0x42240000u },
			{ 6, 9, 0x422c0000u },
			{ 6, 10, 0x423c0000u },
			{ 6, 11, 0x42540000u },
			{ 0, 0, 0x42ca0000u },
			{ 0, 1, 0x42ce0000u },
		},
		.nchecks = 3,
		.checks = {
			{ 3, 1, 0, 0x44d6a000u },
			{ 0, 0, 0, 0x44d6a000u },
			{ 0, 1, 0, 0x44d6a000u },
		},
		.err = NULL,
		.guess = "SGXEMU_GUESS_FDUAL",
	},
	{
		.name = "fdual mul.mad (guess)",
		.ncode = 1,
		.code = {
			{ 0x20800148100c0080ull, "fdual.mul.mad r0, r0 [ai=0 asw=5 bi=0 bsw=2 sd=1 smask=1 route=0]" },
		},
		.ninits = 14,
		.inits = {
			{ 6, 0, 0x40e00000u },
			{ 6, 1, 0x41500000u },
			{ 6, 2, 0x41880000u },
			{ 6, 3, 0x41980000u },
			{ 6, 4, 0x41b80000u },
			{ 6, 5, 0x41e80000u },
			{ 6, 6, 0x41f80000u },
			{ 6, 7, 0x42140000u },
			{ 6, 8, 0x422c0000u },
			{ 6, 9, 0x42240000u },
			{ 6, 10, 0x423c0000u },
			{ 6, 11, 0x42540000u },
			{ 0, 0, 0x42ca0000u },
			{ 0, 1, 0x42ce0000u },
		},
		.nchecks = 3,
		.checks = {
			{ 3, 1, 0, 0x44d78000u },
			{ 0, 0, 0, 0x44d6a000u },
			{ 0, 1, 0, 0x44d6a000u },
		},
		.err = NULL,
		.guess = "SGXEMU_GUESS_FDUAL",
	},
	{
		.name = "fdual pair r4",
		.ncode = 1,
		.code = {
			{ 0x20807148104c0080ull, "fdual.mul.rcp r4, r0 [ai=0 asw=5 bi=0 bsw=2 sd=1 smask=1 route=0]" },
		},
		.ninits = 14,
		.inits = {
			{ 6, 0, 0x40000000u },
			{ 6, 1, 0x40400000u },
			{ 6, 2, 0x40a00000u },
			{ 6, 3, 0x40e00000u },
			{ 6, 4, 0x41300000u },
			{ 6, 5, 0x41500000u },
			{ 6, 6, 0x41880000u },
			{ 6, 7, 0x41980000u },
			{ 6, 8, 0x41b80000u },
			{ 6, 9, 0x41e80000u },
			{ 6, 10, 0x41f80000u },
			{ 6, 11, 0x42140000u },
			{ 0, 0, 0x42ca0000u },
			{ 0, 1, 0x42ce0000u },
		},
		.nchecks = 2,
		.checks = {
			{ 0, 4, 0, 0x41700000u },
			{ 0, 5, 0, 0x41c80000u },
		},
		.err = NULL,
	},
	{
		.name = "fdual reads before it writes",
		.ncode = 1,
		.code = {
			{ 0x20807148000c0100ull, "fdual.mul.rcp r0, r0 [ai=0 asw=5 bi=0 bsw=2 sd=0 smask=2 route=0]" },
		},
		.ninits = 14,
		.inits = {
			{ 6, 0, 0x41300000u },
			{ 6, 1, 0x41500000u },
			{ 6, 2, 0x41880000u },
			{ 6, 3, 0x41980000u },
			{ 6, 4, 0x41b80000u },
			{ 6, 5, 0x41e80000u },
			{ 6, 6, 0x41f80000u },
			{ 6, 7, 0x42140000u },
			{ 6, 8, 0x42240000u },
			{ 6, 9, 0x422c0000u },
			{ 6, 10, 0x423c0000u },
			{ 6, 11, 0x42540000u },
			{ 0, 0, 0x42ca0000u },
			{ 0, 1, 0x42ce0000u },
		},
		.nchecks = 3,
		.checks = {
			{ 0, 0, 0, 0x435d0000u },
			{ 0, 1, 0, 0x43908000u },
			{ 3, 0, 1, 0x3c2237c3u },
		},
		.err = NULL,
	},
	{
		.name = "fdual reads before it writes, mad",
		.ncode = 1,
		.code = {
			{ 0x2080794800000100ull, "fdual.mad.rcp r0, r0 [ai=0 asw=5 bi=0 bsw=2 sd=0 smask=2 route=0]" },
		},
		.ninits = 14,
		.inits = {
			{ 6, 0, 0x41300000u },
			{ 6, 1, 0x41500000u },
			{ 6, 2, 0x41880000u },
			{ 6, 3, 0x41980000u },
			{ 6, 4, 0x41b80000u },
			{ 6, 5, 0x41e80000u },
			{ 6, 6, 0x41f80000u },
			{ 6, 7, 0x42140000u },
			{ 6, 8, 0x42240000u },
			{ 6, 9, 0x422c0000u },
			{ 6, 10, 0x423c0000u },
			{ 6, 11, 0x42540000u },
			{ 0, 0, 0x42ca0000u },
			{ 0, 1, 0x42ce0000u },
		},
		.nchecks = 3,
		.checks = {
			{ 0, 0, 0, 0x43830000u },
			{ 0, 1, 0, 0x42ce0000u },
			{ 3, 0, 1, 0x3c2237c3u },
		},
		.err = NULL,
	},
	{
		.name = "fdual smask 0 writes nothing",
		.ncode = 1,
		.code = {
			{ 0x20807148100c0000ull, "fdual.mul.rcp r0, r0 [ai=0 asw=5 bi=0 bsw=2 sd=1 smask=0 route=0]" },
		},
		.ninits = 14,
		.inits = {
			{ 6, 0, 0x40000000u },
			{ 6, 1, 0x40400000u },
			{ 6, 2, 0x40a00000u },
			{ 6, 3, 0x40e00000u },
			{ 6, 4, 0x41300000u },
			{ 6, 5, 0x41500000u },
			{ 6, 6, 0x41880000u },
			{ 6, 7, 0x41980000u },
			{ 6, 8, 0x41b80000u },
			{ 6, 9, 0x41e80000u },
			{ 6, 10, 0x41f80000u },
			{ 6, 11, 0x42140000u },
			{ 0, 0, 0x42ca0000u },
			{ 0, 1, 0x42ce0000u },
		},
		.nchecks = 3,
		.checks = {
			{ 0, 0, 0, 0x42ca0000u },
			{ 0, 1, 0, 0x42ce0000u },
			{ 3, 1, 0, 0x41300000u },
		},
		.err = NULL,
	},
	{
		.name = "fdual mul.add needs the guess",
		.ncode = 1,
		.code = {
			{ 0x20804148100c0080ull, "fdual.mul.add r0, r0 [ai=0 asw=5 bi=0 bsw=2 sd=1 smask=1 route=0]" },
		},
		.ninits = 14,
		.inits = {
			{ 6, 0, 0x41300000u },
			{ 6, 1, 0x41500000u },
			{ 6, 2, 0x41880000u },
			{ 6, 3, 0x41980000u },
			{ 6, 4, 0x41b80000u },
			{ 6, 5, 0x41e80000u },
			{ 6, 6, 0x41f80000u },
			{ 6, 7, 0x42140000u },
			{ 6, 8, 0x42240000u },
			{ 6, 9, 0x422c0000u },
			{ 6, 10, 0x423c0000u },
			{ 6, 11, 0x42540000u },
			{ 0, 0, 0x42ca0000u },
			{ 0, 1, 0x42ce0000u },
		},
		.nchecks = 0,
		.err = "secondary op 4 is probable",
	},
	{
		.name = "fdual h9 open",
		.ncode = 1,
		.code = {
			{ 0x20807348100c0080ull, "fdual.mul.rcp r0, r0 [ai=0 asw=5 bi=0 bsw=2 sd=1 smask=1 route=0 h9=1]" },
		},
		.ninits = 14,
		.inits = {
			{ 6, 0, 0x40000000u },
			{ 6, 1, 0x40400000u },
			{ 6, 2, 0x40a00000u },
			{ 6, 3, 0x40e00000u },
			{ 6, 4, 0x41300000u },
			{ 6, 5, 0x41500000u },
			{ 6, 6, 0x41880000u },
			{ 6, 7, 0x41980000u },
			{ 6, 8, 0x41b80000u },
			{ 6, 9, 0x41e80000u },
			{ 6, 10, 0x41f80000u },
			{ 6, 11, 0x42140000u },
			{ 0, 0, 0x42ca0000u },
			{ 0, 1, 0x42ce0000u },
		},
		.nchecks = 0,
		.err = "open bits set",
	},
	{
		.name = "fdual h24 fails",
		.ncode = 1,
		.code = {
			{ 0x21807148100c0080ull, "fdual.mul.rcp r0, r0 [ai=0 asw=5 bi=0 bsw=2 sd=1 smask=1 route=0 h24_25=1]" },
		},
		.ninits = 14,
		.inits = {
			{ 6, 0, 0x40000000u },
			{ 6, 1, 0x40400000u },
			{ 6, 2, 0x40a00000u },
			{ 6, 3, 0x40e00000u },
			{ 6, 4, 0x41300000u },
			{ 6, 5, 0x41500000u },
			{ 6, 6, 0x41880000u },
			{ 6, 7, 0x41980000u },
			{ 6, 8, 0x41b80000u },
			{ 6, 9, 0x41e80000u },
			{ 6, 10, 0x41f80000u },
			{ 6, 11, 0x42140000u },
			{ 0, 0, 0x42ca0000u },
			{ 0, 1, 0x42ce0000u },
		},
		.nchecks = 0,
		.err = "h24-25 = 1",
	},
	{
		.name = "fdual h24 skips (guess)",
		.ncode = 1,
		.code = {
			{ 0x21807148100c0080ull, "fdual.mul.rcp r0, r0 [ai=0 asw=5 bi=0 bsw=2 sd=1 smask=1 route=0 h24_25=1]" },
		},
		.ninits = 14,
		.inits = {
			{ 6, 0, 0x40000000u },
			{ 6, 1, 0x40400000u },
			{ 6, 2, 0x40a00000u },
			{ 6, 3, 0x40e00000u },
			{ 6, 4, 0x41300000u },
			{ 6, 5, 0x41500000u },
			{ 6, 6, 0x41880000u },
			{ 6, 7, 0x41980000u },
			{ 6, 8, 0x41b80000u },
			{ 6, 9, 0x41e80000u },
			{ 6, 10, 0x41f80000u },
			{ 6, 11, 0x42140000u },
			{ 0, 0, 0x42ca0000u },
			{ 0, 1, 0x42ce0000u },
		},
		.nchecks = 3,
		.checks = {
			{ 0, 0, 0, 0x42ca0000u },
			{ 0, 1, 0, 0x42ce0000u },
			{ 3, 1, 0, 0x41300000u },
		},
		.err = NULL,
		.guess = "SGXEMU_GUESS_FDUAL_H24",
	},
	{
		.name = "fdual h22 form fails",
		.ncode = 1,
		.code = {
			{ 0x20c07148100c0080ull, "unknown 0x100c0080, 0x20c07148" },
		},
		.ninits = 14,
		.inits = {
			{ 6, 0, 0x40000000u },
			{ 6, 1, 0x40400000u },
			{ 6, 2, 0x40a00000u },
			{ 6, 3, 0x40e00000u },
			{ 6, 4, 0x41300000u },
			{ 6, 5, 0x41500000u },
			{ 6, 6, 0x41880000u },
			{ 6, 7, 0x41980000u },
			{ 6, 8, 0x41b80000u },
			{ 6, 9, 0x41e80000u },
			{ 6, 10, 0x41f80000u },
			{ 6, 11, 0x42140000u },
			{ 0, 0, 0x42ca0000u },
			{ 0, 1, 0x42ce0000u },
		},
		.nchecks = 0,
		.err = "h22 set",
	},
	{
		.name = "fdual h22 form writes 0 (guess)",
		.ncode = 1,
		.code = {
			{ 0x20c07148100c0080ull, "unknown 0x100c0080, 0x20c07148" },
		},
		.ninits = 14,
		.inits = {
			{ 6, 0, 0x40000000u },
			{ 6, 1, 0x40400000u },
			{ 6, 2, 0x40a00000u },
			{ 6, 3, 0x40e00000u },
			{ 6, 4, 0x41300000u },
			{ 6, 5, 0x41500000u },
			{ 6, 6, 0x41880000u },
			{ 6, 7, 0x41980000u },
			{ 6, 8, 0x41b80000u },
			{ 6, 9, 0x41e80000u },
			{ 6, 10, 0x41f80000u },
			{ 6, 11, 0x42140000u },
			{ 0, 0, 0x42ca0000u },
			{ 0, 1, 0x42ce0000u },
		},
		.nchecks = 3,
		.checks = {
			{ 0, 0, 0, 0x00000000u },
			{ 0, 1, 0, 0x00000000u },
			{ 3, 1, 0, 0x00000000u },
		},
		.err = NULL,
		.guess = "SGXEMU_GUESS_FDUAL_H22",
	},

};

static void run_cases(void)
{
	for (unsigned int i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		const struct fcase *c = &cases[i];
		struct sgxemu *e = calloc(1, sizeof(*e));
		struct sgxemu_task *t = calloc(1, sizeof(*t));
		char buf[1024];
		int ret = SGXEMU_FLOAT_RAN;

		if (!e || !t) {
			printf("out of memory\n");
			exit(1);
		}
		for (unsigned int j = 0; j < c->ninits; j++) {
			const struct finit *in = &c->inits[j];

			switch (in->kind) {
			case 0: t->r[in->reg] = in->val; break;
			case 1: t->o[in->reg] = in->val; break;
			case 2: t->pa[in->reg] = in->val; break;
			case 4: t->p[in->reg] = in->val != 0; break;
			case 5: e->sa[0][in->reg] = in->val; break;
			case 6:
				t->iv[in->reg / SGXEMU_USSE_IREG_LANES][in->reg % SGXEMU_USSE_IREG_LANES] =
					in->val;
				break;
			}
		}
		if (c->guess)
			setenv(c->guess, "1", 1);
		for (unsigned int j = 0; j < c->ncode; j++) {
			const struct fword *w = &c->code[j];
			int n;

			n = sgxemu_usse2_float_format((uint32_t)w->w,
						    (uint32_t)(w->w >> TEST_WORD_LOW_BITS),
						    buf, sizeof(buf));
			CHECK(n >= 0 && strcmp(buf, w->text) == 0,
			      "%s word %u: format '%s', want '%s'", c->name, j, buf, w->text);
			ret = sgxemu_usse2_float_exec(e, t, w->w);
			if (c->err) {
				if (ret == SGXEMU_FLOAT_FAILED)
					break;
			} else {
				int want = (c->ends && j + 1 == c->ncode) ? SGXEMU_FLOAT_ENDED :
									    SGXEMU_FLOAT_RAN;

				CHECK(ret == want, "%s word %u: returned %d, want %d (%s)", c->name, j, ret,
				      want, e->err);
			}
		}
		if (c->guess)
			unsetenv(c->guess);
		if (c->err) {
			CHECK(ret == SGXEMU_FLOAT_FAILED, "%s: returned %d, want failed", c->name, ret);
			CHECK(strstr(e->err, c->err) != NULL, "%s: error '%s', want '%s'",
			      c->name, e->err, c->err);
		} else {
			for (unsigned int j = 0; j < c->nchecks; j++) {
				const struct fcheck *ck = &c->checks[j];
				uint32_t got = 0;

				switch (ck->kind) {
				case 0: got = t->r[ck->reg]; break;
				case 1: got = t->o[ck->reg]; break;
				case 2: got = t->pa[ck->reg]; break;
				case 3: got = t->iv[ck->reg][ck->lane]; break;
				}
				CHECK_EQ(got, ck->want, c->name);
			}
		}
		free(e);
		free(t);
	}
}

/*
 * SGXEMU_TIME_SA's table: each measured fma and falu form's sa operand cost, in hundredths of
 * a word, as sgxemu_usse2_time_flags() gives it (the words from sgx2-asm)
 */
static void test_sa_cost(void)
{
	static const struct { uint32_t lo, hi, want; const char *text; } w[] = {
		{ 0xf100028bu, 0x00a00180u, 22, "fma r8, r0, b3_20.x, b3_22.x" },
		{ 0xc1000282u, 0x00a00180u, 6, "fma r8, r0, b3_20.x, r4.x" },
		{ 0x3100004au, 0x00a00180u, 17, "fma r8, r0, r2.x, b3_20.x" },
		{ 0xf100028bu, 0x00a00184u, 13, "fma r8, pa0, b3_20.x, b3_22.x" },
		{ 0xc1000282u, 0x00a00184u, 7, "fma r8, pa0, b3_20.x, r4.x" },
		{ 0x3100004au, 0x00a00184u, 29, "fma r8, pa0, r2.x, b3_20.x" },
		{ 0xc1000280u, 0x08a44184u, 22, "fmul r8, r0, b3_20.x" },
		{ 0xe1000280u, 0x08a44184u, 13, "fmul r8, pa0, b3_20.x" },
		{ 0xe0406240u, 0x08a44186u, 22, "fmax pa2, pa0, b3_18.x" },
		{ 0x01000042u, 0x00a00180u, 0, "fma r8, r0, r2.x, r4.x" },
		{ 0x31000000u, 0x08a44184u, 0, "fmul r8, b3_0, r0.x (an sa A: not measured)" },
	};

	for (unsigned int i = 0; i < sizeof(w) / sizeof(w[0]); i++) {
		uint32_t f = sgxemu_usse2_time_flags((uint64_t)w[i].hi << 32 | w[i].lo);

		CHECK_EQ((f >> SGXEMU_TIME_WORD_SA_COST_SHIFT) & SGXEMU_TIME_WORD_SA_COST_BITS, w[i].want,
			 w[i].text);
	}
}

int main(void)
{
	run_cases();
	test_sa_cost();
	printf("%d checks, %d failed\n", checks, failures);
	return failures ? 1 : 0;
}
