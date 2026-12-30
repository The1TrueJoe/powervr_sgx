// SPDX-License-Identifier: MIT
/* Copyright © 2026 Andrew Haines */

/*
 * The code cache's own handlers against the interpreter (usse2_jit.h): every word that
 * has one is run by both from random states, and the tasks, the secondary attributes,
 * the counters and the result must be the same.
 *
 *   sgxemu-jit-test [DIR...]
 *
 * The words are random ones in each class the cache has handlers for, then every word of
 * every program (*.raw, as SGXEMU_DUMP writes them) in each DIR.
 */
#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/sgxemu_int.h"
#include "../src/usse2_jit.h"
#include "testmem.h"

#define JT_RANDOM_WORDS		100000
#define JT_STATES		8
#define JT_INSN_BYTES		8
#define JT_BYTE_BITS		8
#define JT_CLASS_SHIFT		59
#define JT_WORD_BITS		64
#define JT_PATH_BYTES		4096
#define JT_XS_A			13
#define JT_XS_B			7
#define JT_XS_C			17
#define JT_SEED			0x2545f491u
#define JT_FDUAL_SBANK_MASK	0xc0000000u	/* fdual's l30-31 */
/*
 * the classes with handlers of the cache's own: the float (fdual 0x04 and the lane move 0x07 among them), lowp, bitwise and special ones, and
 * the SGX545's rlp (0x0e), ima8 (0x13), adif/adifsum (0x16) and byte/halfword ld/st (0x1d, 0x1e)
 */
static const unsigned int jt_classes[] = {
	0x00, 0x01, 0x03, 0x04, 0x06, 0x07, 0x08, 0x0a, 0x0b, 0x0c, 0x0d, 0x10, 0x11, 0x12, 0x19, 0x1f,
	0x0e, 0x13, 0x16, 0x1d, 0x1e,
};

/*
 * The SGX545's words (sgxemu-test.c's, usse2-isa.md "The SGX545's instructions"), each with
 * the bits of its fields made random: the operands, sizes, [moe], predicates, [end], lock
 * numbers and MOE values. A word the model refuses is the interpreter's (no handler).
 */
