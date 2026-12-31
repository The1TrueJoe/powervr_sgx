// SPDX-License-Identifier: MIT
/* Copyright © 2026 Andrew Haines */

/*
 * libsgxemu's lowp-class and testmask tests: the words are sgx2-asm's, the
 * expected byte results are worked by hand from docs/ISA.md "sop2",
 * "sopwm", "sop3 family", "ima8 / fpma" and "Fields shared by hw 10-19",
 * and the testmask execution follows tools/usc/usse_sim.py's test/testmask
 * handling (docs/ISA.md "hw 09 test, hw 0f testmask").
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/sgxemu_int.h"
#include "testmem.h"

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

/* ---- word builders (sgx2.xml's word-bit positions) ----------------------- */

static uint64_t putf(uint64_t w, unsigned int v, unsigned int lo, unsigned int hi)
{
	unsigned int width = hi - lo + 1;
	uint64_t mask = (1ull << width) - 1;

	return w | ((uint64_t)(v & mask) << lo);
}

/* #dst: DN l21-27, DB h0-1 (bits 32-33), DE h19 (bit 51) */
static uint64_t put_dst(uint64_t w, unsigned int bank, unsigned int num)
{
	w = putf(w, num, 21, 27);
	w = putf(w, bank & 3, 32, 33);
	w = putf(w, (bank >> 2) & 1, 51, 51);
	return w;
}

/* #src1: S1N l7-13, S1B l30-31, S1E h17 (bit 49) */
static uint64_t put_s1(uint64_t w, unsigned int bank, unsigned int num)
{
	w = putf(w, num, 7, 13);
	w = putf(w, bank & 3, 30, 31);
	return w;
}

/* #src2: S2N l0-6, S2B l28-29, S2E h16 (bit 48) */
static uint64_t put_s2(uint64_t w, unsigned int bank, unsigned int num)
{
	w = putf(w, num, 0, 6);
	w = putf(w, bank & 3, 28, 29);
	return w;
}

/* #src0: S0N l14-20, S0B h2 (bit 34) */
static uint64_t put_s0(uint64_t w, unsigned int bank, unsigned int num)
{
	w = putf(w, num, 14, 20);
	w = putf(w, bank & 1, 34, 34);
	return w;
}

struct sop2w {
	unsigned int db, dn, b1, n1, b2, n2;
	unsigned int c1, c2, a1, a2, cop, aop, pred, rpt;
	bool cs1c, as1c, aneg;
};

static uint64_t sop2_build(const struct sop2w *c)
{
	uint64_t w = 0;

	w = putf(w, 0x10, 59, 63);
	w = put_dst(w, c->db, c->dn);
	w = put_s1(w, c->b1, c->n1);
	w = put_s2(w, c->b2, c->n2);
	w = putf(w, c->c1 & 7, 38, 40);
	w = putf(w, (c->c1 >> 3) & 1, 56, 56);
	w = putf(w, c->c2 & 7, 35, 37);
	w = putf(w, (c->c2 >> 3) & 1, 47, 47);
	w = putf(w, c->a1 & 3, 52, 53);
	w = putf(w, (c->a1 >> 2) & 1, 43, 43);
	w = putf(w, c->a2 & 3, 41, 42);
	w = putf(w, (c->a2 >> 2) & 1, 34, 34);
	w = putf(w, c->cop, 18, 19);
	w = putf(w, c->aop, 16, 17);
	w = putf(w, c->pred, 57, 58);
	w = putf(w, c->rpt, 44, 46);
	if (c->cs1c)
		w = putf(w, 1, 20, 20);
	if (c->as1c)
		w = putf(w, 1, 15, 15);
	if (c->aneg)
		w = putf(w, 1, 14, 14);
	return w;
}

struct sopwmw {
	unsigned int db, dn, b1, n1, b2, n2;
	unsigned int c1, c2, cop, aop, mask, pred;
};

static uint64_t sopwm_build(const struct sopwmw *c)
{
	uint64_t w = 0;

	w = putf(w, 0x12, 59, 63);
	w = put_dst(w, c->db, c->dn);
	w = put_s1(w, c->b1, c->n1);
	w = put_s2(w, c->b2, c->n2);
	w = putf(w, c->c1 & 7, 38, 40);
	w = putf(w, (c->c1 >> 3) & 1, 56, 56);
	w = putf(w, c->c2 & 7, 35, 37);
	w = putf(w, (c->c2 >> 3) & 1, 47, 47);
	w = putf(w, c->cop, 52, 53);
	w = putf(w, c->aop, 41, 42);
	w = putf(w, c->mask & 7, 44, 46);
	w = putf(w, (c->mask >> 3) & 1, 43, 43);
	w = putf(w, c->pred, 57, 58);
	return w;
}

struct sop3w {
	unsigned int db, dn, b0, n0, b1, n1, b2, n2;
	unsigned int c1, c2, a, aop, cop, pred;
	bool arev;
};

static uint64_t sop3_build(const struct sop3w *c)
{
	uint64_t w = 0;

	w = putf(w, 0x11, 59, 63);
	w = put_dst(w, c->db, c->dn);
	w = put_s0(w, c->b0, c->n0);
	w = put_s1(w, c->b1, c->n1);
	w = put_s2(w, c->b2, c->n2);
	w = putf(w, c->c1 & 7, 38, 40);
	w = putf(w, (c->c1 >> 3) & 1, 56, 56);
	w = putf(w, c->c2 & 7, 35, 37);
	w = putf(w, (c->c2 >> 3) & 1, 47, 47);
	w = putf(w, c->aop, 41, 41);
	w = putf(w, 0, 42, 42);			/* h10 = 0: asop */
	w = putf(w, c->arev ? 1 : 0, 43, 43);
	w = putf(w, c->a & 3, 44, 45);
	w = putf(w, (c->a >> 2) & 1, 46, 46);
	w = putf(w, c->cop, 52, 52);
	w = putf(w, 0, 53, 53);			/* h21 = 0: color sop */
	w = putf(w, c->pred, 57, 58);
	return w;
}

struct fpmaw {
	unsigned int db, dn, b0, n0, b1, n1, b2, n2;
	unsigned int c0, c1, c2, a0, rpt, pred;
	bool a1c, a2c, sat, s0neg;
};

static uint64_t fpma_build(const struct fpmaw *c)
{
	uint64_t w = 0;

	w = putf(w, 0x19, 59, 63);
	w = put_dst(w, c->db, c->dn);
	w = put_s0(w, c->b0, c->n0);
	w = put_s1(w, c->b1, c->n1);
	w = put_s2(w, c->b2, c->n2);
	w = putf(w, c->s0neg ? 1 : 0, 35, 35);
	w = putf(w, c->c2 & 1, 36, 36);
	w = putf(w, c->c1 & 1, 37, 37);
	w = putf(w, (c->a0 >> 1) & 1, 38, 38);
	w = putf(w, c->a1c ? 1 : 0, 39, 39);
	w = putf(w, c->a2c ? 1 : 0, 40, 40);
	w = putf(w, c->a0 & 1, 41, 41);
	w = putf(w, (c->c0 >> 2) & 1, 42, 42);
	w = putf(w, c->sat ? 1 : 0, 43, 43);
	w = putf(w, c->rpt, 44, 46);
	w = putf(w, (c->c2 >> 1) & 1, 47, 47);
	w = putf(w, c->c0 & 3, 52, 53);
	w = putf(w, (c->c1 >> 1) & 1, 56, 56);
	w = putf(w, c->pred, 57, 58);
	return w;
}

