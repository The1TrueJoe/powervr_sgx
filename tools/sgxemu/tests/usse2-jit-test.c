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
/* the classes with handlers of the cache's own: the float, lowp, bitwise and special ones */
static const unsigned int jt_classes[] = {
	0x00, 0x01, 0x03, 0x06, 0x08, 0x0a, 0x0b, 0x0c, 0x0d, 0x10, 0x11, 0x12, 0x19, 0x1f,
};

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
	for (int a = 1; a < argc; a++)
		one_dir(e, argv[a]);
	sgxemu_destroy(e);
	printf("%lu words, %lu with the cache's own handler; %lu checks, %lu failed\n", words,
	       handled, handled, differs);
	return differs ? 1 : 0;
}