#define JT_NEW_WORDS		20000
struct jt_new {
	uint32_t lo, hi;		/* the word */
	uint32_t lo_rand, hi_rand;	/* its bits made random */
};
static const struct jt_new jt_new_words[] = {
	{ 0x00000030u, 0xfd200000u, 0x00000071u, 0x00000001u },	/* lock / release #n, drc */
	{ 0x00000002u, 0xf8100000u, 0x000001ffu, 0x00000000u },	/* smoa, a positive v3 */
	{ 0x00000002u, 0xf8100000u, 0xffffffffu, 0x0000ffffu },	/* smoa */
	{ 0x00000002u, 0xf9100000u, 0xffffffffu, 0x0000ffffu },	/* smr */
	{ 0x00000000u, 0xfb100020u, 0x0000000fu, 0x000000f0u },	/* smbo, small values */
	{ 0x00000000u, 0xfb100020u, 0xffffffffu, 0x0000ffffu },	/* smbo */
	{ 0x00000002u, 0xfc100000u, 0x0000000fu, 0x000000f0u },	/* imo, small values */
	{ 0x00000002u, 0xfc100000u, 0xffffffffu, 0x0000ffffu },	/* imo */
	{ 0xf0004184u, 0xfb340404u, 0x0000007fu, 0x00040c00u },	/* depthf: pa, pred, [end] */
	{ 0xf0004184u, 0xfb340404u, 0xffffffffu, 0x00040c00u },
	/* ld/st: the registers, the size, [moe], the predicate and the base's bank */
	{ 0xa0254180u, 0xe8230020u, 0x0fffff80u, 0x07240034u },	/* ld.a.b r1, r21, #3 [moe] */
	{ 0x80054092u, 0xf0220020u, 0x001fffffu, 0x07240034u },	/* st.a.b r21, #1, r18 [moe] */
	{ 0x00c04103u, 0x98000000u, 0xffffffffu, 0x0600000fu },	/* ima8 */
	{ 0x00c00082u, 0xb0000000u, 0xf0ffffffu, 0x0600000fu },	/* adif */
	{ 0x00c0c082u, 0xb0000040u, 0xffffffffu, 0x0600000fu },	/* adifsum */
	{ 0x20c00080u, 0x70011000u, 0x0fe0ff80u, 0x0700f003u },	/* rlp: pN, rpt, pred */
	{ 0x00000000u, 0xf8300000u, 0x00000000u, 0x07040000u },	/* visibility ops, [end] */
	/*
	 * the lane move (class 0x07, usse2-isa.md "0x07 on hardware"): move's settled fields random
	 * (source vector, component, bank, destination, its bank, mask, rpt, f16, x1, end) and h5,
	 * h24; movp's (pair, bank, destination, its bank, mask, rpt, f16, end) and h5, h24
	 */
	{ 0x08f00000u, 0x38800d00u, 0xcfcc0fc0u, 0x01043328u },
	{ 0xe3f7c2c1u, 0x38c04da0u, 0x3fcc003fu, 0x01043123u },
	{ 0x001d8002u, 0x40840c3du, 0xfffbffffu, 0x0004003fu },	/* pck, [end] */
	/*
	 * the four-lane F16 ops (class 0x02, usse2-isa.md "Class 0x02 on hardware"): every settled
	 * field random (the pairs, the banks, the op l12-14, B's selects, abs, the negate, the
	 * mask), A's swizzle xyzw or yzww, then any code
	 */
	{ 0x00c40081u, 0x10a44784u, 0xffffffffu, 0x006417ffu },
	{ 0x00c40081u, 0x10a44784u, 0xffffffffu, 0x0065f7ffu },
	/*
	 * fdual, the census word (usse2-isa.md "Class 0x04: fdual"): every settled field random
	 * (S, smask, ai, bi, route, the ops, the destination, sd, the lane orders, both negates),
	 * then with the h22 form and h24 too
	 */
	{ 0x100c0080u, 0x20807148u, 0x3fef3fffu, 0x0400f9fcu },
	{ 0x100c0080u, 0x20807148u, 0x3fef3fffu, 0x0540f9fcu },
};

/* the F16 and fdual words again, with every guess switch on (usse2_float.c) */
static const char *const jt_guesses[] = {
	"SGXEMU_GUESS_FDUAL", "SGXEMU_GUESS_FDUAL_H22", "SGXEMU_GUESS_FDUAL_H24",
	"SGXEMU_GUESS_MOVE07", "SGXEMU_GUESS_F16",
};
#define JT_GUESS_WORDS		4	/* the last entries of jt_new_words */
#define JT_GUESS_FIRST		(sizeof(jt_new_words) / sizeof(jt_new_words[0]) - JT_GUESS_WORDS)

static uint64_t jt_state = 0x9e3779b97f4a7c15ull;
static unsigned long words, handled, differs;

static uint64_t jt_rand(void)
{
	jt_state ^= jt_state << JT_XS_A;
	jt_state ^= jt_state >> JT_XS_B;
	jt_state ^= jt_state << JT_XS_C;
	return jt_state;
}

static void one_word(struct sgxemu *e, uint64_t w)
{
	bool had = false;

	words++;
	for (unsigned int s = 0; s < JT_STATES; s++) {
		int r = sgxemu_jit_selftest_word(e, w, JT_SEED + s * (uint32_t)w);

		if (r == SGXEMU_JIT_TEST_NO_HANDLER)
			return;
		had = true;
		if (r == SGXEMU_JIT_TEST_DIFFERS) {
			if (differs++ < 20)
				printf("FAIL %016llx (state %u): the own handler differs\n",
				       (unsigned long long)w, s);
			return;
		}
	}
	if (had)
		handled++;
}