/* ---- execution harness --------------------------------------------------- */

struct init { unsigned char kind, reg; uint32_t val; };
struct check { unsigned char kind, reg; uint32_t want; };

#define T_WORD_HIGH_SHIFT	32
#define T_LOWP_END_SHIFT	18	/* h18: ends the task */
#define T_LOWP_END_FLAG		(1u << T_LOWP_END_SHIFT)

static void run_lowp(const char *name, uint64_t w, const char *text,
		     const struct init *inits, unsigned int ninits,
		     const struct check *chks, unsigned int nchks, const char *err)
{
	struct sgxemu *e = calloc(1, sizeof(*e));
	struct sgxemu_task *t = calloc(1, sizeof(*t));
	char buf[512];
	int ret;

	if (!e || !t) {
		printf("out of memory\n");
		exit(1);
	}
	for (unsigned int i = 0; i < ninits; i++) {
		const struct init *in = &inits[i];

		switch (in->kind) {
		case 0: t->r[in->reg] = in->val; break;
		case 1: t->o[in->reg] = in->val; break;
		case 2: t->pa[in->reg] = in->val; break;
		case 3: t->p[in->reg] = in->val != 0; break;
		case 4: e->sa[t->core][in->reg] = in->val; break;
		}
	}
	if (text) {
		int n = sgxemu_usse2_lowp_format((uint32_t)w, (uint32_t)(w >> 32), buf,
						 sizeof(buf));

		CHECK(n >= 0 && strcmp(buf, text) == 0, "%s: format '%s', want '%s'",
		      name, buf, text);
	}
	ret = sgxemu_usse2_lowp_exec(e, t, w);
	if (err) {
		CHECK(ret == SGXEMU_LOWP_FAILED, "%s: returned %d, want failed", name, ret);
		CHECK(strstr(e->err, err) != NULL, "%s: error '%s', want '%s'", name,
		      e->err, err);
	} else {
		/* a word with h18 set ends the task (model, as the bitwise class) */
		CHECK(ret == (((w >> T_WORD_HIGH_SHIFT) & T_LOWP_END_FLAG) ? SGXEMU_LOWP_ENDED : SGXEMU_LOWP_RAN),
		      "%s: returned %d, want ran or ended by h18 (%s)", name, ret, e->err);
		for (unsigned int i = 0; i < nchks; i++) {
			const struct check *ck = &chks[i];
			uint32_t got = 0;

			switch (ck->kind) {
			case 0: got = t->r[ck->reg]; break;
			case 1: got = t->o[ck->reg]; break;
			case 2: got = t->pa[ck->reg]; break;
			case 3: got = t->p[ck->reg] ? 1 : 0; break;
			case 4: got = e->sa[t->core][ck->reg]; break;
			}
			CHECK_EQ(got, ck->want, name);
		}
	}
	free(e);
	free(t);
}

/* ---- formatting-only examples and the prompt's words --------------------- */

static void test_examples(void)
{
	static const struct init move_inits[] = { { 2, 0, 0x44332211u } };
	static const struct check move_chk[] = { { 0, 0, 0x44332211u } };
	static const struct init mask_inits[] = {
		{ 2, 0, 0x44332211u }, { 1, 0, 0x11223344u }, { 0, 1, 0xaabbccddu },
	};
	static const struct check mask_chk[] = { { 0, 1, 0x00bbccddu } };
	static const struct init add_inits[] = {
		{ 0, 0, 0x44332211u }, { 0, 1, 0x88776655u },
	};
	static const struct check add_chk[] = { { 1, 0, 0xccaa8866u } };

	/* sopwm move: word a0000000 91807800 */
	run_lowp("sopwm move", 0x91807800a0000000ull,
		 "sopwm r0, pa0, pa0 [skipinv c1=one c2=zero]",
		 move_inits, 1, move_chk, 1, NULL);
	/* sopwm masked clear: word 90200000 90800800 */
	run_lowp("sopwm masked clear", 0x9080080090200000ull,
		 "sopwm r1, pa0, o0 [skipinv mask=8 c1=zero c2=zero]",
		 mask_inits, 3, mask_chk, 1, NULL);
	/* sop2 add: word 00000001 81848805 */
	run_lowp("sop2 add", 0x8184880500000001ull,
		 "sop2 o0, r0, r1 [skipinv end_guess c1=one c2=one a1=one a2=one]",
		 add_inits, 2, add_chk, 1, NULL);

	/* decode and format only: the SGX545 forms and the dot products */
	{
		static const struct init p0_on[] = { { 3, 0, 1 } };

		run_lowp("sop3l format", 0x89803526a0112140ull,
			 "sop3l pa0, pa68, pa66, pa64 [skipinv c1=1-s0 c2=s0 a1=s1a a2=s2a]",
			 NULL, 0, NULL, 0, "alrp alpha operation");
		run_lowp("lrp1 format", 0x89a2100640101c40ull,
			 "lrp1 pa0, pa64, c56, r64 [skipinv l1=zero l2=s2 cs=s0 c1=one c2=zero]",
			 NULL, 0, NULL, 0, "lrp color formula is a guess");
		run_lowp("sop3x format", 0x8af4569440604082ull,
			 "(p0) sop3x r3, pa1, o1, r2 [skipinv nosched end_guess c1=s1 c2=s1 p=one.s2 a1=one a2=1-s2a]",
			 p0_on, 1, NULL, 0, "sop3x");
		run_lowp("dot3 format", 0xc2df9b5460600082ull,
			 "(p0) dot3 sa3, c1, #2 [skipinv nosched end_guess rpt=2 cs=x4 a1=1-s1a a2=s1a s1c s2c f4 f6]",
			 p0_on, 1, NULL, 0, "lowp dot");
		run_lowp("dot4 format", 0xc100060000600001ull,
			 "dot4 r3, r0, r1 [a1=zero a2=x3]", NULL, 0, NULL, 0, "lowp dot");
		run_lowp("dot3s format", 0xc26002240040c000ull,
			 "(p0) dot3s r2, pa3, r0, r0 [nosched a1=s2a a2=s1a]",
			 p0_on, 1, NULL, 0, "lowp dot");
	}
	run_lowp("dot4s format", 0xc100062000600082ull,
		 "dot4s r3, r0, r1, r2 [a1=zero a2=x3]", NULL, 0, NULL, 0, "lowp dot");
	run_lowp("dot4s zero format", 0xc100002000000000ull,
		 "dot4s r0, r0, r0, r0 [a1=zero a2=zero]", NULL, 0, NULL, 0, "lowp dot");
	{
		static const struct init p0_on[] = { { 3, 0, 1 } };

		run_lowp("fpma sat example", 0xcbdf9ffd60610082ull,
			 "(p0) fpma c3, -pa4, c1, #2 [skipinv nosched end_guess rpt=2 c0=1-s1 c1=1-s1a c2=1-s2a a0=1-s1a a1c a2c sat]",
			 p0_on, 1, NULL, 0, "sat (h11)");
	}
}

/* ---- sop2 ---------------------------------------------------------------- */

