/* SPDX-License-Identifier: MIT */
/* Copyright © 2026 Andrew Haines */

/*
 * The USSE2 code cache and JIT (usse2_jit.c). The interpreter (usse2.c,
 * usse2_float.c, usse2_lowp.c) stays the reference: everything here must leave
 * exactly the state it leaves. A USSE1 profile's words go through the same cache, the
 * same modes and the same checks; usse1_jit.c makes and runs their kept decode
 * (usse1_jit.h). SGXEMU_JIT picks the mode:
 *
 *   0  the interpreter alone: every instruction is fetched through the MMU
 *      and decoded each time it runs
 *   1  the code cache: each code page's words are fetched and decoded once
 *      (per page, per requestor, checked again at every epoch) and run by
 *      handlers specialized per form; a quad's pixel tasks run their private
 *      stretches a task at a time
 *   2  as 1, with the hot stretches translated to x86-64 (x86-64 hosts only;
 *      elsewhere it is 1)
 *
 * SGXEMU_JIT_CHECK=1 runs every stretch the cache runs a second time on the
 * interpreter and compares the whole state; a difference is reported on stderr
 * and the run aborts. SGXEMU_JIT_STATS=1 prints the cache's counters at exit.
 */
#ifndef SGXEMU_USSE2_JIT_H
#define SGXEMU_USSE2_JIT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct sgxemu;
struct sgxemu_task;

#define SGXEMU_JIT_MODE_OFF		0
#define SGXEMU_JIT_MODE_CACHE		1
#define SGXEMU_JIT_MODE_NATIVE		2

/* NULL when the mode is SGXEMU_JIT_MODE_OFF */
struct sgxemu_jit *sgxemu_jit_create(struct sgxemu *e);
void sgxemu_jit_destroy(struct sgxemu *e);

/* the code may have changed under every cached address: check each page again */
void sgxemu_jit_epoch(struct sgxemu *e);
/* the model wrote @len bytes at physical @pa */
void sgxemu_jit_written(struct sgxemu *e, uint64_t pa, size_t len);
/* sgxemu_mmu_translate()'s: requestor @req's walk of @va on @core, kept for the epoch */
int sgxemu_jit_translate(struct sgxemu *e, unsigned int core, unsigned int req, uint32_t va,
			 uint64_t *pa);

/* sgxemu_usse_step()'s, sgxemu_usse_run()'s and sgxemu_usse_task_step()'s work */
bool sgxemu_jit_usse_step(struct sgxemu *e, uint64_t *budget);
bool sgxemu_jit_run(struct sgxemu *e, struct sgxemu_task *t, uint64_t budget);
#define SGXEMU_JIT_NOT_CACHED		(-2)	/* not in the cache: the interpreter runs it */
int sgxemu_jit_task_step(struct sgxemu *e, struct sgxemu_task *t);

/*
 * A quad's tasks @t (NULL where none), @running[k] while task k runs: the lock-step loop of
 * sgx544_3d.c's shade_quad(), to its end. False if the cache can't run it (the caller's loop
 * runs it then).
 */
#define SGXEMU_JIT_QUAD_TASKS		4
bool sgxemu_jit_quad(struct sgxemu *e, struct sgxemu_task *const t[SGXEMU_JIT_QUAD_TASKS],
		     bool running[SGXEMU_JIT_QUAD_TASKS], unsigned int *live, uint64_t *budget);

/*
 * tests/usse2-jit-test.c: @w run by the cache's own handler and by the interpreter from one
 * random state (@seed), on a device made with the cache on: SGXEMU_JIT_TEST_*.
 */
#define SGXEMU_JIT_TEST_SAME		0
#define SGXEMU_JIT_TEST_NO_HANDLER	1	/* the interpreter runs it: nothing to compare */
#define SGXEMU_JIT_TEST_DIFFERS		(-1)
int sgxemu_jit_selftest_word(struct sgxemu *e, uint64_t w, uint32_t seed);
/* how many USSE1 words the self-test has run as host instructions so far (SGXEMU_JIT=2) */
uint64_t sgxemu_jit_selftest_native_words(void);

#endif /* SGXEMU_USSE2_JIT_H */