static void one_file(struct sgxemu *e, const char *path)
{
	unsigned char b[JT_INSN_BYTES];
	FILE *f = fopen(path, "rb");

	if (!f)
		return;
	while (fread(b, 1, sizeof(b), f) == sizeof(b)) {
		uint64_t w = 0;

		for (int i = JT_INSN_BYTES - 1; i >= 0; i--)
			w = w << JT_BYTE_BITS | b[i];
		one_word(e, w);
	}
	fclose(f);
}

static void one_dir(struct sgxemu *e, const char *dir)
{
	DIR *d = opendir(dir);
	struct dirent *de;
	char path[JT_PATH_BYTES];

	if (!d) {
		perror(dir);
		return;
	}
	while ((de = readdir(d))) {
		size_t n = strlen(de->d_name);

		if (n < 4 || strcmp(de->d_name + n - 4, ".raw"))
			continue;
		snprintf(path, sizeof(path), "%s/%s", dir, de->d_name);
		one_file(e, path);
	}
	closedir(d);
}

int main(int argc, char **argv)
{
	static struct testmem mem;
	struct sgxemu_host host = { .opaque = &mem, .dma_read = testmem_read,
				    .dma_write = testmem_write };
	struct sgxemu *e;

	setenv("SGXEMU_JIT", "2", 1);
	e = sgxemu_create(sgxemu_profile_find("a31-mp2"), &host);
	if (!e || !e->jit) {
		printf("0 checks, 1 failed (no device with the code cache)\n");
		return 1;
	}
	for (unsigned int c = 0; c < sizeof(jt_classes) / sizeof(jt_classes[0]); c++)
		for (unsigned int i = 0; i < JT_RANDOM_WORDS; i++) {
			uint64_t bits = jt_rand();

			/* every other word sparse: fewer of the flags the model refuses */
			if (i & 1)
				bits &= jt_rand() & jt_rand();
			one_word(e, (bits >> (JT_WORD_BITS - JT_CLASS_SHIFT)) |
				    (uint64_t)jt_classes[c] << JT_CLASS_SHIFT);
		}
	for (unsigned int c = 0; c < sizeof(jt_new_words) / sizeof(jt_new_words[0]); c++) {
		const struct jt_new *n = &jt_new_words[c];

		for (unsigned int i = 0; i < JT_NEW_WORDS; i++) {
			uint64_t r = jt_rand();
			uint32_t lo = n->lo ^ ((uint32_t)r & n->lo_rand);
			uint32_t hi = n->hi ^ ((uint32_t)(r >> (JT_WORD_BITS / 2)) & n->hi_rand);

			one_word(e, (uint64_t)hi << (JT_WORD_BITS / 2) | lo);
		}
	}
	for (unsigned int g = 0; g < sizeof(jt_guesses) / sizeof(jt_guesses[0]); g++)
		setenv(jt_guesses[g], "1", 1);
	for (unsigned int c = JT_GUESS_FIRST; c < sizeof(jt_new_words) / sizeof(jt_new_words[0]);
	     c++) {
		const struct jt_new *n = &jt_new_words[c];

		for (unsigned int i = 0; i < JT_NEW_WORDS; i++) {
			uint64_t r = jt_rand();
			/* l30-31 too: fdual's S bank is read under the guess */
			uint32_t lo = n->lo ^ ((uint32_t)r & (n->lo_rand | JT_FDUAL_SBANK_MASK));
			uint32_t hi = n->hi ^ ((uint32_t)(r >> (JT_WORD_BITS / 2)) & n->hi_rand);

			one_word(e, (uint64_t)hi << (JT_WORD_BITS / 2) | lo);
		}
	}
	for (unsigned int g = 0; g < sizeof(jt_guesses) / sizeof(jt_guesses[0]); g++)
		unsetenv(jt_guesses[g]);
	for (int a = 1; a < argc; a++)
		one_dir(e, argv[a]);
	sgxemu_destroy(e);
	printf("%lu words, %lu with the cache's own handler; %lu checks, %lu failed\n", words,
	       handled, handled, differs);
	return differs ? 1 : 0;
}