static void test_sop2_matrix(void)
{
	static const struct init c1_inits[] = {
		{ 0, 0, 0x55ffffffu }, { 0, 1, 0x44332211u }, { 0, 2, 0 },
	};
	static const unsigned int c1_codes[] = { 0, 1, 2, 3, 4, 8, 9, 10, 11, 12 };
	static const uint32_t c1_want[] = {
		0x55000000u, 0x55ffffffu, 0x55332211u, 0x55555555u, 0x55444444u,
		0x55ffffffu, 0x55000000u, 0x55ccddeeu, 0x55aaaaaau, 0x55bbbbbbu,
	};
	static const struct init c2_inits[] = {
		{ 0, 0, 0x55443322u }, { 0, 1, 0xaaffffffu }, { 0, 2, 0 },
	};
	static const unsigned int c2_codes[] = { 0, 1, 2, 3, 4, 8, 9, 10, 11, 12 };
	static const uint32_t c2_want[] = {
		0xaa000000u, 0xaa443322u, 0xaaffffffu, 0xaa555555u, 0xaaaaaaaau,
		0xaaffffffu, 0xaabbccddu, 0xaa000000u, 0xaaaaaaaau, 0xaa555555u,
	};
	static const struct init a1_inits[] = {
		{ 0, 0, 0xffffffffu }, { 0, 1, 0x55443322u }, { 0, 2, 0 },
	};
	static const unsigned int a1_codes[] = { 0, 1, 2, 4, 5, 6 };
	static const uint32_t a1_want[] = {
		0x00000000u, 0xff000000u, 0x55000000u, 0xff000000u, 0x00000000u,
		0xaa000000u,
	};
	static const struct init a2_inits[] = {
		{ 0, 0, 0x55443322u }, { 0, 1, 0xffffffffu }, { 0, 2, 0 },
	};
	static const unsigned int a2_codes[] = { 0, 1, 2, 4, 5, 6 };
	static const uint32_t a2_want[] = {
		0x00000000u, 0x55000000u, 0xff000000u, 0xff000000u, 0xaa000000u,
		0x00000000u,
	};
	char name[64];

	for (unsigned int i = 0; i < sizeof(c1_codes) / sizeof(c1_codes[0]); i++) {
		struct sop2w c = {
			.db = 0, .dn = 2, .b1 = 0, .n1 = 0, .b2 = 0, .n2 = 1,
			.c1 = c1_codes[i], .c2 = 0, .a1 = 4, .a2 = 0,
		};
		struct check ck = { 0, 2, c1_want[i] };

		snprintf(name, sizeof(name), "sop2 c1 code %u", c1_codes[i]);
		run_lowp(name, sop2_build(&c), NULL, c1_inits, 3, &ck, 1, NULL);
	}
	for (unsigned int i = 0; i < sizeof(c2_codes) / sizeof(c2_codes[0]); i++) {
		struct sop2w c = {
			.db = 0, .dn = 2, .b1 = 0, .n1 = 0, .b2 = 0, .n2 = 1,
			.c1 = 0, .c2 = c2_codes[i], .a1 = 0, .a2 = 4,
		};
		struct check ck = { 0, 2, c2_want[i] };

		snprintf(name, sizeof(name), "sop2 c2 code %u", c2_codes[i]);
		run_lowp(name, sop2_build(&c), NULL, c2_inits, 3, &ck, 1, NULL);
	}
	for (unsigned int i = 0; i < sizeof(a1_codes) / sizeof(a1_codes[0]); i++) {
		struct sop2w c = {
			.db = 0, .dn = 2, .b1 = 0, .n1 = 0, .b2 = 0, .n2 = 1,
			.c1 = 0, .c2 = 0, .a1 = a1_codes[i], .a2 = 0,
		};
		struct check ck = { 0, 2, a1_want[i] };

		snprintf(name, sizeof(name), "sop2 a1 code %u", a1_codes[i]);
		run_lowp(name, sop2_build(&c), NULL, a1_inits, 3, &ck, 1, NULL);
	}
	for (unsigned int i = 0; i < sizeof(a2_codes) / sizeof(a2_codes[0]); i++) {
		struct sop2w c = {
			.db = 0, .dn = 2, .b1 = 0, .n1 = 0, .b2 = 0, .n2 = 1,
			.c1 = 0, .c2 = 0, .a1 = 0, .a2 = a2_codes[i],
		};
		struct check ck = { 0, 2, a2_want[i] };

		snprintf(name, sizeof(name), "sop2 a2 code %u", a2_codes[i]);
		run_lowp(name, sop2_build(&c), NULL, a2_inits, 3, &ck, 1, NULL);
	}
}

