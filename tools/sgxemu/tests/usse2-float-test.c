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

/* kind: 0 r, 1 o, 2 pa, 4 a predicate, 5 core 0's sa */
struct finit { unsigned char kind, reg; uint32_t val; };
struct fcheck { unsigned char kind, reg, lane; uint32_t want; };
struct fword { uint64_t w; const char *text; };
struct fcase {
	const char *name;
	unsigned int ncode;
	struct fword code[4];
	unsigned int ninits;
	struct finit inits[6];
	unsigned int nchecks;
	struct fcheck checks[6];
	const char *err;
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
		.name = "falu fop7",
		.ncode = 1,
		.code = {
			{ 0x08a4418400847040ull, "fop7 r4, r0, r2" },
		},
		.ninits = 0,
		.nchecks = 0,
		.err = "fop7",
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
			{ 0x3880152183000000ull, "move" },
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
			{ 0x3880152183080000ull, "move [slot=1]" },
		},
		.ninits = 2,
		.inits = { { 2, 0, 0x0a0a0000u }, { 2, 3, 0x0a0a0003u } },
		.nchecks = 3,
		.checks = {
			{ 1, 4, 0, 0x0a0a0000u }, { 1, 7, 0, 0x0a0a0003u }, { 1, 0, 0, 0u },
		},
	},
	{
		/* a varying's move (h13 set): what it reads is still open */
		.name = "move 0x07 not modeled",
		.ncode = 1,
		.code = {
			{ 0x3880352183000000ull, "move [h12_13=3]" },
		},
		.ninits = 0,
		.nchecks = 0,
		.err = "move:",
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
			}
		}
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
				CHECK(ret == SGXEMU_FLOAT_RAN, "%s word %u: returned %d, want ran (%s)",
				      c->name, j, ret, e->err);
			}
		}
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

int main(void)
{
	run_cases();
	printf("%d checks, %d failed\n", checks, failures);
	return failures ? 1 : 0;
}
