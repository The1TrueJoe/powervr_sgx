// SPDX-License-Identifier: MIT
/* Copyright © 2026 Andrew Haines */

/*
 * The code cache's own USSE1 handlers against the interpreter (usse1_jit.h): random words
 * of the classes they cover (fmad, fadm and fmsa among them), and of each form they run, run by both from random task states, the MOE state included,
 * on an SGX545 (ce5300) and an SGX530 (omap3630) device; the tasks, the secondary
 * attributes, the counters and the result must be the same. Under SGXEMU_JIT=2 each
 * private word also runs as a one-word host function.
 *
 *   sgxemu-usse1-jit-test [DIR...]
 *
 * Then every word of every program (*.raw: 64-bit little-endian words) in each DIR.
 */
#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/sgxemu_int.h"
#include "../src/usse1.h"
#include "../src/usse2_jit.h"
#include "testmem.h"

#define JT_RANDOM_WORDS		60000
#define JT_FORM_WORDS		20000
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
/* how sparse a word is: its bits ANDed with this many more random words, in turn */
#define JT_SPARSE_STEPS		4
/* the classes with handlers of the cache's own: fmad, mov, the bitwise class, the special one */
static const unsigned int jt_classes[] = { 0x00, 0x05, 0x0a, 0x0b, 0x0c, 0x0d, 0x1f };
static const char *const jt_profiles[] = { "ce5300", "omap3630" };
/*
 * The forms with handlers of the cache's own whose fixed bits random words rarely match:
 * those bits and their values (usse1.c's forms[], from sgx.xml), the rest random
 */
static const struct {
	uint64_t fixed, match;
} jt_forms[] = {
	{ 0xf84107fc301fc07full, 0x2801000020000000ull },	/* mov */
	{ 0xf87fe1fffffc0000ull, 0xf800000000000000ull },	/* ba */
	{ 0xf87fe1fffffc0000ull, 0xf800004000000000ull },	/* br */
	{ 0xf87fe7ffffffffffull, 0xf800008000000000ull },	/* lapc */
	{ 0xff7bf7fffffffffcull, 0xf800014000000000ull },	/* nop */
	{ 0xffffb7feffffffffull, 0xf820000000000000ull },	/* idf */
	{ 0xfffff7feffffffffull, 0xf920000000000000ull },	/* wdf */
	{ 0xff30000cf0000000ull, 0xfc20000000000000ull },	/* limm */
	{ 0xfff7c000fffc0000ull, 0xfa44000000000000ull },	/* phas.i */
};

static uint64_t jt_state = 0x9e3779b97f4a7c15ull;
static unsigned long words, handled, differs;
/* the words handled, by SGXEMU_USSE1_JIT_* */
#define JT_KINDS		(SGXEMU_USSE1_JIT_FMAD + 1)
static unsigned long by_kind[JT_KINDS];
static const char *const kind_names[JT_KINDS] = {
	"other", "mov", "bitwise", "limm", "ba", "br", "lapc", "nop/idf/wdf", "phas.i",
	"fmad",
};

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
				printf("FAIL %s %016llx (state %u): the own handler differs\n",
				       e->p->name, (unsigned long long)w, s);
			return;
		}
	}
	if (had) {
		struct sgxemu_usse1_jit_form f;

		sgxemu_usse1_jit_describe(e, w, &f);
		by_kind[f.kind < JT_KINDS ? f.kind : 0]++;
		handled++;
	}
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

	setenv("SGXEMU_JIT", "2", 1);
	for (unsigned int p = 0; p < sizeof(jt_profiles) / sizeof(jt_profiles[0]); p++) {
		struct sgxemu *e = sgxemu_create(sgxemu_profile_find(jt_profiles[p]), &host);

		if (!e || !e->jit) {
			printf("0 checks, 1 failed (no %s device with the code cache)\n", jt_profiles[p]);
			return 1;
		}
		for (unsigned int c = 0; c < sizeof(jt_classes) / sizeof(jt_classes[0]); c++)
			for (unsigned int i = 0; i < JT_RANDOM_WORDS; i++) {
				uint64_t bits = jt_rand();

				/* most words sparse, to the point where the special forms' fixed
				 * zeros match: fewer of the flags the model refuses */
				for (unsigned int k = 0; k < i % (JT_SPARSE_STEPS + 1); k++)
					bits &= jt_rand();
				one_word(e, (bits >> (JT_WORD_BITS - JT_CLASS_SHIFT)) |
					    (uint64_t)jt_classes[c] << JT_CLASS_SHIFT);
			}
		for (unsigned int f = 0; f < sizeof(jt_forms) / sizeof(jt_forms[0]); f++)
			for (unsigned int i = 0; i < JT_FORM_WORDS; i++) {
				uint64_t bits = jt_rand();

				for (unsigned int k = 0; k < i % (JT_SPARSE_STEPS + 1); k++)
					bits &= jt_rand();
				one_word(e, jt_forms[f].match | (bits & ~jt_forms[f].fixed));
			}
		for (int a = 1; a < argc; a++)
			one_dir(e, argv[a]);
		sgxemu_destroy(e);
	}
	for (unsigned int k = 1; k < JT_KINDS; k++)
		printf("  %s: %lu words\n", kind_names[k], by_kind[k]);
	/* SGXEMU_JIT=2 (x86-64): each private one also as host instructions, and its MOE guard */
	printf("  as host instructions: %llu runs, each with its MOE guard turned back once\n",
	       (unsigned long long)sgxemu_jit_selftest_native_words());
	printf("%lu words, %lu with the cache's own handler; %lu checks, %lu failed\n", words,
	       handled, handled, differs);
	return differs ? 1 : 0;
}