static void test_sop2_misc(void)
{
	static const struct init base_inits[] = {
		{ 0, 0, 0x44332211u }, { 0, 1, 0x88776655u }, { 0, 2, 0 },
	};
	static const struct init swap_inits[] = {
		{ 0, 0, 0x88776655u }, { 0, 1, 0x44332211u }, { 0, 2, 0 },
	};
	static const struct init sat_inits[] = {
		{ 0, 0, 0xff8080ffu }, { 0, 1, 0x8080ffffu }, { 0, 2, 0 },
	};
	static const struct init mul_inits[] = {
		{ 0, 0, 0x80808080u }, { 0, 1, 0x40404040u }, { 0, 2, 0 },
	};
	static const struct init cs_inits[] = {
		{ 0, 0, 0x01010101u }, { 0, 1, 0 }, { 0, 2, 0 },
	};
	static const struct init pred_false[] = {
		{ 0, 0, 0x44332211u }, { 0, 1, 0x88776655u }, { 0, 2, 0x12345678u },
		{ 3, 0, 0 },
	};
	static const struct init pred_true[] = {
		{ 0, 0, 0x44332211u }, { 0, 1, 0x88776655u }, { 0, 2, 0 },
		{ 3, 0, 1 },
	};
	static const struct init amb_inits[] = {
		{ 0, 0, 0x7f7f7f7fu }, { 0, 1, 0x80808080u }, { 0, 2, 0 },
	};
	struct sop2w c;
	struct check ck;

	c = (struct sop2w){ .dn = 2, .n1 = 0, .n2 = 1, .c1 = 8, .c2 = 8, .a1 = 4, .a2 = 4 };
	ck = (struct check){ 0, 2, 0xccaa8866u };
	run_lowp("sop2 add", sop2_build(&c), NULL, base_inits, 3, &ck, 1, NULL);
	c.cop = 1; c.aop = 1;
	ck.want = 0x44444444u;
	run_lowp("sop2 sub", sop2_build(&c), NULL, swap_inits, 3, &ck, 1, NULL);
	c.cop = 2; c.aop = 3;
	ck.want = 0x88332211u;
	run_lowp("sop2 min/max", sop2_build(&c), NULL, base_inits, 3, &ck, 1, NULL);
	c.cop = 3; c.aop = 2;
	ck.want = 0x44776655u;
	run_lowp("sop2 max/min", sop2_build(&c), NULL, base_inits, 3, &ck, 1, NULL);
	c.cop = 0; c.aop = 1;
	ck.want = 0x00aa8866u;
	run_lowp("sop2 add/sub", sop2_build(&c), NULL, base_inits, 3, &ck, 1, NULL);
	c.cop = 1; c.aop = 0;
	ck.want = 0xcc000000u;
	run_lowp("sop2 sub/add", sop2_build(&c), NULL, base_inits, 3, &ck, 1, NULL);
	c.cop = 0; c.aop = 0;
	ck.want = 0xffffffffu;
	run_lowp("sop2 saturating add", sop2_build(&c), NULL, sat_inits, 3, &ck, 1, NULL);

	c = (struct sop2w){ .dn = 2, .n1 = 0, .n2 = 1, .c1 = 2, .c2 = 0, .a1 = 2, .a2 = 0 };
	ck.want = 0x20202020u;
	run_lowp("sop2 multiply 0x80*0x40", sop2_build(&c), NULL, mul_inits, 3, &ck, 1, NULL);

	c = (struct sop2w){
		.dn = 2, .n1 = 0, .n2 = 1, .c1 = 1, .c2 = 2, .a1 = 1, .a2 = 2,
		.cs1c = true, .as1c = true,
	};
	ck.want = 0xfdfdfdfdu;
	run_lowp("sop2 cs1c/as1c", sop2_build(&c), NULL, cs_inits, 3, &ck, 1, NULL);

	c = (struct sop2w){ .dn = 2, .n1 = 0, .n2 = 1, .c1 = 8, .c2 = 8, .a1 = 4, .a2 = 4, .pred = 1 };
	ck.want = 0x12345678u;
	run_lowp("sop2 pred false", sop2_build(&c), NULL, pred_false, 4, &ck, 1, NULL);
	ck.want = 0xccaa8866u;
	run_lowp("sop2 pred true", sop2_build(&c), NULL, pred_true, 4, &ck, 1, NULL);

	/* the open details fail cleanly */
	/* model: asat = min(s1.a, 1 - s2.a) = min(0x80, 0xbf), each product rounded to nearest */
	{
		static const struct init asat_inits[] = {
			{ 0, 0, 0x80112233u }, { 0, 1, 0x40000000u }, { 0, 2, 0 },
		};
		const struct check asat_chk = { 0, 2, 0x0009111au };

		c = (struct sop2w){ .dn = 2, .n1 = 0, .n2 = 1, .c1 = 5 };
		run_lowp("sop2 asat", sop2_build(&c), NULL, asat_inits, 3, &asat_chk, 1, NULL);
	}
	c = (struct sop2w){ .dn = 2, .n1 = 0, .n2 = 1, .c2 = 6 };
	run_lowp("sop2 k19", sop2_build(&c), NULL, NULL, 0, NULL, 0, "k18/k19");
	c = (struct sop2w){ .dn = 2, .n1 = 0, .n2 = 1, .c1 = 7 };
	run_lowp("sop2 x7", sop2_build(&c), NULL, NULL, 0, NULL, 0, "x7 select");
	c = (struct sop2w){ .dn = 2, .n1 = 0, .n2 = 1, .aneg = true };
	run_lowp("sop2 aneg", sop2_build(&c), NULL, NULL, 0, NULL, 0, "aneg");
	c = (struct sop2w){ .dn = 2, .n1 = 0, .n2 = 1, .rpt = 1 };
	run_lowp("sop2 rpt", sop2_build(&c), NULL, NULL, 0, NULL, 0, "repeat");
	c = (struct sop2w){ .dn = 2, .n1 = 0, .n2 = 1, .c1 = 2 };
	run_lowp("sop2 rounding (model: to nearest)", sop2_build(&c), NULL, amb_inits, 3, NULL, 0, NULL);
	c = (struct sop2w){ .dn = 2, .n1 = 64, .n2 = 1 };
	run_lowp("sop2 c10", sop2_build(&c), NULL, NULL, 0, NULL, 0, "C10 operands");
	{
		uint64_t w = sop2_build(&(struct sop2w){ .dn = 2, .n1 = 0, .n2 = 1 });

		w = putf(w, 1, 49, 49);
		run_lowp("sop2 indexed bank", w, NULL, NULL, 0, NULL, 0,
			 "indexed/constant/internal");
	}
}

/* ---- sopwm --------------------------------------------------------------- */

static void test_sopwm_matrix(void)
{
	static const struct init c1_inits[] = {
		{ 0, 0, 0xffffffffu }, { 0, 1, 0x55332211u }, { 0, 2, 0 },
	};
	static const unsigned int c1_codes[] = { 0, 2, 3, 6, 7, 8, 10, 11, 14, 15 };
	static const uint32_t c1_want[] = {
		0x00000000u, 0xffffffffu, 0xffffffffu, 0x55332211u, 0x55555555u,
		0xffffffffu, 0x00000000u, 0x00000000u, 0xaaccddeeu, 0xaaaaaaaau,
	};
	static const struct init c2_inits[] = {
		{ 0, 0, 0x55332211u }, { 0, 1, 0xffffffffu }, { 0, 2, 0 },
	};
	static const unsigned int c2_codes[] = { 0, 2, 3, 6, 7, 8, 10, 11, 14, 15 };
	static const uint32_t c2_want[] = {
		0x00000000u, 0x55332211u, 0x55555555u, 0xffffffffu, 0xffffffffu,
		0xffffffffu, 0xaaccddeeu, 0xaaaaaaaau, 0x00000000u, 0x00000000u,
	};
	char name[64];

	for (unsigned int i = 0; i < sizeof(c1_codes) / sizeof(c1_codes[0]); i++) {
		struct sopwmw c = {
			.dn = 2, .n1 = 0, .n2 = 1, .c1 = c1_codes[i], .c2 = 0, .mask = 15,
		};
		struct check ck = { 0, 2, c1_want[i] };

		snprintf(name, sizeof(name), "sopwm c1 code %u", c1_codes[i]);
		run_lowp(name, sopwm_build(&c), NULL, c1_inits, 3, &ck, 1, NULL);
	}
	for (unsigned int i = 0; i < sizeof(c2_codes) / sizeof(c2_codes[0]); i++) {
		struct sopwmw c = {
			.dn = 2, .n1 = 0, .n2 = 1, .c1 = 0, .c2 = c2_codes[i], .mask = 15,
		};
		struct check ck = { 0, 2, c2_want[i] };

		snprintf(name, sizeof(name), "sopwm c2 code %u", c2_codes[i]);
		run_lowp(name, sopwm_build(&c), NULL, c2_inits, 3, &ck, 1, NULL);
	}
}

static void test_sopwm_misc(void)
{
	static const struct init add_inits[] = {
		{ 0, 0, 0x44332211u }, { 0, 1, 0x88776655u }, { 0, 2, 0 },
	};
	static const struct init swap_inits[] = {
		{ 0, 0, 0x88776655u }, { 0, 1, 0x44332211u }, { 0, 2, 0 },
	};
	static const struct init mask_inits[] = {
		{ 0, 0, 0x44332211u }, { 0, 1, 0x88776655u }, { 0, 2, 0xaabbccddu },
	};
	static const struct init mix_inits[] = {
		{ 0, 0, 0x33050505u }, { 0, 1, 0x05050505u }, { 0, 2, 0 },
	};
	static const struct init mul_inits[] = {
		{ 0, 0, 0x80808080u }, { 0, 1, 0x40404040u }, { 0, 2, 0 },
	};
	static const struct init amb_inits[] = {
		{ 0, 0, 0x7f7f7f7fu }, { 0, 1, 0x80808080u }, { 0, 2, 0 },
	};
	struct sopwmw c;
	struct check ck;

	c = (struct sopwmw){ .dn = 2, .n1 = 0, .n2 = 1, .c1 = 8, .c2 = 8, .mask = 15 };
	ck = (struct check){ 0, 2, 0xccaa8866u };
	run_lowp("sopwm add", sopwm_build(&c), NULL, add_inits, 3, &ck, 1, NULL);
	c.cop = 1; c.aop = 1;
	ck.want = 0x44444444u;
	run_lowp("sopwm sub", sopwm_build(&c), NULL, swap_inits, 3, &ck, 1, NULL);
	c.cop = 2; c.aop = 3;
	ck.want = 0x88332211u;
	run_lowp("sopwm min/max", sopwm_build(&c), NULL, add_inits, 3, &ck, 1, NULL);

	c = (struct sopwmw){ .dn = 2, .n1 = 0, .n2 = 1, .c1 = 3, .c2 = 11, .mask = 15 };
	ck.want = 0x0e050505u;
	run_lowp("sopwm mix", sopwm_build(&c), NULL, mix_inits, 3, &ck, 1, NULL);

	c = (struct sopwmw){ .dn = 2, .n1 = 0, .n2 = 1, .c1 = 6, .c2 = 0, .mask = 15 };
	ck.want = 0x20202020u;
	run_lowp("sopwm multiply 0x80*0x40", sopwm_build(&c), NULL, mul_inits, 3, &ck, 1, NULL);

	c = (struct sopwmw){ .dn = 2, .n1 = 0, .n2 = 1, .c1 = 8, .c2 = 8, .mask = 5 };
	ck.want = 0xaaaacc66u;
	run_lowp("sopwm mask 5", sopwm_build(&c), NULL, mask_inits, 3, &ck, 1, NULL);
	c.mask = 1;
	ck.want = 0xaabbcc66u;
	run_lowp("sopwm mask 1", sopwm_build(&c), NULL, mask_inits, 3, &ck, 1, NULL);
	c.mask = 0;
	ck.want = 0xaabbccddu;
	run_lowp("sopwm mask 0", sopwm_build(&c), NULL, mask_inits, 3, &ck, 1, NULL);

	/* the open details fail cleanly */
	{
		static const struct init asat_inits[] = {
			{ 0, 0, 0x80112233u }, { 0, 1, 0x40000000u }, { 0, 2, 0 },
		};
		const struct check asat_chk = { 0, 2, 0x4009111au };

		c = (struct sopwmw){ .dn = 2, .n1 = 0, .n2 = 1, .c1 = 1, .mask = 15 };
		run_lowp("sopwm asat", sopwm_build(&c), NULL, asat_inits, 3, &asat_chk, 1, NULL);
	}
	c = (struct sopwmw){ .dn = 2, .n1 = 0, .n2 = 1, .c1 = 4, .mask = 15 };
	run_lowp("sopwm x4", sopwm_build(&c), NULL, NULL, 0, NULL, 0, "x4 select");
	c = (struct sopwmw){ .dn = 2, .n1 = 0, .n2 = 1, .c2 = 5, .mask = 15 };
	run_lowp("sopwm x5", sopwm_build(&c), NULL, NULL, 0, NULL, 0, "x5 select");
	c = (struct sopwmw){ .dn = 2, .n1 = 0, .n2 = 1, .c1 = 6, .mask = 15 };
	run_lowp("sopwm rounding (model: to nearest)", sopwm_build(&c), NULL, amb_inits, 3, NULL, 0, NULL);
	c = (struct sopwmw){ .dn = 2, .n1 = 64, .n2 = 1, .mask = 15 };
	run_lowp("sopwm c10", sopwm_build(&c), NULL, NULL, 0, NULL, 0, "C10 operands");
	{
		uint64_t w = sopwm_build(&(struct sopwmw){ .dn = 2, .n1 = 0, .n2 = 1, .mask = 15 });

		w = putf(w, 1, 49, 49);
		run_lowp("sopwm indexed bank", w, NULL, NULL, 0, NULL, 0,
			 "indexed/constant/internal");
	}
}

/* ---- sop3 ---------------------------------------------------------------- */

static void test_sop3_matrix(void)
{
	static const struct init mod_inits[] = {
		{ 0, 0, 0x33333333u }, { 0, 1, 0x33333333u }, { 0, 2, 0x05050505u },
		{ 0, 3, 0 },
	};
	static const struct init mix_inits[] = {
		{ 0, 0, 0x33333333u }, { 0, 1, 0x0a0a0a0au }, { 0, 2, 0x33333333u },
		{ 0, 3, 0 },
	};
	static const struct init c1_inits[] = {
		{ 0, 0, 0x55443322u }, { 0, 1, 0xffffffffu }, { 0, 2, 0x88776655u },
		{ 0, 3, 0 },
	};
	static const struct init c2_inits[] = {
		{ 0, 0, 0x88776655u }, { 0, 1, 0x44332211u }, { 0, 2, 0xffffffffu },
		{ 0, 3, 0 },
	};
	static const struct init a_inits[] = {
		{ 0, 0, 0x33443322u }, { 0, 1, 0xffffffffu }, { 0, 2, 0x55443322u },
		{ 0, 3, 0 },
	};
	static const unsigned int c_codes[] = {
		0, 2, 3, 4, 5, 6, 7, 8, 10, 11, 12, 13, 14, 15,
	};
	static const uint32_t c1_want[] = {
		0xff000000u, 0xffffffffu, 0xffffffffu, 0xff443322u, 0xff555555u,
		0xff776655u, 0xff888888u, 0xffffffffu, 0xff000000u, 0xff000000u,
		0xffbbccddu, 0xffaaaaaau, 0xff8899aau, 0xff777777u,
	};
	static const uint32_t c2_want_full[] = {
		0x00000000u, 0x44332211u, 0x44444444u, 0x88776655u, 0x88888888u,
		0xffffffffu, 0xffffffffu, 0xffffffffu, 0xbbccddeeu, 0xbbbbbbbbu,
		0x778899aau, 0x77777777u, 0x00000000u, 0x00000000u,
	};
	static const unsigned int a_codes[] = { 0, 1, 2, 3, 4, 5, 6, 7 };
	static const uint32_t a_want[] = {
		0x00000000u, 0x33000000u, 0xff000000u, 0x55000000u,
		0xff000000u, 0xcc000000u, 0x00000000u, 0xaa000000u,
	};
	char name[64];

	{
		struct sop3w c = {
			.dn = 3, .n0 = 0, .n1 = 1, .n2 = 2,
			.c1 = 8, .c2 = 4, .a = 4, .cop = 1, .aop = 1,
		};
		struct check ck = { 0, 3, 0x32323232u };

		run_lowp("sop3 mod", sop3_build(&c), NULL, mod_inits, 4, &ck, 1, NULL);
	}
	{
		struct sop3w c = {
			.dn = 3, .n0 = 0, .n1 = 1, .n2 = 2,
			.c1 = 14, .c2 = 4, .a = 7,
		};
		struct check ck = { 0, 3, 0x12121212u };

		run_lowp("sop3 mix", sop3_build(&c), NULL, mix_inits, 4, &ck, 1, NULL);
	}
	for (unsigned int i = 0; i < sizeof(c_codes) / sizeof(c_codes[0]); i++) {
		struct sop3w c = {
			.dn = 3, .n0 = 0, .n1 = 1, .n2 = 2,
			.c1 = c_codes[i], .c2 = 0, .a = 4,
		};
		struct check ck = { 0, 3, c1_want[i] };

		snprintf(name, sizeof(name), "sop3 c1 code %u", c_codes[i]);
		run_lowp(name, sop3_build(&c), NULL, c1_inits, 4, &ck, 1, NULL);
	}
	for (unsigned int i = 0; i < sizeof(c_codes) / sizeof(c_codes[0]); i++) {
		struct sop3w c = {
			.dn = 3, .n0 = 0, .n1 = 1, .n2 = 2,
			.c1 = 0, .c2 = c_codes[i], .a = 0,
		};
		struct check ck = { 0, 3, c2_want_full[i] };

		snprintf(name, sizeof(name), "sop3 c2 code %u", c_codes[i]);
		run_lowp(name, sop3_build(&c), NULL, c2_inits, 4, &ck, 1, NULL);
	}
	for (unsigned int i = 0; i < sizeof(a_codes) / sizeof(a_codes[0]); i++) {
		struct sop3w c = {
			.dn = 3, .n0 = 0, .n1 = 1, .n2 = 2,
			.c1 = 0, .c2 = 0, .a = a_codes[i],
		};
		struct check ck = { 0, 3, a_want[i] };

		snprintf(name, sizeof(name), "sop3 a code %u", a_codes[i]);
		run_lowp(name, sop3_build(&c), NULL, a_inits, 4, &ck, 1, NULL);
	}
}

static void test_sop3_errors(void)
{
	static const struct init amb_inits[] = {
		{ 0, 0, 0 }, { 0, 1, 0x7f7f7f7fu }, { 0, 2, 0x80808080u }, { 0, 3, 0 },
	};
	struct sop3w c;

	{
		static const struct init asat_inits[] = {
			{ 0, 0, 0 }, { 0, 1, 0x80112233u }, { 0, 2, 0x40000000u }, { 0, 3, 0 },
		};
		const struct check asat_chk = { 0, 3, 0x0009111au };

		c = (struct sop3w){ .dn = 3, .n0 = 0, .n1 = 1, .n2 = 2, .c1 = 1 };
		run_lowp("sop3 asat", sop3_build(&c), NULL, asat_inits, 4, &asat_chk, 1, NULL);
	}
	c = (struct sop3w){ .dn = 3, .n0 = 0, .n1 = 1, .n2 = 2, .arev = true };
	run_lowp("sop3 arev", sop3_build(&c), NULL, NULL, 0, NULL, 0, "arev");
	c = (struct sop3w){ .dn = 3, .n0 = 0, .n1 = 1, .n2 = 2, .c1 = 6 };
	run_lowp("sop3 rounding (model: to nearest)", sop3_build(&c), NULL, amb_inits, 4, NULL, 0, NULL);
	c = (struct sop3w){ .dn = 3, .n0 = 0, .n1 = 64, .n2 = 2 };
	run_lowp("sop3 c10", sop3_build(&c), NULL, NULL, 0, NULL, 0, "C10 operands");
}

/* ---- fpma ---------------------------------------------------------------- */

static void test_fpma_matrix(void)
{
	static const struct init mad_inits[] = {
		{ 0, 0, 0x33333333u }, { 0, 1, 0x0a0a0a0au }, { 0, 2, 0x05050505u },
		{ 0, 3, 0 },
	};
	static const struct init c0_inits[] = {
		{ 0, 0, 0x55443322u }, { 0, 1, 0xffffffffu }, { 0, 2, 0 }, { 0, 3, 0 },
	};
	static const struct init c1_inits[] = {
		{ 0, 0, 0xffffffffu }, { 0, 1, 0x55443322u }, { 0, 2, 0 }, { 0, 3, 0 },
	};
	static const struct init c2_inits[] = {
		{ 0, 0, 0 }, { 0, 1, 0xffffffffu }, { 0, 2, 0x55443322u }, { 0, 3, 0 },
	};
	static const struct init a0_inits[] = {
		{ 0, 0, 0x55443322u }, { 0, 1, 0xffffffffu }, { 0, 2, 0 }, { 0, 3, 0 },
	};
	static const uint32_t c0_want[] = {
		0x55443322u, 0x55ffffffu, 0x55555555u, 0x55ffffffu,
		0x55bbccddu, 0x55000000u, 0x55aaaaaau, 0x55000000u,
	};
	static const uint32_t c1_want[] = {
		0x55443322u, 0x55555555u, 0x55bbccddu, 0x55aaaaaau,
	};
	static const uint32_t a0_want[] = {
		0x55000000u, 0xff000000u, 0xaa000000u, 0x00000000u,
	};
	char name[64];

	{
		struct fpmaw c = { .dn = 3, .n0 = 0, .n1 = 1, .n2 = 2 };
		struct check ck = { 0, 3, 0x07070707u };

		run_lowp("fpma mad", fpma_build(&c), NULL, mad_inits, 4, &ck, 1, NULL);
	}
	for (unsigned int i = 0; i < 8; i++) {
		struct fpmaw c = {
			.dn = 3, .n0 = 0, .n1 = 1, .n2 = 2,
			.c0 = i, .c1 = 0, .c2 = 0, .a0 = 0,
		};
		struct check ck = { 0, 3, c0_want[i] };

		snprintf(name, sizeof(name), "fpma c0 code %u", i);
		run_lowp(name, fpma_build(&c), NULL, c0_inits, 4, &ck, 1, NULL);
	}
	for (unsigned int i = 0; i < 4; i++) {
		struct fpmaw c = {
			.dn = 3, .n0 = 0, .n1 = 1, .n2 = 2,
			.c0 = 0, .c1 = i, .c2 = 0, .a0 = 0,
		};
		struct check ck = { 0, 3, c1_want[i] };

		snprintf(name, sizeof(name), "fpma c1 code %u", i);
		run_lowp(name, fpma_build(&c), NULL, c1_inits, 4, &ck, 1, NULL);
	}
	for (unsigned int i = 0; i < 4; i++) {
		struct fpmaw c = {
			.dn = 3, .n0 = 0, .n1 = 1, .n2 = 2,
			.c0 = 0, .c1 = 0, .c2 = i, .a0 = 0,
		};
		struct check ck = { 0, 3, c1_want[i] };

		snprintf(name, sizeof(name), "fpma c2 code %u", i);
		run_lowp(name, fpma_build(&c), NULL, c2_inits, 4, &ck, 1, NULL);
	}
	for (unsigned int i = 0; i < 4; i++) {
		struct fpmaw c = {
			.dn = 3, .n0 = 0, .n1 = 1, .n2 = 2,
			.c0 = 0, .c1 = 2, .c2 = 0, .a0 = i,
		};
		struct check ck = { 0, 3, a0_want[i] };

		snprintf(name, sizeof(name), "fpma a0 code %u", i);
		run_lowp(name, fpma_build(&c), NULL, a0_inits, 4, &ck, 1, NULL);
	}
}

static void test_fpma_misc(void)
{
	static const struct init a1c_inits[] = {
		{ 0, 0, 0x55000000u }, { 0, 1, 0x000000ffu }, { 0, 2, 0x55000000u },
		{ 0, 3, 0 },
	};
	static const struct init a2c_inits[] = {
		{ 0, 0, 0x55000000u }, { 0, 1, 0xffffffffu }, { 0, 2, 0x55000000u },
		{ 0, 3, 0 },
	};
	static const struct init amb_inits[] = {
		{ 0, 0, 0x7f7f7f7fu }, { 0, 1, 0x80808080u }, { 0, 2, 0 }, { 0, 3, 0 },
	};
	struct fpmaw c;
	struct check ck;

	c = (struct fpmaw){
		.dn = 3, .n0 = 0, .n1 = 1, .n2 = 2,
		.c0 = 0, .c1 = 2, .c2 = 0, .a0 = 0, .a1c = true,
	};
	ck = (struct check){ 0, 3, 0xaa000000u };
	run_lowp("fpma a1c", fpma_build(&c), NULL, a1c_inits, 4, &ck, 1, NULL);

	c.a1c = false;
	c.a2c = true;
	ck.want = 0xff000000u;
	run_lowp("fpma a2c", fpma_build(&c), NULL, a2c_inits, 4, &ck, 1, NULL);

	c = (struct fpmaw){ .dn = 3, .n0 = 0, .n1 = 1, .n2 = 2, .sat = true };
	run_lowp("fpma sat", fpma_build(&c), NULL, NULL, 0, NULL, 0, "sat (h11)");
	c = (struct fpmaw){ .dn = 3, .n0 = 0, .n1 = 1, .n2 = 2, .s0neg = true };
	run_lowp("fpma s0neg", fpma_build(&c), NULL, NULL, 0, NULL, 0, "src0 negate");
	c = (struct fpmaw){ .dn = 3, .n0 = 0, .n1 = 1, .n2 = 2, .rpt = 1 };
	run_lowp("fpma rpt", fpma_build(&c), NULL, NULL, 0, NULL, 0, "repeat");
	c = (struct fpmaw){ .dn = 3, .n0 = 0, .n1 = 1, .n2 = 2 };
	run_lowp("fpma rounding (model: to nearest)", fpma_build(&c), NULL, amb_inits, 4, NULL, 0, NULL);
	c = (struct fpmaw){ .dn = 3, .n0 = 0, .n1 = 64, .n2 = 2 };
	run_lowp("fpma c10", fpma_build(&c), NULL, NULL, 0, NULL, 0, "C10 operands");
}

/* ---- testmask and nop formatting ----------------------------------------- */

static void run_fmt(const char *name, uint32_t lo, uint32_t hi, const char *want)
{
	char buf[512];
	int n = sgxemu_usse2_format(lo, hi, buf, sizeof(buf));

	CHECK(n >= 0 && strcmp(buf, want) == 0, "%s: '%s', want '%s'", name, buf, want);
}

static void test_testmask_format(void)
{
	run_fmt("testmask eq dword", 0x00538001u, 0x780081a0u,
		"testmask.fsub.eq.dword r4, r0, r2 [h12_15=8]");
	run_fmt("testmask lt byte", 0x00538001u, 0x78000680u,
		"testmask.fsub.lt.byte r4, r0, r2");
	run_fmt("testmask fadd ne", 0x00500001u, 0x780002a0u,
		"testmask.fadd.ne.dword r4, r0, r2");
	run_fmt("testmask xor", 0x009c8002u, 0x780001a0u,
		"testmask.xor.eq.dword r4, r0, r2");
	run_fmt("testmask p0", 0x00538001u, 0x790081a0u,
		"(p0) testmask.fsub.eq.dword r4, r0, r2 [h12_15=8]");
	run_fmt("testmask fmt c10", 0x009a2042u, 0x78040680u,
		"testmask.fpsub8.lt.byte r4, r0.c10, r2.c10 [fmt]");
	run_fmt("testmask fmt f16", 0x0093a044u, 0x78040180u,
		"testmask.fsub.eq.byte r4, r0.f16.lo, r2.f16.lo [fmt]");
	run_fmt("nop nosched", 0x00000000u, 0xf8000940u, "nop [nosched]");
	run_fmt("nop end", 0x00000000u, 0xf8040140u, "nop [end]");
	run_fmt("nop nosched end", 0x00000000u, 0xf8040940u, "nop [nosched end]");
	run_fmt("nop syncs", 0x00000000u, 0xf8800940u, "nop [nosched syncs]");
	run_fmt("nop f2_26", 0x00000001u, 0xf8000140u, "nop [f2_26]");
}

/* ---- testmask execution (through the EDM rig) ---------------------------- */

#define TM_CODE_VA		0x00010000u
#define TM_PDS_VA		0x00020000u
#define TM_PROBE_VA		0x00030000u
#define TM_CODE_BASE_KERNEL	15u
#define TM_INSN_BYTES		8u
#define TM_DOUTU1_RAW		0x04000000u
#define TM_PDS_MOVS_DOUTU_RAW	0x07000185u
#define TM_PDS_HALT_RAW		0xaf000000u
#define TM_RUN_INSNS		100000u
#define TM_USE_CODE_BASE_DM3	(3u << 26)
#define TM_CODE_BASE_STRIDE	64u

struct tmrig {
	struct testmem *mem;
	struct sgxemu *e;
};

static int tm_dma_read(void *opaque, uint64_t pa, void *buf, size_t len)
{
	return testmem_read(((struct tmrig *)opaque)->mem, pa, buf, len);
}

static int tm_dma_write(void *opaque, uint64_t pa, const void *buf, size_t len)
{
	return testmem_write(((struct tmrig *)opaque)->mem, pa, buf, len);
}

static void tm_irq(void *opaque, int level)
{
	(void)opaque;
	(void)level;
}

static void tm_log(void *opaque, const char *line)
{
	(void)opaque;
	(void)line;
}

static void tm_rig_open(struct tmrig *r)
{
	const struct sgxemu_profile *p = sgxemu_profile_find("a31-mp2");
	const struct sgxemu_host h = {
		.opaque = r, .dma_read = tm_dma_read, .dma_write = tm_dma_write,
		.irq = tm_irq, .log = tm_log,
	};

	if (!p) {
		printf("no a31-mp2 profile\n");
		exit(1);
	}
	r->mem = calloc(1, sizeof(*r->mem));
	r->e = sgxemu_create(p, &h);
	if (!r->mem || !r->e) {
		printf("out of memory\n");
		exit(1);
	}
}

static void tm_rig_close(struct tmrig *r)
{
	sgxemu_destroy(r->e);
	free(r->mem);
}

static void tm_put_prog(struct testmem *m, uint32_t va, const uint32_t *w, unsigned int n)
{
	for (unsigned int i = 0; i < n; i++)
		testmem_w32(m, va + 4 * i, w[i]);
}

static void tm_setup(struct tmrig *r, const uint32_t *code, unsigned int nwords)
{
	const uint32_t pds[] = {
		TM_CODE_BASE_KERNEL, TM_DOUTU1_RAW, 0, 0,
		TM_PDS_MOVS_DOUTU_RAW, TM_PDS_HALT_RAW,
	};

	sgxemu_write(r->e, SGX544_CR_MASTER_CORE, SGX544_CR_MASTER_CORE_CLOCKS_ON_RAW);
	sgxemu_write(r->e, SGX544_CR_MASTER_CLKGATECTL_4020, 0x2aau);
	sgxemu_write(r->e, SGX544_CR_MASTER_CLKGATECTL_4004, 0xau);
	testmem_map_identity(r->mem);
	sgxemu_write(r->e, SGX_CR_BIF_CTRL, 0);
	sgxemu_write(r->e, SGX_CR_BIF_DIR_LIST_BASE0, TESTMEM_PD_PA);
	sgxemu_write(r->e, SGX_CR_USE_CODE_BASE_0 + 4 * TM_CODE_BASE_KERNEL,
		     TM_CODE_VA / TM_CODE_BASE_STRIDE | TM_USE_CODE_BASE_DM3);
	sgxemu_write(r->e, SGX_CR_EVENT_PDS_BASE, TM_PDS_VA);
	tm_put_prog(r->mem, TM_PDS_VA, pds, sizeof(pds) / sizeof(pds[0]));
	tm_put_prog(r->mem, TM_CODE_VA, code, nwords);
}

static void tm_run(const char *name, const uint32_t *code, unsigned int nwords,
		   uint32_t want, const char *want_err)
{
	struct tmrig r;

	tm_rig_open(&r);
	tm_setup(&r, code, nwords);
	sgxemu_write(r.e, 0x8000 + SGX544_CR_EVENT_KICK2, SGX_CR_EVENT_KICK2_NOW_FLAG);
	sgxemu_run(r.e, TM_RUN_INSNS);
	if (want_err) {
		CHECK(strstr(sgxemu_last_error(r.e), want_err) != NULL,
		      "%s: error '%s', want '%s'", name, sgxemu_last_error(r.e), want_err);
	} else {
		CHECK_EQ(testmem_r32(r.mem, TM_PROBE_VA), want, name);
		CHECK(sgxemu_last_error(r.e)[0] == 0, "%s: error '%s'", name,
		      sgxemu_last_error(r.e));
	}
	tm_rig_close(&r);
}

static void test_testmask_exec(void)
{
	/* limm r1,#0x30000; limm r0,1.0; limm r2,1.0; testmask.fsub.eq.dword r4,r0,r2 [h12_15=8];
	 * st r4; fa440700; nop [end] */
	static const uint32_t eq_true[] = {
		0x00230000, 0xfc200000, 0x00000000, 0xfc20f1c0, 0x00400000, 0xfc20f1c0,
		0x00538001, 0x780081a0, 0x80004004, 0xf0220000, 0x00000000, 0xfa440700,
		0x00000000, 0xf8040140,
	};
	/* the same with r2 = 2.0: the comparison fails, r4 = 0 */
	static const uint32_t eq_false[] = {
		0x00230000, 0xfc200000, 0x00000000, 0xfc20f1c0, 0x00400000, 0xfc210000,
		0x00538001, 0x780081a0, 0x80004004, 0xf0220000, 0x00000000, 0xfa440700,
		0x00000000, 0xf8040140,
	};
	/* fsub.lt.byte r4, r0, r2 (1.0 < 2.0): 0xff */
	static const uint32_t lt_byte[] = {
		0x00230000, 0xfc200000, 0x00000000, 0xfc20f1c0, 0x00400000, 0xfc210000,
		0x00538001, 0x78000680, 0x80004004, 0xf0220000, 0x00000000, 0xfa440700,
		0x00000000, 0xf8040140,
	};
	/* fsub.lt.word r4, r0, r2: 0xffff */
	static const uint32_t lt_word[] = {
		0x00230000, 0xfc200000, 0x00000000, 0xfc20f1c0, 0x00400000, 0xfc210000,
		0x00538001, 0x78000690, 0x80004004, 0xf0220000, 0x00000000, 0xfa440700,
		0x00000000, 0xf8040140,
	};
	/* fadd.ne.dword r4, r0, r2: 0xffffffff */
	static const uint32_t add_ne[] = {
		0x00230000, 0xfc200000, 0x00000000, 0xfc20f1c0, 0x00400000, 0xfc210000,
		0x00500001, 0x780002a0, 0x80004004, 0xf0220000, 0x00000000, 0xfa440700,
		0x00000000, 0xf8040140,
	};
	/* r4 = 0x5a5a5a5a; testmask.xor writes nothing for an integer op */
	static const uint32_t xor_none[] = {
		0x00230000, 0xfc200000, 0x009a5a5a, 0xfc216120, 0x00000000, 0xfc20f1c0,
		0x00400000, 0xfc210000, 0x009c8002, 0x780001a0, 0x80004004, 0xf0220000,
		0x00000000, 0xfa440700, 0x00000000, 0xf8040140,
	};
	/* (p0) testmask with p0 false: r4 stays 0x5a5a5a5a */
	static const uint32_t pred_false[] = {
		0x00230000, 0xfc200000, 0x009a5a5a, 0xfc216120, 0x00000000, 0xfc20f1c0,
		0x00400000, 0xfc20f1c0, 0x00538001, 0x790081a0, 0x80004004, 0xf0220000,
		0x00000000, 0xfa440700, 0x00000000, 0xf8040140,
	};
	/* testmask.fsub.eq.byte with fmt: the model stops on it */
	static const uint32_t fmt_fail[] = {
		0x00230000, 0xfc200000, 0x009a5a5a, 0xfc216120, 0x00000000, 0xfc20f1c0,
		0x00400000, 0xfc210000, 0x0093a044, 0x78040180, 0x80004004, 0xf0220000,
		0x00000000, 0xfa440700, 0x00000000, 0xf8040140,
	};

	tm_run("testmask eq dword h12_15=8", eq_true,
	       sizeof(eq_true) / sizeof(eq_true[0]), 0x3f800000u, NULL);
	tm_run("testmask eq dword false", eq_false,
	       sizeof(eq_false) / sizeof(eq_false[0]), 0u, NULL);
	tm_run("testmask lt byte", lt_byte, sizeof(lt_byte) / sizeof(lt_byte[0]), 0xffu,
	       NULL);
	tm_run("testmask lt word", lt_word, sizeof(lt_word) / sizeof(lt_word[0]), 0xffffu,
	       NULL);
	tm_run("testmask fadd ne dword", add_ne, sizeof(add_ne) / sizeof(add_ne[0]),
	       0xffffffffu, NULL);
	tm_run("testmask xor writes nothing", xor_none,
	       sizeof(xor_none) / sizeof(xor_none[0]), 0x5a5a5a5au, NULL);
	tm_run("testmask pred false", pred_false,
	       sizeof(pred_false) / sizeof(pred_false[0]), 0x5a5a5a5au, NULL);
	tm_run("testmask fmt fails", fmt_fail, sizeof(fmt_fail) / sizeof(fmt_fail[0]), 0,
	       "testmask with fmt is not modeled");
}

int main(void)
{
	test_examples();
	test_sop2_matrix();
	test_sop2_misc();
	test_sopwm_matrix();
	test_sopwm_misc();
	test_sop3_matrix();
	test_sop3_errors();
	test_fpma_matrix();
	test_fpma_misc();
	test_testmask_format();
	test_testmask_exec();
	printf("%d checks, %d failed\n", checks, failures);
	return failures ? 1 : 0;
}
