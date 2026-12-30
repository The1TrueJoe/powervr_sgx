// SPDX-License-Identifier: MIT
/* Copyright © 2026 Andrew Haines */

/*
 * The USSE2 code cache (usse2_jit.h has the modes).
 *
 * The interpreter fetches every instruction through the MMU, two page-table reads and the
 * word's own, and decodes it each time it runs. Here each code page a task runs in is
 * looked up once per (core, requestor, page): its words are kept with what they decode to,
 * and a task runs from the copy. The interpreter stays the reference: a word of usse2.c's
 * own classes runs as usse2.c's exec() of its kept decode, the float and lowp classes as
 * their exec() of the kept word, so the only work skipped is the fetch and the decode.
 *
 * When a kept word could be stale:
 * - the host may write memory whenever the library isn't running, so every entry from the
 *   host (sgxemu_run(), a register write, a power-on) starts an epoch; a page is checked
 *   again the first time it runs in an epoch: the walk is made again, and its words are
 *   read again and compared;
 * - a register write from a task (str) may move the MMU: the same;
 * - the model's own writes (a task's st, the PBE, the TA) go through mmu.c, which tells
 *   the cache; one that lands on a kept code page or on a page table a kept page was
 *   walked through starts an epoch at once.
 * The host writing code while the library runs (another vCPU, in QEMU) is a race the
 * interpreter has too; its result is undefined on the hardware as well.
 *
 * A fetch that would fault, or a page with the MMU bypassed, is never cached: the
 * interpreter runs that instruction, and faults as it always did.
 *
 * A quad (sgx544_3d.c's shade_quad()) runs its four pixel tasks in lock step, an
 * instruction each in turn, because a derivative or a sample reads its neighbors. Most
 * instructions touch only their own task's registers: run in lock step or a task at a time,
 * they leave the same state. So where every running task's next n instructions are all
 * private (word_info() below), the cache runs n of task 0's, then n of task 1's, and so on,
 * and the tasks are again an equal number of steps on; anything else runs in lock step.
 * SGXEMU_JIT_CHECK=1 runs each such stretch again in lock step on the interpreter and
 * compares the tasks, the secondary attributes, the counters and the error.
 *
 * A USSE1 profile (usse1.c) uses the same pages, epochs, translations, quads and back end:
 * its words are made and run by usse1_jit.c (decode1() below), the interpreter's fetch,
 * run and stop are usse1.c's (isa_fetch_exec(), isa_stall()), and its quads come from
 * sgx545_3d.c. Its host functions call each word's handler: none is written out as host
 * instructions.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pixel.h"
#include "usse1_jit.h"
#include "usse2_jit.h"
#include "usse2_jit_x86.h"

#ifndef SGXEMU_JIT_DEFAULT
#define SGXEMU_JIT_DEFAULT		SGXEMU_JIT_MODE_NATIVE
#endif

#define JIT_INSN_BYTES			8
#define JIT_PAGE_SLOTS			(SGX_MMU_PAGE_BYTES / JIT_INSN_BYTES)
#define JIT_HAVE_WORD_BITS		64
#define JIT_HAVE_WORDS			(JIT_PAGE_SLOTS / JIT_HAVE_WORD_BITS)
#define JIT_BYTE_BITS			8
#define JIT_WORD_HIGH_SHIFT		32
/* the page table: open addressing, flushed whole when it is half full */
#define JIT_TABLE_SHIFT			12
#define JIT_TABLE_SLOTS			(1u << JIT_TABLE_SHIFT)
#define JIT_PAGES_MAX			(JIT_TABLE_SLOTS / 2)
/* the physical pages a model write must be checked against */
#define JIT_WATCH_SHIFT			13
#define JIT_WATCH_SLOTS			(1u << JIT_WATCH_SHIFT)
#define JIT_WATCH_MAX			(JIT_WATCH_SLOTS / 2)
/* what each word is (word_info()), by its value */
#define JIT_INFO_SHIFT			16
#define JIT_INFO_SLOTS			(1u << JIT_INFO_SHIFT)
#define JIT_INFO_MAX			(JIT_INFO_SLOTS / 2)
#define JIT_HASH_MUL			0x9e3779b97f4a7c15ull
#define JIT_HASH_BITS			64
/* a page's key: the device page, the core and the requestor */
#define JIT_KEY_CORE_SHIFT		32
#define JIT_KEY_REQ_SHIFT		40
#define JIT_KEY_USED_SHIFT		48
#define JIT_KEY_USED_FLAG		(1ull << JIT_KEY_USED_SHIFT)
/* the translations kept (sgxemu_jit_translate()) */
#define JIT_TLB_SHIFT			12
#define JIT_TLB_SLOTS			(1u << JIT_TLB_SHIFT)
/* the class field, h27-31 (sgx2.xml), and the fields word_info() looks at first */
#define JIT_CLASS_SHIFT			59
#define JIT_CLASSES			32
#define JIT_CLASS_VAL_FALU		0x01
/* rlp and ima8 (usse2.c USSE_CLASS_VAL_*): each may stop on what its task holds */
#define JIT_CLASS_VAL_RLP		0x0e
#define JIT_CLASS_VAL_IMA8		0x13
#define JIT_CLASS_VAL_SMP		0x1c
#define JIT_CLASS_VAL_LD		0x1d
#define JIT_CLASS_VAL_ST		0x1e
#define JIT_CLASS_VAL_SPECIAL		0x1f
#define JIT_FALU_OP_SHIFT		12	/* l12-14 */
#define JIT_FALU_OP_BITS		3
#define JIT_FALU_OP_VAL_DSX		3
#define JIT_FALU_OP_VAL_DSY		4
#define JIT_SPECIAL_GROUP_SHIFT		52	/* h20-22 */
#define JIT_SPECIAL_GROUP_BITS		3
#define JIT_SPECIAL_GROUP_VAL_ATST8	3	/* atst8 (op 1) and depthf (op 3) */
#define JIT_OTHER_SHIFT			52	/* h20-21 */
#define JIT_OTHER_BITS			2
#define JIT_OTHER_VAL			2
#define JIT_OTHER_OP_SHIFT		56	/* h24-26 */
#define JIT_OTHER_OP_BITS		3
#define JIT_OTHER_OP_VAL_EMIT		3
#define JIT_OTHER_OP_VAL_CREG		6
/* lock / release (usse2.c USSE_LOCK_RAW): the GPU's locks, shared by every task */
#define JIT_OTHER_OP_VAL_LOCK		5
/* a task's temporaries, primary and secondary attributes, and predicates */
#define JIT_REGS			128
#define JIT_PREDS			4
/* pred3's last value the model runs (7, pn, stops the task) */
#define JIT_PRED_LAST_RUN		6
/* a private stretch is counted to this many instructions at most */
#define JIT_RUN_MAX			255
/* the probe's register pattern */
#define JIT_PROBE_MUL			0x9e3779b9u
#define JIT_PROBE_SA_MUL		0x85ebca6bu
#define JIT_PROBE_PC			0x00100000u
#define JIT_PROBE_LINK			0x00200040u
#define JIT_PROBE_CODE_BASE		0x00300000u
#define JIT_PROBE_PHASE1		0x00400080u
#define JIT_PROBE_IDX			0x10u	/* the index registers' value */
/* the self-test's xorshift32 */
#define JIT_TEST_XS_A			13
#define JIT_TEST_XS_B			17
#define JIT_TEST_XS_C			5
/* test_value(): per byte, a flag for an edge value and which of them */
#define JIT_TEST_EDGE_BITS		4
#define JIT_TEST_EDGE_SHIFT		0
#define JIT_TEST_EDGE_FLAG		BIT(JIT_TEST_EDGE_SHIFT)
#define JIT_TEST_EDGE_PICK_SHIFT	1
#define JIT_TEST_EDGES			8
#define JIT_TEST_FLOAT_PICK_MASK	0x3u
#define JIT_TEST_FLOAT_STEPS		601u
#define JIT_TEST_FLOAT_DIV		510.0f
#define JIT_TEST_FLOAT_NEG_FLAG		0x80000000u
#define JIT_TEST_POOL			64	/* the random states a word is run from */
/* a USSE1 task's MOE state: moe_inc, moe_swz and moe_sel, four bytes each */
#define JIT_MOE_BYTES			12u
#define JIT_PERCENT			100.0
/* a USSE1 task's index registers, idx1 and idx2 (usse1.h) */
#define JIT_USSE1_IDX_FIRST		1
#define JIT_USSE1_IDXS			3
#define JIT_TEST_USSE1_SWZ_PICK_MASK	0x3u
#define JIT_TEST_USSE1_SEL_SHIFT	8
#define JIT_TEST_USSE1_INC_SHIFT	16
#define JIT_TEST_USSE1_INCS		5
#define JIT_TEST_USSE1_INC_MAX		2
#define JIT_TEST_USSE1_MOE_FLIP		0x40	/* an increment the pool never has */

static uint64_t field64(uint64_t w, unsigned int shift, unsigned int bits)
{
	return (w >> shift) & ((1ull << bits) - 1);
}

struct jit_slot;
typedef bool (*jit_fn)(struct sgxemu *e, struct sgxemu_task *t, const struct jit_slot *s);

/* word_info(): what a word does, for the quad's scheduling */
#define JIT_INFO_KNOWN_SHIFT		0
#define JIT_INFO_KNOWN_FLAG		BIT(JIT_INFO_KNOWN_SHIFT)
#define JIT_INFO_PRIVATE_SHIFT		1	/* touches its own task only, never fails or ends */
#define JIT_INFO_PRIVATE_FLAG		BIT(JIT_INFO_PRIVATE_SHIFT)
#define JIT_INFO_BRANCH_SHIFT		2	/* may go on elsewhere than the next word, or ends a run */
#define JIT_INFO_BRANCH_FLAG		BIT(JIT_INFO_BRANCH_SHIFT)
/*
 * private, and runs alike with the MOE's operand offsets set: no register operand they move,
 * or a limm into r (its handler moves it); usse2.c moe_offsets_run()
 */
#define JIT_INFO_MOE_SAFE_SHIFT		3
#define JIT_INFO_MOE_SAFE_FLAG		BIT(JIT_INFO_MOE_SAFE_SHIFT)
/* USSE1: may end its task ([end]) and do nothing else outside it; a run's last word, as a
 * branch is (PRIVATE says "never ends" of every other word) */
#define JIT_INFO_END_SHIFT		4
#define JIT_INFO_END_FLAG		BIT(JIT_INFO_END_SHIFT)

#define JIT_PLAN_LANES			4	/* a U8 vector's bytes */
/*
 * own_lowp_planned()'s, a lane each: each select's word, its flip and its shift, and the
 * lane's op; the lanes written, and what s1 is first flipped by
 */
struct jit_u8_plan {
	uint8_t w1[JIT_PLAN_LANES], w2[JIT_PLAN_LANES], x1[JIT_PLAN_LANES], x2[JIT_PLAN_LANES];
	uint8_t sh1[JIT_PLAN_LANES], sh2[JIT_PLAN_LANES], op[JIT_PLAN_LANES];
	uint8_t mask;
	uint32_t s1_flip;
};

struct jit_slot {
	jit_fn fn;			/* NULL: not decoded yet; the cache's own handler, or base */
	jit_fn base;			/* the interpreter's run of it */
	union {
		struct sgxemu_usse_form f;	/* usse2.c's decode, for the own handlers */
		struct {
			struct sgxemu_lowp_form lf;	/* or usse2_lowp.c's */
			struct jit_u8_plan plan;	/* and its plan */
		};
		struct sgxemu_float_form ff;	/* or usse2_float.c's */
	};
	uint64_t w;
	void *dec;			/* usse2.c's own decode of it, or NULL */
	uint8_t info;			/* JIT_INFO_* */
	uint32_t tflags;		/* sgxemu_usse2_time_flags() of the word */
	uint8_t run;			/* private instructions from here on (at least), 0 unknown */
	uint8_t run_moe;		/* the same, of JIT_INFO_MOE_SAFE_FLAG's words */
	bool moe_own;			/* fn runs it as base does with the MOE's offsets set */
	bool native_tried;		/* SGXEMU_JIT=2: its run has been compiled (or couldn't be) */
	jit_x86_stretch native;		/* and the host function for it, or NULL */
	bool native_moe_tried;		/* the same for run_moe, with the offsets set */
	jit_x86_stretch native_moe;
	uint8_t native_own;		/* the words of it written as host instructions, not calls */
	uint8_t native_moe_own;		/* the same of native_moe */
	uint8_t guard_misses;		/* USSE1: runs its MOE guard turned back since it was made */
};

struct jit_page {
	uint64_t key;
	uint32_t gen;			/* the epoch it was last checked in */
	uint32_t va;			/* the page's device address */
	uint64_t pa;			/* and its physical one */
	uint64_t tables[SGXEMU_MMU_LEVELS];	/* the directory and page table it was walked through */
	unsigned int lo, hi;		/* the slots read so far lie in [lo, hi) */
	uint64_t have[JIT_HAVE_WORDS];	/* which have their word */
	struct jit_slot slot[JIT_PAGE_SLOTS];
};

struct jit_info {
	uint64_t w;
	uint8_t info;			/* 0: empty */
};

struct jit_stats {
	uint64_t pages, checks, changed, epochs, flushes, decoded, cached, uncached;
	uint64_t probes, quads, stretches, stretch_insns, rounds, checked;
	uint64_t compiled, x86_resets, native_runs;
	uint64_t native_insns;		/* instructions run as host instructions, not calls */
	uint64_t alone_runs, alone_insns;	/* host functions run on a task alone, their words */
	uint64_t guard_misses;		/* USSE1 host functions their MOE guard turned back */
	uint64_t walks;
	uint64_t cls[JIT_CLASSES];	/* SGXEMU_JIT_STATS: instructions run from the cache, by class */
	uint64_t cls_base[JIT_CLASSES];	/* of those, the ones the interpreter ran */
};

/* the GPU's locks (usse2.c K_LOCK): a release may run in a private stretch */
struct jit_locks {
	uint32_t held;
	uint64_t quad[SGXEMU_LOCKS];
	uint32_t tasks[SGXEMU_LOCKS];
};

static void locks_take(const struct sgxemu *e, struct jit_locks *l)
{
	l->held = e->locks_held;
	memcpy(l->quad, e->lock_quad, sizeof(l->quad));
	memcpy(l->tasks, e->lock_tasks, sizeof(l->tasks));
}

static void locks_put(struct sgxemu *e, const struct jit_locks *l)
{
	e->locks_held = l->held;
	memcpy(e->lock_quad, l->quad, sizeof(l->quad));
	memcpy(e->lock_tasks, l->tasks, sizeof(l->tasks));
}

static bool locks_same(const struct jit_locks *a, const struct jit_locks *b)
{
	return a->held == b->held && !memcmp(a->quad, b->quad, sizeof(a->quad)) &&
	       !memcmp(a->tasks, b->tasks, sizeof(a->tasks));
}

/* SGXEMU_JIT_CHECK: what a quad's stretch may change */
struct jit_snap {
	struct sgxemu_task t[SGXEMU_JIT_QUAD_TASKS];
	struct jit_locks locks;
	uint32_t sa[JIT_REGS];
	struct sgxemu_stats stats;
	char err[SGXEMU_LOG_BYTES];
};

struct jit_tlb {
	uint64_t key;			/* the page, core and requestor; 0 empty */
	uint64_t pa;			/* the physical page */
	uint32_t gen;			/* the epoch it was walked in */
};

struct sgxemu_jit {
	int mode;
	bool usse1;			/* a USSE1 profile's: its words are usse1_jit.c's */
	const struct sgxemu *dev;	/* the device the cache is for */
	bool check, show_stats;
	uint32_t gen;
	struct jit_page *tab[JIT_TABLE_SLOTS];
	unsigned int npages;
	struct jit_page *last;		/* the page looked up last */
	uint64_t watch[JIT_WATCH_SLOTS];	/* page frame + 1; 0 is empty */
	unsigned int nwatch;
	struct jit_info info[JIT_INFO_SLOTS];
	unsigned int ninfo;
	struct sgxemu *probe;		/* word_info()'s scratch device */
	struct jit_snap *snap;		/* SGXEMU_JIT_CHECK's: before, the cache's, the interpreter's */
	struct jit_x86 *x86;		/* SGXEMU_JIT=2's back end, or NULL */
	struct jit_x86_op *x86_ops;	/* native_make()'s ops, JIT_RUN_MAX of them */
	struct jit_tlb tlb[JIT_TLB_SLOTS];
	struct jit_stats st;
};

#define JIT_SNAPS			3
/* a USSE1 host function its MOE guard turns back this many times is made again, for the
 * MOE state of the task at hand */
#define JIT_GUARD_MISSES_MAX		16

/* ---- the mode ------------------------------------------------------------ */

static int env_int(const char *name, int def)
{
	const char *s = getenv(name);

	if (!s || !*s)
		return def;
	return atoi(s);
}

static unsigned int hash64(uint64_t k, unsigned int shift)
{
	return (unsigned int)((k * JIT_HASH_MUL) >> (JIT_HASH_BITS - shift));
}

/* ---- the watched physical pages ---------------------------------------- */

static void watch_clear(struct sgxemu_jit *j)
{
	memset(j->watch, 0, sizeof(j->watch));
	j->nwatch = 0;
}

static void watch_add(struct sgxemu_jit *j, uint64_t pa)
{
	uint64_t k = (pa >> SGX_MMU_PAGE_SHIFT) + 1;
	unsigned int h = hash64(k, JIT_WATCH_SHIFT);

	for (;;) {
		if (j->watch[h] == k)
			return;
		if (!j->watch[h])
			break;
		h = (h + 1) & (JIT_WATCH_SLOTS - 1);
	}
	j->watch[h] = k;
	j->nwatch++;
}

static bool watched(const struct sgxemu_jit *j, uint64_t pa)
{
	uint64_t k = (pa >> SGX_MMU_PAGE_SHIFT) + 1;
	unsigned int h = hash64(k, JIT_WATCH_SHIFT);

	while (j->watch[h]) {
		if (j->watch[h] == k)
			return true;
		h = (h + 1) & (JIT_WATCH_SLOTS - 1);
	}
	return false;
}

/* ---- what a word does ------------------------------------------------------ */

/*
 * The forms that reach outside their task, whatever their fields: a sample (the texture
 * unit, the quad's coordinates), a derivative (the neighbors' registers), ld/st (memory),
 * emit (another unit), ldr/str (the registers), atst8 (the phase), depthf with a predicate or
 * [end] (the kill, the phase; usse2.c USSE_DEPTHF_*) and lock (another task may hold it: the
 * wait, and the quad's four instances sharing it, are in their order). Also two that may stop
 * on what their task holds, which a probe can't see: rlp (its predicate) and ima8 (a byte
 * past 255).
 *
 * Left to word_probe(), so private where it finds them so: release (a stretch holds no lock,
 * which reaches out, so its only lock words are releases, and those end the same in any
 * order: running them a task at a time leaves the locks as lock step does), smoa, smbo and
 * imo (the task's MOE offsets: each ends a private run, word_probe()), depthf with neither
 * (the pixel's depth, its task's own) and the visibility group's no-ops.
 */
static bool reaches_out(uint64_t w)
{
	unsigned int cls = (unsigned int)(w >> JIT_CLASS_SHIFT);

	switch (cls) {
	case JIT_CLASS_VAL_SMP:
	case JIT_CLASS_VAL_LD:
	case JIT_CLASS_VAL_ST:
	case JIT_CLASS_VAL_RLP:
	case JIT_CLASS_VAL_IMA8:
		return true;
	case JIT_CLASS_VAL_FALU: {
		unsigned int op = (unsigned int)field64(w, JIT_FALU_OP_SHIFT, JIT_FALU_OP_BITS);

		return op == JIT_FALU_OP_VAL_DSX || op == JIT_FALU_OP_VAL_DSY;
	}
	case JIT_CLASS_VAL_SPECIAL: {
		unsigned int op = (unsigned int)field64(w, JIT_OTHER_OP_SHIFT, JIT_OTHER_OP_BITS);
		struct sgxemu_usse_form f;
		bool known = sgxemu_usse_describe(w, &f);

		if (field64(w, JIT_SPECIAL_GROUP_SHIFT, JIT_SPECIAL_GROUP_BITS) ==
		    JIT_SPECIAL_GROUP_VAL_ATST8)
			return !known || !((f.kind == SGXEMU_USSE_FORM_DEPTHF && !f.pred && !f.end) ||
					   f.kind == SGXEMU_USSE_FORM_VIS_NOP);
		if (known && f.kind == SGXEMU_USSE_FORM_LOCK)
			return !f.release;
		return field64(w, JIT_OTHER_SHIFT, JIT_OTHER_BITS) == JIT_OTHER_VAL &&
		       (op == JIT_OTHER_OP_VAL_EMIT || op == JIT_OTHER_OP_VAL_CREG ||
			op == JIT_OTHER_OP_VAL_LOCK);
	}
	}
	return false;
}

static void probe_fill(struct sgxemu *pe, struct sgxemu_task *t, bool preds)
{
	static struct sgxemu_pixel dummy_pixel;

	memset(t, 0, sizeof(*t));
	if (pe->p->isa == SGXEMU_ISA_USSE1)
		sgxemu_usse1_task_init(t);
	for (unsigned int i = 0; i < JIT_REGS; i++) {
		t->r[i] = (i + 1) * JIT_PROBE_MUL;
		t->pa[i] = (i + 1) * JIT_PROBE_SA_MUL;
		pe->sa[0][i] = ~((i + 1) * JIT_PROBE_MUL);
	}
	/* written, so an indexed operand reaches its register and a write to sa shows */
	for (unsigned int i = 0; i < SGXEMU_IDX_REGS; i++)
		pe->idx[0][i] = JIT_PROBE_IDX;
	for (unsigned int i = 0; i < SGXEMU_USSE_OUTPUTS; i++)
		t->o[i] = (i + 1) * JIT_PROBE_SA_MUL ^ JIT_PROBE_MUL;
	for (unsigned int i = 0; i < SGXEMU_USSE_IREGS; i++)
		for (unsigned int l = 0; l < SGXEMU_USSE_IREG_LANES; l++)
			t->iv[i][l] = (i * SGXEMU_USSE_IREG_LANES + l + 1) * JIT_PROBE_MUL;
	for (unsigned int i = 0; i < JIT_PREDS; i++)
		t->p[i] = preds;
	t->pc = JIT_PROBE_PC;
	t->link = JIT_PROBE_LINK;
	t->code_base = JIT_PROBE_CODE_BASE;
	t->has_phase1 = true;
	t->phase1 = JIT_PROBE_PHASE1;
	/* a pixel task's: only a sample, emit or derivative looks behind it, and those reach out */
	t->pix = &dummy_pixel;
	memset(&pe->stats, 0, sizeof(pe->stats));
	pe->err[0] = 0;
}

/*
 * One run of @w on the scratch device: false if it failed, ended, or changed anything
 * outside its task but the instruction count. *@branch is set if it went on elsewhere.
 */
static bool probe_once(struct sgxemu *pe, uint64_t w, bool preds, bool *branch, bool *end)
{
	static struct sgxemu_task t;
	uint32_t sa[JIT_REGS], idx[SGXEMU_IDX_REGS];
	struct sgxemu_stats want;
	bool ran;

	probe_fill(pe, &t, preds);
	memcpy(sa, pe->sa[0], sizeof(sa));
	memcpy(idx, pe->idx[0], sizeof(idx));
	memset(&want, 0, sizeof(want));
	want.insns = 1;
	ran = pe->p->isa == SGXEMU_ISA_USSE1 ? sgxemu_usse1_exec(pe, &t, w) : sgxemu_usse_exec(pe, &t, w);
	if (t.failed || t.killed || pe->err[0])
		return false;
	/* a USSE1 word that ended its task and did nothing wrong: its [end] */
	if (!ran && pe->p->isa != SGXEMU_ISA_USSE1)
		return false;
	/* the float and lowp classes leave the count to usse2.c's exec(): it is always one */
	/* a write to an index register (usse2.c's destination bank 6) is the core's */
	if (memcmp(&pe->stats, &want, sizeof(want)) || memcmp(sa, pe->sa[0], sizeof(sa)) ||
	    memcmp(idx, pe->idx[0], sizeof(idx)))
		return false;
	if (!ran)
		*end = true;
	else if (t.pc != JIT_PROBE_PC + JIT_INSN_BYTES)
		*branch = true;
	return true;
}

static uint8_t word_probe(struct sgxemu_jit *j, uint64_t w)
{
	struct sgxemu_usse_form f;
	bool branch = false, end = false;
	uint8_t info;

	j->st.probes++;
	if (!j->probe || (j->usse1 ? sgxemu_usse1_reaches_out(w) : reaches_out(w)))
		return JIT_INFO_KNOWN_FLAG;
	/* every predicate true, then every one false: a predicated form runs and is skipped */
	if (!probe_once(j->probe, w, true, &branch, &end) ||
	    !probe_once(j->probe, w, false, &branch, &end))
		return JIT_INFO_KNOWN_FLAG;
	info = JIT_INFO_KNOWN_FLAG | JIT_INFO_PRIVATE_FLAG | (branch ? JIT_INFO_BRANCH_FLAG : 0) |
	       (end ? JIT_INFO_END_FLAG : 0);
	if (j->usse1 || !sgxemu_usse_describe(w, &f))
		return info;
	/*
	 * smoa, smbo and imo end a run: the words after one run under offsets the run was not
	 * chosen for (private_run())
	 */
	if (f.kind == SGXEMU_USSE_FORM_MOE_SET || f.kind == SGXEMU_USSE_FORM_MOE_ADD)
		info |= JIT_INFO_BRANCH_FLAG;
	if (f.moe_runs && !(f.kind == SGXEMU_USSE_FORM_LIMM && f.d.bank != SGXEMU_USSE_BANK_R))
		info |= JIT_INFO_MOE_SAFE_FLAG;
	return info;
}

static uint8_t word_info(struct sgxemu_jit *j, uint64_t w)
{
	unsigned int h = hash64(w, JIT_INFO_SHIFT);
	uint8_t info;

	while (j->info[h].info) {
		if (j->info[h].w == w)
			return j->info[h].info;
		h = (h + 1) & (JIT_INFO_SLOTS - 1);
	}
	info = word_probe(j, w);
	if (j->ninfo >= JIT_INFO_MAX) {
		memset(j->info, 0, sizeof(j->info));
		j->ninfo = 0;
		h = hash64(w, JIT_INFO_SHIFT);
	}
	j->info[h] = (struct jit_info){ w, info };
	j->ninfo++;
	return info;
}

/* ---- the pages ------------------------------------------------------------ */

static enum sgxemu_req task_req(const struct sgxemu_task *t)
{
	return t->pix ? SGXEMU_REQ_3D : t->ta ? SGXEMU_REQ_TA : SGXEMU_REQ_EDM;
}

static uint64_t page_key(const struct sgxemu_task *t)
{
	return (uint64_t)(t->pc & SGX_MMU_ADDR_MASK) | (uint64_t)t->core << JIT_KEY_CORE_SHIFT |
	       (uint64_t)task_req(t) << JIT_KEY_REQ_SHIFT | JIT_KEY_USED_FLAG;
}

static void slot_forget(struct jit_slot *s)
{
	s->fn = NULL;
	free(s->dec);
	s->dec = NULL;
	s->info = 0;
	s->run = 0;
	s->run_moe = 0;
	s->moe_own = false;
	s->native = NULL;
	s->native_tried = false;
	s->native_moe = NULL;
	s->native_moe_tried = false;
}

static void page_forget(struct jit_page *p)
{
	memset(p->have, 0, sizeof(p->have));
	p->lo = JIT_PAGE_SLOTS;
	p->hi = 0;
	for (unsigned int i = 0; i < JIT_PAGE_SLOTS; i++)
		slot_forget(&p->slot[i]);
}

static void flush_all(struct sgxemu_jit *j)
{
	for (unsigned int i = 0; i < JIT_TABLE_SLOTS; i++) {
		if (j->tab[i])
			page_forget(j->tab[i]);
		free(j->tab[i]);
		j->tab[i] = NULL;
	}
	j->npages = 0;
	j->last = NULL;
	j->st.flushes++;
}

static bool has_word(const struct jit_page *p, unsigned int i)
{
	return (p->have[i / JIT_HAVE_WORD_BITS] >> (i % JIT_HAVE_WORD_BITS)) & 1;
}

static uint64_t word_of(const uint8_t *b)
{
	uint64_t w = 0;

	for (int i = JIT_INSN_BYTES - 1; i >= 0; i--)
		w = w << JIT_BYTE_BITS | b[i];
	return w;
}

/*
 * The page's walk made again and its words read again (a new epoch): false if the page
 * can't be used now (the MMU is bypassed, or the walk or the read fails).
 */
static bool page_check(struct sgxemu *e, struct sgxemu_jit *j, struct jit_page *p,
		       unsigned int core, enum sgxemu_req req)
{
	uint64_t pa, tables[SGXEMU_MMU_LEVELS];

	j->st.checks++;
	if (sgxemu_mmu_bypassed(e, core) || !e->host.dma_read ||
	    sgxemu_mmu_walk(e, core, req, p->va, &pa, tables))
		return false;
	if (pa != p->pa || memcmp(tables, p->tables, sizeof(tables))) {
		p->pa = pa;
		memcpy(p->tables, tables, sizeof(tables));
		if (p->lo < p->hi)
			j->st.changed++;
		page_forget(p);
	} else if (p->lo < p->hi) {
		uint8_t buf[SGX_MMU_PAGE_BYTES];
		size_t n = (size_t)(p->hi - p->lo) * JIT_INSN_BYTES;
		bool same = true;

		if (e->host.dma_read(e->host.opaque, p->pa + (uint64_t)p->lo * JIT_INSN_BYTES, buf,
				     n)) {
			page_forget(p);
		} else {
			for (unsigned int i = p->lo; i < p->hi && same; i++)
				if (has_word(p, i) &&
				    word_of(buf + (size_t)(i - p->lo) * JIT_INSN_BYTES) != p->slot[i].w)
					same = false;
			if (!same) {
				page_forget(p);
				j->st.changed++;
			}
		}
	}
	if (j->nwatch + 1 + SGXEMU_MMU_LEVELS > JIT_WATCH_MAX) {
		/* the set is full: every other page is checked again, and it starts over */
		j->gen++;
		j->st.epochs++;
		watch_clear(j);
	}
	p->gen = j->gen;
	watch_add(j, p->pa);
	for (unsigned int l = 0; l < SGXEMU_MMU_LEVELS; l++)
		watch_add(j, p->tables[l]);
	return true;
}

static struct jit_page *page_find(struct sgxemu *e, struct sgxemu_jit *j, const struct sgxemu_task *t)
{
	uint64_t key = page_key(t);
	unsigned int h = hash64(key, JIT_TABLE_SHIFT);
	struct jit_page *p;

	while ((p = j->tab[h]) && p->key != key)
		h = (h + 1) & (JIT_TABLE_SLOTS - 1);
	if (!p) {
		if (j->npages >= JIT_PAGES_MAX) {
			flush_all(j);
			h = hash64(key, JIT_TABLE_SHIFT);
		}
		p = calloc(1, sizeof(*p));
		if (!p)
			return NULL;
		p->key = key;
		p->va = t->pc & SGX_MMU_ADDR_MASK;
		page_forget(p);
		p->gen = j->gen - 1;
		j->tab[h] = p;
		j->npages++;
		j->st.pages++;
	}
	if (p->gen != j->gen && !page_check(e, j, p, t->core, task_req(t)))
		return NULL;
	j->last = p;
	return p;
}

static struct jit_page *page_get(struct sgxemu *e, struct sgxemu_jit *j, const struct sgxemu_task *t)
{
	struct jit_page *p = j->last;

	if (p && p->key == page_key(t) && p->gen == j->gen)
		return p;
	return page_find(e, j, t);
}

/* ---- the translations ------------------------------------------------------ */

/*
 * The MMU's walks, kept for the epoch: a walk reads the directory and the page table
 * from memory, and both are watched, so the model writing either ends the epoch as for
 * a code page; anything else that could change a walk (the window, the host between
 * runs) ends it already.
 */
int sgxemu_jit_translate(struct sgxemu *e, unsigned int core, unsigned int req, uint32_t va,
			 uint64_t *pa)
{
	struct sgxemu_jit *j = e->jit;
	uint64_t key = (uint64_t)(va & SGX_MMU_ADDR_MASK) | (uint64_t)core << JIT_KEY_CORE_SHIFT |
		       (uint64_t)req << JIT_KEY_REQ_SHIFT | JIT_KEY_USED_FLAG;
	struct jit_tlb *ent = &j->tlb[hash64(key, JIT_TLB_SHIFT)];
	uint64_t tables[SGXEMU_MMU_LEVELS], walked;

	if (ent->key == key && ent->gen == j->gen) {
		*pa = ent->pa | (va & (SGX_MMU_PAGE_BYTES - 1));
		return 0;
	}
	if (sgxemu_mmu_walk(e, core, req, va, &walked, tables))
		return -1;
	if (j->nwatch + SGXEMU_MMU_LEVELS > JIT_WATCH_MAX) {
		j->gen++;
		j->st.epochs++;
		watch_clear(j);
	}
	for (unsigned int l = 0; l < SGXEMU_MMU_LEVELS; l++)
		watch_add(j, tables[l]);
	ent->key = key;
	ent->pa = walked & ~(uint64_t)(SGX_MMU_PAGE_BYTES - 1);
	ent->gen = j->gen;
	j->st.walks++;
	*pa = walked;
	return 0;
}

/* ---- the handlers --------------------------------------------------------- */

/* a float or lowp word: their exec() of the kept word */
static bool run_interp(struct sgxemu *e, struct sgxemu_task *t, const struct jit_slot *s)
{
	return sgxemu_usse_exec(e, t, s->w);
}

/* one of usse2.c's own classes, decoded once */
static bool run_predecoded(struct sgxemu *e, struct sgxemu_task *t, const struct jit_slot *s)
{
	return sgxemu_usse_exec_predecoded(e, t, s->w, s->dec);
}

/* ---- the cache's own handlers ---------------------------------------------- */

/*
 * The forms of usse2.c's own classes the cache runs itself, from usse2.c's decode of the
 * word (sgxemu_usse_describe()): each does what usse2.c's exec() does with it, and is
 * chosen only where that can't fail or end the task (choose_own()).
 */
#define JIT_SHIFT_MAX			32
#define JIT_SIGN32_SHIFT		31

/* the counts each own handler keeps as usse2.c's exec_insn() keeps them */
static inline void own_count(struct sgxemu *e, struct sgxemu_task *t, const struct jit_slot *s)
{
	e->stats.insns++;
	sgxemu_time_word(t, s->tflags);
}

static bool pred_holds(const struct sgxemu_task *t, unsigned int p)
{
	switch (p) {
	case 0:
		return true;
	case 1: case 2: case 3: case 4:
		return t->p[p - 1];
	case 5:
		return !t->p[0];
	case 6:
		return !t->p[1];
	}
	return false;	/* pn: never chosen */
}

static uint32_t opnd_get(const struct sgxemu *e, const struct sgxemu_task *t,
			 struct sgxemu_usse_opnd o, unsigned int i)
{
	switch (o.bank) {
	case SGXEMU_USSE_BANK_R:
		return t->r[(o.num + i) % JIT_REGS];
	case SGXEMU_USSE_BANK_O:
		return t->o[(o.num + i) % SGXEMU_USSE_OUTPUTS];
	case SGXEMU_USSE_BANK_PA:
		return t->pa[(o.num + i) % JIT_REGS];
	case SGXEMU_USSE_BANK_SA:
		return e->sa[t->core][(o.num + i) % JIT_REGS];
	}
	return o.num;	/* an immediate: a repeat doesn't step it */
}

static void opnd_put(struct sgxemu *e, struct sgxemu_task *t, struct sgxemu_usse_opnd o,
		     unsigned int i, uint32_t v)
{
	switch (o.bank) {
	case SGXEMU_USSE_BANK_R:
		t->r[(o.num + i) % JIT_REGS] = v;
		t->dirty |= sgxemu_task_dirty_r((o.num + i) % JIT_REGS);
		break;
	case SGXEMU_USSE_BANK_O:
		t->o[(o.num + i) % SGXEMU_USSE_OUTPUTS] = v;
		t->dirty |= sgxemu_task_dirty_o((o.num + i) % SGXEMU_USSE_OUTPUTS);
		break;
	case SGXEMU_USSE_BANK_PA:
		t->pa[(o.num + i) % JIT_REGS] = v;
		t->dirty |= sgxemu_task_dirty_pa((o.num + i) % JIT_REGS);
		break;
	case SGXEMU_USSE_BANK_SA:
		e->sa[t->core][(o.num + i) % JIT_REGS] = v;
		break;
	}
}

static uint32_t rotl32(uint32_t v, unsigned int r)
{
	r %= JIT_SHIFT_MAX;
	return r ? v << r | v >> (JIT_SHIFT_MAX - r) : v;
}

static uint32_t bitwise_op(unsigned int op, uint32_t a, uint32_t b)
{
	switch (op) {
	case SGXEMU_USSE_BW_AND: return a & b;
	case SGXEMU_USSE_BW_OR: return a | b;
	case SGXEMU_USSE_BW_XOR: return a ^ b;
	case SGXEMU_USSE_BW_SHL: return b >= JIT_SHIFT_MAX ? 0 : a << b;
	case SGXEMU_USSE_BW_SHR: return b >= JIT_SHIFT_MAX ? 0 : a >> b;
	case SGXEMU_USSE_BW_ROL: return rotl32(a, b);
	case SGXEMU_USSE_BW_ASR:
		return (uint32_t)((int32_t)a >> (b >= JIT_SHIFT_MAX ? JIT_SIGN32_SHIFT : b));
	}
	return 0;
}

/*
 * limm with the MOE's offsets set (usse2.c moe_offsets()): the destination offset moves an r
 * destination; on another bank the interpreter stops the task
 */
static __attribute__((noinline)) bool own_limm_moe(struct sgxemu *e, struct sgxemu_task *t,
						   const struct jit_slot *s)
{
	struct sgxemu_usse_opnd d = s->f.d;
	int16_t off = t->moe_off[SGXEMU_MOE_DST];
	bool on = pred_holds(t, s->f.pred);

	if (on && off && d.bank != SGXEMU_USSE_BANK_R)
		return s->base(e, t, s);
	own_count(e, t, s);
	if (on) {
		d.num += (uint32_t)(int32_t)off;
		opnd_put(e, t, d, 0, s->f.imm);
		if (s->f.end)
			return false;
	}
	t->pc += JIT_INSN_BYTES;
	return true;
}

static bool own_limm(struct sgxemu *e, struct sgxemu_task *t, const struct jit_slot *s)
{
	if (t->moe_off_on)
		return own_limm_moe(e, t, s);
	own_count(e, t, s);
	if (pred_holds(t, s->f.pred)) {
		opnd_put(e, t, s->f.d, 0, s->f.imm);
		if (s->f.end)
			return false;
	}
	t->pc += JIT_INSN_BYTES;
	return true;
}

static bool own_bitwise(struct sgxemu *e, struct sgxemu_task *t, const struct jit_slot *s)
{
	const struct sgxemu_usse_form *f = &s->f;

	own_count(e, t, s);
	if (pred_holds(t, f->pred)) {
		for (unsigned int i = 0; i <= f->rpt; i++) {
			uint32_t x = opnd_get(e, t, f->s1, i), y = opnd_get(e, t, f->s2, i);

			if (f->s2.bank == SGXEMU_USSE_BANK_IMM)
				y = rotl32(y, f->rot);
			if (f->inv)
				y = ~y;
			opnd_put(e, t, f->d, i, bitwise_op(f->op, x, y));
		}
		if (f->end)
			return false;
	}
	t->pc += JIT_INSN_BYTES;
	return true;
}

/* nop, wdf and idf: nothing to do in the model */
static bool own_nothing(struct sgxemu *e, struct sgxemu_task *t, const struct jit_slot *s)
{
	own_count(e, t, s);
	t->pc += JIT_INSN_BYTES;
	return true;
}

static bool own_fa44(struct sgxemu *e, struct sgxemu_task *t, const struct jit_slot *s)
{
	own_count(e, t, s);
	t->ran_fa44 = true;
	t->pc += JIT_INSN_BYTES;
	return true;
}

static bool own_phas(struct sgxemu *e, struct sgxemu_task *t, const struct jit_slot *s)
{
	own_count(e, t, s);
	t->phase1 = t->code_base + s->f.imm * JIT_INSN_BYTES;
	t->has_phase1 = true;
	t->pc += JIT_INSN_BYTES;
	return true;
}

static bool own_branch(struct sgxemu *e, struct sgxemu_task *t, const struct jit_slot *s)
{
	const struct sgxemu_usse_form *f = &s->f;
	uint32_t next = t->pc + JIT_INSN_BYTES;

	own_count(e, t, s);
	if (f->pred ? sgxemu_branch_taken(t, pred_holds(t, f->pred)) : true) {
		switch (f->kind) {
		case SGXEMU_USSE_FORM_BR:
			if (f->link)
				t->link = next;
			next = t->pc + (uint32_t)f->target * JIT_INSN_BYTES;
			break;
		case SGXEMU_USSE_FORM_BA:
			if (f->link)
				t->link = next;
			next = t->code_base + (uint32_t)f->target * JIT_INSN_BYTES;
			break;
		default:	/* lapc */
			next = t->link;
			break;
		}
	}
	t->pc = next;
	return true;
}

/* ---- the SGX545's instructions (usse2.c K_LOCK .. K_RLP, K_DEPTHF) ------------ */

#define JIT_LOCKS_MAX			(SGXEMU_LOCKS - 1)
#define JIT_PREDS_MASK			(JIT_PREDS - 1)
#define JIT_BYTE_LANES			4
#define JIT_BYTE_BITS_EACH		8
#define JIT_BYTE_MAX			0xffu
#define JIT_ADIFSUM_SRC0_MASK		0xffffu	/* usse2.c USSE_ADIFSUM_SRC0_MASK */
#define JIT_SUBWORD_BYTES_MAX		2	/* ld/st's byte and halfword sizes */
#define JIT_RLP_SHIFT			1

/* lock #n or release #n: usse2.c's own wait and sharing (sgxemu_usse_lock_op()) */
static bool own_lock(struct sgxemu *e, struct sgxemu_task *t, const struct jit_slot *s)
{
	own_count(e, t, s);
	if (!sgxemu_usse_lock_op(e, t, s->f.imm, s->f.release))
		return false;
	t->pc += JIT_INSN_BYTES;
	return true;
}

/* smoa and smbo set the MOE's offsets, imo adds to them (usse2.c moe_offsets_set()) */
static bool own_moe_set(struct sgxemu *e, struct sgxemu_task *t, const struct jit_slot *s)
{
	bool add = s->f.kind == SGXEMU_USSE_FORM_MOE_ADD;

	own_count(e, t, s);
	t->moe_off_on = false;
	for (unsigned int k = 0; k < SGXEMU_MOE_OPERANDS; k++) {
		t->moe_off[k] = add ? (int16_t)(t->moe_off[k] + s->f.moe_val[k]) : s->f.moe_val[k];
		if (t->moe_off[k])
			t->moe_off_on = true;
	}
	t->pc += JIT_INSN_BYTES;
	return true;
}

/*
 * depthf (usse2.c K_DEPTHF): a false predicate kills the pixel; else pa's value is the pixel's
 * depth, which sgx544_3d.c's deferred depth update takes from the task as it takes the
 * interpreter's, and [end] goes on at phase 1. Where no phas.i named phase 1, the interpreter
 * stops the task.
 */
static bool own_depthf(struct sgxemu *e, struct sgxemu_task *t, const struct jit_slot *s)
{
	bool on = pred_holds(t, s->f.pred);

	if (on && s->f.end && !t->has_phase1)
		return s->base(e, t, s);
	own_count(e, t, s);
	if (!on) {
		t->killed = true;
		return false;
	}
	t->depth_out = true;
	t->depth_raw = opnd_get(e, t, s->f.s0, 0);
	t->pc = s->f.end ? t->phase1 : t->pc + JIT_INSN_BYTES;
	return true;
}

/*
 * a byte or halfword ld/st with an immediate offset, no repeat or increment (usse2.c
 * ldst_sub()); usse2.c counts the memory operation and makes the access
 */
static bool own_ldst_sub(struct sgxemu *e, struct sgxemu_task *t, const struct jit_slot *s)
{
	const struct sgxemu_usse_form *f = &s->f;
	bool ld = f->kind == SGXEMU_USSE_FORM_LD;

	own_count(e, t, s);
	/* usse2.c exec_insn(): a store with skipinv does nothing in a quad's uncovered pixel */
	if (!ld && f->skipinv && t->quad && !t->quad->covered[t->quad_idx]) {
		t->pc += JIT_INSN_BYTES;
		return true;
	}
	if (pred_holds(t, f->pred)) {
		uint32_t base = opnd_get(e, t, f->s0, 0), v = 0;

		if (!sgxemu_usse_mem_op(e, t))
			return false;
		if (!ld)
			v = opnd_get(e, t, f->s2, 0);
		if (!sgxemu_usse_sub_access(e, t, ld, base, f->s1.num, f->moe, f->size, &v))
			return false;
		if (ld)
			opnd_put(e, t, f->d, 0, v);
	}
	t->pc += JIT_INSN_BYTES;
	return true;
}

static unsigned int byte_of(uint32_t v, unsigned int i)
{
	return (v >> (JIT_BYTE_BITS_EACH * i)) & JIT_BYTE_MAX;
}

static unsigned int byte_diff(unsigned int a, unsigned int b)
{
	return a > b ? a - b : b - a;
}

/*
 * ima8, adif and adifsum (usse2.c byteop()): an ima8 byte past 255 stops the task in the
 * interpreter, which runs that word
 */
static bool own_byteop(struct sgxemu *e, struct sgxemu_task *t, const struct jit_slot *s)
{
	const struct sgxemu_usse_form *f = &s->f;
	uint32_t a, b, c, v = 0;

	if (!pred_holds(t, f->pred)) {
		own_count(e, t, s);
		t->pc += JIT_INSN_BYTES;
		return true;
	}
	a = f->kind == SGXEMU_USSE_FORM_ADIF ? 0 : opnd_get(e, t, f->s0, 0);
	b = opnd_get(e, t, f->s1, 0);
	c = opnd_get(e, t, f->s2, 0);
	for (unsigned int i = 0; i < JIT_BYTE_LANES; i++) {
		unsigned int x = byte_of(a, i), y = byte_of(b, i), z = byte_of(c, i), r;

		switch (f->kind) {
		case SGXEMU_USSE_FORM_IMA8:
			r = x + y * z;
			if (r > JIT_BYTE_MAX)
				return s->base(e, t, s);
			v |= r << (JIT_BYTE_BITS_EACH * i);
			break;
		case SGXEMU_USSE_FORM_ADIF:
			v |= byte_diff(y, z) << (JIT_BYTE_BITS_EACH * i);
			break;
		default:	/* adifsum */
			v += byte_diff(y, z);
			break;
		}
	}
	if (f->kind == SGXEMU_USSE_FORM_ADIFSUM)
		v += a & JIT_ADIFSUM_SRC0_MASK;
	own_count(e, t, s);
	opnd_put(e, t, f->d, 0, v);
	t->pc += JIT_INSN_BYTES;
	return true;
}

/* rlp (usse2.c rlp()): its predicate set stops the task in the interpreter, which runs it */
static bool own_rlp(struct sgxemu *e, struct sgxemu_task *t, const struct jit_slot *s)
{
	const struct sgxemu_usse_form *f = &s->f;
	bool on = pred_holds(t, f->pred);

	if (on && t->p[f->pdst & JIT_PREDS_MASK])
		return s->base(e, t, s);
	own_count(e, t, s);
	for (unsigned int i = 0; on && i <= f->rpt; i++)
		opnd_put(e, t, f->d, i, opnd_get(e, t, f->s1, i) << JIT_RLP_SHIFT);
	t->pc += JIT_INSN_BYTES;
	return true;
}

/*
 * A float or lowp word: what usse2.c's exec() does with a word its decode doesn't know,
 * without the decode (usse2.c's exec_insn(), K_UNKNOWN).
 */
static bool own_float(struct sgxemu *e, struct sgxemu_task *t, const struct jit_slot *s)
{
	uint32_t next = t->pc + JIT_INSN_BYTES;
	int f;

	own_count(e, t, s);
	f = sgxemu_usse2_float_exec(e, t, s->w);
	if (f == SGXEMU_FLOAT_RAN) {
		t->pc = next;
		return true;
	}
	if (f == SGXEMU_FLOAT_ENDED)
		return false;
	if (f == SGXEMU_FLOAT_FAILED)
		return sgxemu_usse_stall(e, t, "a float-class instruction the model can't run");
	f = sgxemu_usse2_lowp_exec(e, t, s->w);
	if (f == SGXEMU_LOWP_RAN) {
		t->pc = next;
		return true;
	}
	if (f == SGXEMU_LOWP_ENDED)
		return false;
	if (f == SGXEMU_LOWP_FAILED)
		return sgxemu_usse_stall(e, t, "a lowp-class instruction the model can't run");
	e->stats.unknown_insns++;
	sgxemu_fail(e, "unknown instruction %08x %08x at 0x%08x", (uint32_t)s->w,
		    (uint32_t)(s->w >> JIT_WORD_HIGH_SHIFT), t->pc);
	return sgxemu_usse_stall(e, t, "unknown instruction");
}

/*
 * sop2 and sopwm, the U8 blends (usse2_lowp.c's exec_sop2() and exec_sopwm()), from its
 * describe of the word; chosen only where none of the word's fields is one its exec()
 * refuses (choose_lowp()).
 */
#define JIT_U8_BITS			8
#define JIT_U8_MAX			0xffu
#define JIT_U8_MUL_HALF			127u	/* usse2_lowp.c's lowp_mul(): round to nearest */
#define JIT_U8_LANES			4
#define JIT_U8_ALPHA_LANE		3
#define JIT_U8_COLOR_LANES_MASK	0x7u
#define JIT_U8_ALPHA_LANE_FLAG		0x8u

static unsigned int u8_of(uint32_t v, unsigned int lane)
{
	return (v >> (lane * JIT_U8_BITS)) & JIT_U8_MAX;
}

static uint32_t u8_set(uint32_t v, unsigned int lane, unsigned int b)
{
	unsigned int shift = lane * JIT_U8_BITS;

	return (v & ~(JIT_U8_MAX << shift)) | (uint32_t)b << shift;
}

static unsigned int u8_mul(unsigned int a, unsigned int b)
{
	return (a * b + JIT_U8_MUL_HALF) / JIT_U8_MAX;
}

static unsigned int u8_sel(struct sgxemu_lowp_sel_form s, uint32_t s1, uint32_t s2,
			   unsigned int lane)
{
	unsigned int v = 0, a, b;

	switch (s.sel) {
	case SGXEMU_LOWP_SEL_ONE:
		v = JIT_U8_MAX;
		break;
	case SGXEMU_LOWP_SEL_S1:
		v = u8_of(s1, lane);
		break;
	case SGXEMU_LOWP_SEL_S2:
		v = u8_of(s2, lane);
		break;
	case SGXEMU_LOWP_SEL_S1A:
		v = u8_of(s1, JIT_U8_ALPHA_LANE);
		break;
	case SGXEMU_LOWP_SEL_S2A:
		v = u8_of(s2, JIT_U8_ALPHA_LANE);
		break;
	case SGXEMU_LOWP_SEL_ASAT:
		a = u8_of(s1, JIT_U8_ALPHA_LANE);
		b = JIT_U8_MAX - u8_of(s2, JIT_U8_ALPHA_LANE);
		v = a < b ? a : b;
		break;
	}
	return s.comp ? JIT_U8_MAX - v : v;
}

static unsigned int u8_op(uint8_t op, unsigned int a, unsigned int b)
{
	switch (op) {
	case SGXEMU_LOWP_OP_ADD:
		return a + b > JIT_U8_MAX ? JIT_U8_MAX : a + b;
	case SGXEMU_LOWP_OP_SUB:
		return a > b ? a - b : 0;
	case SGXEMU_LOWP_OP_MIN:
		return a < b ? a : b;
	}
	return a > b ? a : b;	/* max */
}

static bool own_sopwm(struct sgxemu *e, struct sgxemu_task *t, const struct jit_slot *s)
{
	const struct sgxemu_lowp_form *f = &s->lf;

	own_count(e, t, s);
	if (pred_holds(t, f->pred)) {
		uint32_t s1 = opnd_get(e, t, f->s1, 0), s2 = opnd_get(e, t, f->s2, 0);
		uint32_t out = opnd_get(e, t, f->d, 0);

		for (unsigned int i = 0; i < JIT_U8_LANES; i++) {
			if (!(f->mask & BIT(i)))
				continue;
			out = u8_set(out, i,
				     u8_op(i == JIT_U8_ALPHA_LANE ? f->aop : f->cop,
					   u8_mul(u8_of(s1, i), u8_sel(f->c1, s1, s2, i)),
					   u8_mul(u8_of(s2, i), u8_sel(f->c2, s1, s2, i))));
		}
		opnd_put(e, t, f->d, 0, out);
	}
	/* usse2_lowp.c: h18 ends the task, whether the predicate held or not */
	if (f->end)
		return false;
	t->pc += JIT_INSN_BYTES;
	return true;
}

static bool own_sop2(struct sgxemu *e, struct sgxemu_task *t, const struct jit_slot *s)
{
	const struct sgxemu_lowp_form *f = &s->lf;

	own_count(e, t, s);
	if (pred_holds(t, f->pred)) {
		uint32_t s1 = opnd_get(e, t, f->s1, 0), s2 = opnd_get(e, t, f->s2, 0), out = 0;
		unsigned int a1, a2;

		for (unsigned int i = 0; f->cs1c && i < JIT_U8_ALPHA_LANE; i++)
			s1 = u8_set(s1, i, JIT_U8_MAX - u8_of(s1, i));
		if (f->as1c)
			s1 = u8_set(s1, JIT_U8_ALPHA_LANE, JIT_U8_MAX - u8_of(s1, JIT_U8_ALPHA_LANE));
		for (unsigned int i = 0; i < JIT_U8_ALPHA_LANE; i++)
			out = u8_set(out, i,
				     u8_op(f->cop, u8_mul(u8_of(s1, i), u8_sel(f->c1, s1, s2, i)),
					   u8_mul(u8_of(s2, i), u8_sel(f->c2, s1, s2, i))));
		a1 = u8_sel(f->a1, s1, s2, JIT_U8_ALPHA_LANE);
		a2 = u8_sel(f->a2, s1, s2, JIT_U8_ALPHA_LANE);
		out = u8_set(out, JIT_U8_ALPHA_LANE,
			     u8_op(f->aop, u8_mul(u8_of(s1, JIT_U8_ALPHA_LANE), a1),
				   u8_mul(u8_of(s2, JIT_U8_ALPHA_LANE), a2)));
		opnd_put(e, t, f->d, 0, out);
	}
	if (f->end)
		return false;
	t->pc += JIT_INSN_BYTES;
	return true;
}

/*
 * a float-class word kept as usse2_float.c decoded it: own_float() without the decode,
 * the run the interpreter's own
 */
static bool own_float_form(struct sgxemu *e, struct sgxemu_task *t, const struct jit_slot *s)
{
	uint32_t next = t->pc + JIT_INSN_BYTES;
	int f;

	own_count(e, t, s);
	f = sgxemu_usse2_float_run(e, t, &s->ff);
	if (f == SGXEMU_FLOAT_RAN) {
		t->pc = next;
		return true;
	}
	if (f == SGXEMU_FLOAT_ENDED)
		return false;
	return sgxemu_usse_stall(e, t, "a float-class instruction the model can't run");
}

/*
 * sopwm and sop2 with no asat select, planned once: each lane's select is a byte of zero,
 * s1 or s2 at a fixed shift, exclusive-or 0xff where complemented (255 - v for a byte),
 * and one is zero flipped. sop2's complemented s1 is s1 exclusive-or a mask.
 */
#define JIT_PLAN_ZERO			0
#define JIT_PLAN_S1			1
#define JIT_PLAN_S2			2
#define JIT_PLAN_WORDS			3
#define JIT_PLAN_COLOR_MASK		0x00ffffffu	/* lanes 0-2 */
#define JIT_PLAN_ALPHA_MASK		0xff000000u	/* lane 3 */

static void plan_sel(struct sgxemu_lowp_sel_form sel, unsigned int i, uint8_t *word,
		     uint8_t *flip, uint8_t *sh)
{
	*flip = sel.comp ? JIT_U8_MAX : 0;
	*word = JIT_PLAN_ZERO;
	*sh = 0;
	switch (sel.sel) {
	case SGXEMU_LOWP_SEL_S1:
	case SGXEMU_LOWP_SEL_S2:
		*sh = (uint8_t)(i * JIT_U8_BITS);
		break;
	case SGXEMU_LOWP_SEL_S1A:
	case SGXEMU_LOWP_SEL_S2A:
		*sh = JIT_U8_ALPHA_LANE * JIT_U8_BITS;
		break;
	case SGXEMU_LOWP_SEL_ONE:
		*flip ^= JIT_U8_MAX;
		break;
	default:	/* zero */
		break;
	}
	if (sel.sel == SGXEMU_LOWP_SEL_S1 || sel.sel == SGXEMU_LOWP_SEL_S1A)
		*word = JIT_PLAN_S1;
	else if (sel.sel == SGXEMU_LOWP_SEL_S2 || sel.sel == SGXEMU_LOWP_SEL_S2A)
		*word = JIT_PLAN_S2;
}

static bool plan_lowp(struct jit_slot *s)
{
	const struct sgxemu_lowp_form *f = &s->lf;
	struct jit_u8_plan *p = &s->plan;
	bool sop2 = f->kind == SGXEMU_LOWP_FORM_SOP2;

	if (f->c1.sel == SGXEMU_LOWP_SEL_ASAT || f->c2.sel == SGXEMU_LOWP_SEL_ASAT ||
	    (sop2 && (f->a1.sel == SGXEMU_LOWP_SEL_ASAT || f->a2.sel == SGXEMU_LOWP_SEL_ASAT)))
		return false;
	for (unsigned int i = 0; i < JIT_PLAN_LANES; i++) {
		bool alpha = sop2 && i == JIT_U8_ALPHA_LANE;

		plan_sel(alpha ? f->a1 : f->c1, i, &p->w1[i], &p->x1[i], &p->sh1[i]);
		plan_sel(alpha ? f->a2 : f->c2, i, &p->w2[i], &p->x2[i], &p->sh2[i]);
		p->op[i] = i == JIT_U8_ALPHA_LANE ? f->aop : f->cop;
	}
	p->mask = sop2 ? (uint8_t)GENMASK(JIT_PLAN_LANES - 1, 0) : f->mask;
	p->s1_flip = (sop2 && f->cs1c ? JIT_PLAN_COLOR_MASK : 0) |
		     (sop2 && f->as1c ? JIT_PLAN_ALPHA_MASK : 0);
	return true;
}

static bool own_lowp_planned(struct sgxemu *e, struct sgxemu_task *t, const struct jit_slot *s)
{
	const struct sgxemu_lowp_form *f = &s->lf;
	const struct jit_u8_plan *p = &s->plan;

	own_count(e, t, s);
	if (pred_holds(t, f->pred)) {
		uint32_t v[JIT_PLAN_WORDS] = { 0, opnd_get(e, t, f->s1, 0) ^ p->s1_flip,
					       opnd_get(e, t, f->s2, 0) };
		uint32_t out = f->kind == SGXEMU_LOWP_FORM_SOP2 ? 0 : opnd_get(e, t, f->d, 0);

		for (unsigned int i = 0; i < JIT_PLAN_LANES; i++) {
			unsigned int c1, c2;

			if (!(p->mask & BIT(i)))
				continue;
			c1 = ((v[p->w1[i]] >> p->sh1[i]) & JIT_U8_MAX) ^ p->x1[i];
			c2 = ((v[p->w2[i]] >> p->sh2[i]) & JIT_U8_MAX) ^ p->x2[i];
			out = u8_set(out, i, u8_op(p->op[i], u8_mul(u8_of(v[JIT_PLAN_S1], i), c1),
						   u8_mul(u8_of(v[JIT_PLAN_S2], i), c2)));
		}
		opnd_put(e, t, f->d, 0, out);
	}
	if (f->end)
		return false;
	t->pc += JIT_INSN_BYTES;
	return true;
}

static bool reg_bank(uint8_t bank)
{
	return bank == SGXEMU_USSE_BANK_R || bank == SGXEMU_USSE_BANK_O ||
	       bank == SGXEMU_USSE_BANK_PA || bank == SGXEMU_USSE_BANK_SA;
}

/* a destination an own handler writes as usse2.c's wr() does: not sa (an event task's is dropped) */
static bool own_dest(uint8_t bank)
{
	return bank == SGXEMU_USSE_BANK_R || bank == SGXEMU_USSE_BANK_O || bank == SGXEMU_USSE_BANK_PA;
}

static bool src_bank(uint8_t bank)
{
	return reg_bank(bank) || bank == SGXEMU_USSE_BANK_IMM;
}

/* sop2's or sopwm's own handler, or NULL where its exec() could refuse the word */
static jit_fn choose_lowp(struct jit_slot *s)
{
	const struct sgxemu_lowp_form *f = &s->lf;

	if (f->unmodeled || !reg_bank(f->d.bank) || !reg_bank(f->s1.bank) || !reg_bank(f->s2.bank) ||
	    f->c1.sel == SGXEMU_LOWP_SEL_BAD || f->c2.sel == SGXEMU_LOWP_SEL_BAD ||
	    f->cop == SGXEMU_LOWP_OP_BAD || f->aop == SGXEMU_LOWP_OP_BAD)
		return NULL;
	if (f->kind == SGXEMU_LOWP_FORM_SOPWM)
		return plan_lowp(s) ? own_lowp_planned : own_sopwm;
	if (f->a1.sel == SGXEMU_LOWP_SEL_BAD || f->a2.sel == SGXEMU_LOWP_SEL_BAD)
		return NULL;
	return plan_lowp(s) ? own_lowp_planned : own_sop2;
}

/* the cache's own handler for @s, or NULL where only the interpreter's will do */
static jit_fn choose_own(const struct jit_slot *s)
{
	const struct sgxemu_usse_form *f = &s->f;

	if (f->pred > JIT_PRED_LAST_RUN)
		return NULL;
	/* limm and the bitwise class may end the task (usse2.c's h18), depthf phase 0 */
	if (f->end && f->kind != SGXEMU_USSE_FORM_LIMM && f->kind != SGXEMU_USSE_FORM_BITWISE &&
	    f->kind != SGXEMU_USSE_FORM_DEPTHF)
		return NULL;
	/* a write to sa is the interpreter's: an event task's is dropped (usse2.c's wr()) */
	if ((f->kind == SGXEMU_USSE_FORM_LIMM || f->kind == SGXEMU_USSE_FORM_BITWISE) &&
	    f->d.bank == SGXEMU_USSE_BANK_SA)
		return NULL;
	switch (f->kind) {
	case SGXEMU_USSE_FORM_LIMM:
		return reg_bank(f->d.bank) ? own_limm : NULL;
	case SGXEMU_USSE_FORM_BITWISE:
		if (f->op == SGXEMU_USSE_BW_NONE || !reg_bank(f->d.bank) ||
		    !(reg_bank(f->s1.bank) || f->s1.bank == SGXEMU_USSE_BANK_IMM) ||
		    !(reg_bank(f->s2.bank) || f->s2.bank == SGXEMU_USSE_BANK_IMM))
			return NULL;
		return own_bitwise;
	case SGXEMU_USSE_FORM_NOP:
	case SGXEMU_USSE_FORM_WDF:
	case SGXEMU_USSE_FORM_IDF:
		return own_nothing;
	case SGXEMU_USSE_FORM_FA44:
		return own_fa44;
	case SGXEMU_USSE_FORM_PHAS:
		return own_phas;
	case SGXEMU_USSE_FORM_BR:
	case SGXEMU_USSE_FORM_BA:
	case SGXEMU_USSE_FORM_LAPC:
		return own_branch;
	case SGXEMU_USSE_FORM_LOCK:
		return f->pred || f->imm > JIT_LOCKS_MAX ? NULL : own_lock;
	case SGXEMU_USSE_FORM_MOE_SET:
	case SGXEMU_USSE_FORM_MOE_ADD:
		return f->pred || f->moe_bad ? NULL : own_moe_set;
	case SGXEMU_USSE_FORM_SMR:
	case SGXEMU_USSE_FORM_VIS_NOP:
		/* no-ops: a visibility op's [end] stops the task in the interpreter */
		return f->pred ? NULL : own_nothing;
	case SGXEMU_USSE_FORM_DEPTHF:
		return f->s0.bank == SGXEMU_USSE_BANK_PA ? own_depthf : NULL;
	case SGXEMU_USSE_FORM_LD:
	case SGXEMU_USSE_FORM_ST:
		/* the byte and halfword forms usse2.c's ldst_sub() runs; the dword ones are its */
		if (f->size > JIT_SUBWORD_BYTES_MAX || f->rpt || f->preinc || f->postinc ||
		    f->s1.bank != SGXEMU_USSE_BANK_IMM || !reg_bank(f->s0.bank))
			return NULL;
		if (f->kind == SGXEMU_USSE_FORM_LD)
			return f->d.bank == SGXEMU_USSE_BANK_R || f->d.bank == SGXEMU_USSE_BANK_PA ?
				       own_ldst_sub : NULL;
		return reg_bank(f->s2.bank) || f->s2.bank == SGXEMU_USSE_BANK_IMM ? own_ldst_sub : NULL;
	case SGXEMU_USSE_FORM_IMA8:
	case SGXEMU_USSE_FORM_ADIF:
	case SGXEMU_USSE_FORM_ADIFSUM:
		if (!own_dest(f->d.bank) || !src_bank(f->s1.bank) || !src_bank(f->s2.bank) ||
		    (f->kind != SGXEMU_USSE_FORM_ADIF && !src_bank(f->s0.bank)))
			return NULL;
		return own_byteop;
	case SGXEMU_USSE_FORM_RLP:
		return own_dest(f->d.bank) && src_bank(f->s1.bank) ? own_rlp : NULL;
	}
	return NULL;
}

/* a USSE1 word (usse1_jit.c): the interpreter's run of its kept form, or the cache's own */
static bool run1_base(struct sgxemu *e, struct sgxemu_task *t, const struct jit_slot *s)
{
	return usse1_jit_run_base(e, t, s->dec);
}

static bool run1_own(struct sgxemu *e, struct sgxemu_task *t, const struct jit_slot *s)
{
	return usse1_jit_run_own(e, t, s->dec);
}

/* or, with no room for its decode, the interpreter's run of the word */
static bool run1_interp(struct sgxemu *e, struct sgxemu_task *t, const struct jit_slot *s)
{
	return sgxemu_usse1_exec(e, t, s->w);
}

static void decode1(struct sgxemu_jit *j, struct jit_slot *s)
{
	s->dec = malloc(sizeof(struct usse1_jit_word));
	if (s->dec) {
		s->base = run1_base;
		s->fn = usse1_jit_decode(j->dev, s->w, s->dec) ? run1_own : run1_base;
	} else {
		s->base = run1_interp;
		s->fn = run1_interp;
	}
	s->info = word_info(j, s->w);
	s->tflags = sgxemu_usse1_time_flags(s->w);
	s->run = 0;
	j->st.decoded++;
}

static void decode(struct sgxemu_jit *j, struct jit_slot *s)
{
	if (j->usse1) {
		decode1(j, s);
		return;
	}
	s->dec = malloc(sgxemu_usse_insn_bytes());
	if (s->dec && sgxemu_usse_predecode(s->w, s->dec)) {
		s->base = run_predecoded;
	} else {
		free(s->dec);
		s->dec = NULL;
		s->base = run_interp;
	}
	s->fn = NULL;
	s->moe_own = false;
	if (sgxemu_usse_describe(s->w, &s->f)) {
		s->fn = choose_own(s);
		/* every own handler of a form that runs under the offsets but ld/st's applies them */
		s->moe_own = s->fn && s->f.moe_runs && s->f.kind != SGXEMU_USSE_FORM_LD &&
			     s->f.kind != SGXEMU_USSE_FORM_ST;
	} else if (s->base == run_interp && sgxemu_usse2_lowp_describe(s->w, &s->lf))
		s->fn = choose_lowp(s);
	else if (s->base == run_interp && sgxemu_usse2_float_decode(s->w, &s->ff))
		s->fn = own_float_form;
	if (!s->fn && s->base == run_interp)
		s->fn = own_float;
	if (!s->fn)
		s->fn = s->base;
	s->info = word_info(j, s->w);
	s->tflags = sgxemu_usse2_time_flags(s->w);
	s->run = 0;
	s->run_moe = 0;
	j->st.decoded++;
}

/* slot @i of @p, decoded: false if its word can't be read */
static bool slot_ready(struct sgxemu *e, struct sgxemu_jit *j, struct jit_page *p, unsigned int i)
{
	struct jit_slot *s = &p->slot[i];

	if (s->fn)
		return true;
	if (!has_word(p, i)) {
		uint8_t b[JIT_INSN_BYTES];

		if (e->host.dma_read(e->host.opaque, p->pa + (uint64_t)i * JIT_INSN_BYTES, b, sizeof(b)))
			return false;
		s->w = word_of(b);
		p->have[i / JIT_HAVE_WORD_BITS] |= 1ull << (i % JIT_HAVE_WORD_BITS);
		if (i < p->lo)
			p->lo = i;
		if (i + 1 > p->hi)
			p->hi = i + 1;
	}
	decode(j, s);
	return true;
}

/* the slot the task runs next, decoded; NULL if the interpreter must fetch it */
static struct jit_slot *slot_get(struct sgxemu *e, struct sgxemu_jit *j, const struct sgxemu_task *t,
				 struct jit_page **pp, unsigned int *pi)
{
	struct jit_page *p;
	unsigned int i;

	if (t->pc & (JIT_INSN_BYTES - 1))
		return NULL;
	p = page_get(e, j, t);
	if (!p)
		return NULL;
	i = (t->pc & (SGX_MMU_PAGE_BYTES - 1)) / JIT_INSN_BYTES;
	if (!p->slot[i].fn && !slot_ready(e, j, p, i))
		return NULL;
	if (pp) {
		*pp = p;
		*pi = i;
	}
	return &p->slot[i];
}

/*
 * How many private instructions run straight on from slot @i (at least; 0: none); with @moe,
 * for a task whose MOE offsets are set, of the words that run alike under them. A run ends
 * after an smoa, smbo or imo (JIT_INFO_BRANCH_FLAG), so the offsets a run starts with hold
 * to its end: none, where a task starts it with none set.
 */
static unsigned int private_run(struct sgxemu *e, struct sgxemu_jit *j, struct jit_page *p, unsigned int i,
				bool moe)
{
	uint8_t need = JIT_INFO_PRIVATE_FLAG | (moe ? JIT_INFO_MOE_SAFE_FLAG : 0);
	unsigned int n = 0, k;
	uint8_t run = moe ? p->slot[i].run_moe : p->slot[i].run;

	if (run)
		return run;
	if ((p->slot[i].info & need) != need)
		return 0;
	for (k = i; k < JIT_PAGE_SLOTS && n < JIT_RUN_MAX; k++) {
		if (!slot_ready(e, j, p, k) || (p->slot[k].info & need) != need)
			break;
		n++;
		if (p->slot[k].info & (JIT_INFO_BRANCH_FLAG | JIT_INFO_END_FLAG))
			break;
	}
	/* each slot on the way starts a run as long as the rest of this one */
	for (unsigned int m = 0; m < n; m++) {
		if (moe)
			p->slot[i + m].run_moe = (uint8_t)(n - m);
		else
			p->slot[i + m].run = (uint8_t)(n - m);
	}
	return n;
}

/* ---- SGXEMU_JIT=2: private runs as host code (usse2_jit_x86.c) -------------- */

static uint8_t x86_bank(uint8_t bank)
{
	switch (bank) {
	case SGXEMU_USSE_BANK_R: return JIT_X86_BANK_R;
	case SGXEMU_USSE_BANK_O: return JIT_X86_BANK_O;
	case SGXEMU_USSE_BANK_PA: return JIT_X86_BANK_PA;
	case SGXEMU_USSE_BANK_SA: return JIT_X86_BANK_SA;
	}
	return JIT_X86_BANK_IMM;
}

static uint8_t x86_bw(uint8_t op)
{
	switch (op) {
	case SGXEMU_USSE_BW_AND: return JIT_X86_AND;
	case SGXEMU_USSE_BW_OR: return JIT_X86_OR;
	case SGXEMU_USSE_BW_XOR: return JIT_X86_XOR;
	case SGXEMU_USSE_BW_SHL: return JIT_X86_SHL;
	case SGXEMU_USSE_BW_SHR: return JIT_X86_SHR;
	case SGXEMU_USSE_BW_ASR: return JIT_X86_ASR;
	}
	return JIT_X86_ROL;
}

/*
 * slot @s as the back end's op: its own translation where it has one, else its handler. With
 * @moe the run is one for tasks whose MOE offsets are set: a limm's destination is its
 * handler's (own_limm_moe())
 */
static void x86_op(const struct jit_slot *s, struct jit_x86_op *op, bool moe)
{
	const struct sgxemu_usse_form *f = &s->f;

	memset(op, 0, sizeof(*op));
	op->kind = JIT_X86_CALL;
	op->fn = (jit_x86_handler)(void *)s->fn;
	op->arg = s;
	op->pred = f->pred;
	/* the words translated here have no time flags: the back end counts only words */
	if (s->tflags)
		return;
	if (s->fn == own_nothing) {
		op->kind = JIT_X86_NOTHING;
	} else if (s->fn == own_fa44) {
		op->kind = JIT_X86_FA44;
	} else if (s->fn == own_lock && f->release) {
		/* only a release is private (reaches_out()) */
		op->kind = JIT_X86_RELEASE;
		op->s2 = (struct jit_x86_opnd){ JIT_X86_BANK_IMM, f->imm };
	} else if (s->fn == own_moe_set && f->kind == SGXEMU_USSE_FORM_MOE_SET) {
		op->kind = JIT_X86_MOE_SET;
		memcpy(op->moe_val, f->moe_val, sizeof(op->moe_val));
	} else if (s->fn == own_limm && !moe) {
		op->kind = JIT_X86_LIMM;
		op->d = (struct jit_x86_opnd){ x86_bank(f->d.bank), f->d.num };
		op->s2 = (struct jit_x86_opnd){ JIT_X86_BANK_IMM, f->imm };
	} else if (s->fn == own_bitwise) {
		op->kind = JIT_X86_BITWISE;
		op->bw = x86_bw(f->op);
		op->rpt = (uint8_t)f->rpt;
		op->d = (struct jit_x86_opnd){ x86_bank(f->d.bank), f->d.num };
		op->s1 = (struct jit_x86_opnd){ x86_bank(f->s1.bank), f->s1.num };
		op->s2 = (struct jit_x86_opnd){ x86_bank(f->s2.bank), f->s2.num };
		op->inv = f->inv;
		/* an immediate s2 as own_bitwise() makes it: rotated, then inverted */
		if (f->s2.bank == SGXEMU_USSE_BANK_IMM) {
			op->s2.num = rotl32(f->s2.num, f->rot);
			if (f->inv)
				op->s2.num = ~op->s2.num;
			op->inv = false;
		}
	}
}

/* every page's host functions dropped: the back end's buffer starts again */
static void x86_reset(struct sgxemu_jit *j)
{
	jit_x86_reset(j->x86);
	for (unsigned int i = 0; i < JIT_TABLE_SLOTS; i++) {
		struct jit_page *p = j->tab[i];

		for (unsigned int k = 0; p && k < JIT_PAGE_SLOTS; k++) {
			p->slot[k].native = NULL;
			p->slot[k].native_tried = false;
			p->slot[k].native_moe = NULL;
			p->slot[k].native_moe_tried = false;
		}
	}
	j->st.x86_resets++;
}

/*
 * A USSE1 slot as the back end's op (usse1_jit.c), its operands resolved for @t's MOE
 * state; or its handler. After a word that changes the MOE state (@moe set) every word is
 * its handler, which reads the state as it runs. True if it is the back end's own.
 */
static bool x86_op1(const struct jit_slot *s, const struct sgxemu_task *t, bool *moe,
		    struct jit_x86_op *op)
{
	const struct usse1_jit_word *d = s->dec;
	bool own = !*moe && s->fn == run1_own && usse1_jit_x86_op(d, t, op);

	if (!own) {
		memset(op, 0, sizeof(*op));
		op->kind = JIT_X86_CALL;
		op->fn = (jit_x86_handler)(void *)s->fn;
		op->arg = s;
		op->end = s->info & JIT_INFO_END_FLAG;
	}
	if (d && d->moe)
		*moe = true;
	return own;
}

/* the MOE state a USSE1 function's words were resolved for: its guard */
static void x86_guard1(const struct sgxemu_task *t, struct jit_x86_guard *g)
{
	_Static_assert(offsetof(struct sgxemu_task, moe_sel) + sizeof(t->moe_sel) -
		       offsetof(struct sgxemu_task, moe_inc) == JIT_MOE_BYTES, "the MOE state's bytes");
	memset(g, 0, sizeof(*g));
	g->off = offsetof(struct sgxemu_task, moe_inc);
	g->len = JIT_MOE_BYTES;
	memcpy(g->key, &t->moe_inc, JIT_MOE_BYTES);
}

/*
 * slot @i of @p's @n-word run compiled, for task @t (a USSE1 task's MOE state); @moe as
 * private_run()'s (a USSE2 run for tasks whose MOE offsets are set)
 */
static void native_make(struct sgxemu_jit *j, struct jit_page *p, unsigned int i, unsigned int n,
			bool moe, const struct sgxemu_task *t)
{
	struct jit_slot *s = &p->slot[i];
	struct jit_x86_op *ops = j->x86_ops;
	struct jit_x86_guard g;
	const struct jit_x86_guard *gp;
	jit_x86_stretch f;
	unsigned int own = 0;
	bool moe1 = false;

	for (unsigned int k = 0; k < n; k++) {
		if (j->usse1)
			own += x86_op1(&p->slot[i + k], t, &moe1, &ops[k]);
		else {
			x86_op(&p->slot[i + k], &ops[k], moe);
			own += ops[k].kind != JIT_X86_CALL;
		}
	}
	if (j->usse1 && own)
		x86_guard1(t, &g);
	gp = j->usse1 && own ? &g : NULL;
	f = jit_x86_compile(j->x86, p->va + i * JIT_INSN_BYTES, ops, n, gp);
	if (!f) {
		x86_reset(j);
		f = jit_x86_compile(j->x86, p->va + i * JIT_INSN_BYTES, ops, n, gp);
	}
	if (moe) {
		s->native_moe = f;
		s->native_moe_tried = true;
		s->native_moe_own = (uint8_t)own;
	} else {
		s->native = f;
		s->native_tried = true;
		s->native_own = (uint8_t)own;
		s->guard_misses = 0;
	}
	j->st.compiled++;
}

/*
 * the host function for the @n-word private run at slot @i of @p, for task @t, or NULL; @moe
 * as private_run()'s
 */
static jit_x86_stretch native_get(struct sgxemu_jit *j, struct jit_page *p, unsigned int i,
				  unsigned int n, bool moe, const struct sgxemu_task *t)
{
	struct jit_slot *s = &p->slot[i];

	if (!j->x86 || n != (moe ? s->run_moe : s->run))
		return NULL;
	if (moe ? !s->native_moe_tried : (!s->native_tried || s->guard_misses >= JIT_GUARD_MISSES_MAX))
		native_make(j, p, i, n, moe, t);
	return moe ? s->native_moe : s->native;
}

static void count_class(struct sgxemu_jit *j, const struct jit_slot *s);

/*
 * The run's host function on task @t: JIT_X86_RAN, or JIT_X86_ENDED where its last word
 * ended the task; JIT_X86_TURNED_BACK if there is none or its guard turned it back
 * (nothing ran then), and the caller runs the words' handlers. @moe as private_run()'s.
 */
static int native_run(struct sgxemu *e, struct sgxemu_jit *j, struct jit_page *p, unsigned int i,
		      unsigned int n, bool moe, struct sgxemu_task *t)
{
	jit_x86_stretch f = native_get(j, p, i, n, moe, t);
	struct jit_slot *s = &p->slot[i];
	int r;

	if (!f)
		return JIT_X86_TURNED_BACK;
	r = f(e, t);
	if (r == JIT_X86_TURNED_BACK) {
		if (s->guard_misses < JIT_GUARD_MISSES_MAX)
			s->guard_misses++;
		j->st.guard_misses++;
		return r;
	}
	for (unsigned int k = 0; j->show_stats && k < n; k++)
		count_class(j, &p->slot[i + k]);
	j->st.native_runs++;
	j->st.native_insns += moe ? s->native_moe_own : s->native_own;
	return r;
}

/* the run's handlers on task @t, as native_run() answers (a handler's false: the end) */
static int handlers_run(struct sgxemu *e, struct sgxemu_jit *j, struct jit_page *p, unsigned int i,
			unsigned int n, struct sgxemu_task *t)
{
	for (unsigned int k = 0; k < n; k++) {
		const struct jit_slot *s = &p->slot[i + k];

		count_class(j, s);
		if (!s->fn(e, t, s))
			return JIT_X86_ENDED;
	}
	return JIT_X86_RAN;
}

/* ---- the entry points ----------------------------------------------------- */

/* the interpreter's fetch and run of a task's next word, and its stop, for the ISA */
static int isa_fetch_exec(const struct sgxemu_jit *j, struct sgxemu *e, struct sgxemu_task *t,
			  uint64_t *budget)
{
	return j->usse1 ? sgxemu_usse1_fetch_exec(e, t, budget) : sgxemu_usse_fetch_exec(e, t, budget);
}

static bool isa_stall(const struct sgxemu_jit *j, struct sgxemu *e, struct sgxemu_task *t,
		      const char *why)
{
	return j->usse1 ? sgxemu_usse1_stall(e, t, why) : sgxemu_usse_stall(e, t, why);
}

static void count_class(struct sgxemu_jit *j, const struct jit_slot *s)
{
	if (j->show_stats) {
		j->st.cls[s->w >> JIT_CLASS_SHIFT]++;
		if (s->fn == s->base)
			j->st.cls_base[s->w >> JIT_CLASS_SHIFT]++;
	}
}

/* SGXEMU_JIT_CHECK: one own handler's run against the interpreter's */
struct jit_one {
	struct sgxemu_task t;
	struct jit_locks locks;
	uint32_t sa[JIT_REGS];
	struct sgxemu_stats stats;
	char err[SGXEMU_LOG_BYTES];
	bool ret;
};

static void one_take(const struct sgxemu *e, const struct sgxemu_task *t, struct jit_one *o)
{
	memcpy(&o->t, t, sizeof(o->t));
	locks_take(e, &o->locks);
	memcpy(o->sa, e->sa[t->core], sizeof(o->sa));
	o->stats = e->stats;
	memcpy(o->err, e->err, sizeof(o->err));
}

static void one_put(struct sgxemu *e, struct sgxemu_task *t, const struct jit_one *o)
{
	memcpy(t, &o->t, sizeof(*t));
	locks_put(e, &o->locks);
	memcpy(e->sa[t->core], o->sa, sizeof(o->sa));
	e->stats = o->stats;
	memcpy(e->err, o->err, sizeof(e->err));
}

static bool check_one(struct sgxemu *e, struct sgxemu_task *t, const struct jit_slot *s)
{
	static struct jit_one before, mine, ref;
	const char *what = NULL;

	one_take(e, t, &before);
	mine.ret = s->fn(e, t, s);
	one_take(e, t, &mine);
	one_put(e, t, &before);
	ref.ret = s->base(e, t, s);
	one_take(e, t, &ref);
	e->jit->st.checked++;
	if (mine.ret != ref.ret)
		what = "the result";
	else if (memcmp(&mine.t, &ref.t, sizeof(ref.t)))
		what = "the task's state";
	else if (!locks_same(&mine.locks, &ref.locks))
		what = "the locks";
	else if (memcmp(mine.sa, ref.sa, sizeof(ref.sa)))
		what = "the secondary attributes";
	else if (memcmp(&mine.stats, &ref.stats, sizeof(ref.stats)))
		what = "the counters";
	else if (memcmp(mine.err, ref.err, sizeof(ref.err)))
		what = "the error";
	if (!what)
		return ref.ret;
	fprintf(stderr, "sgxemu-jit: CHECK FAILED: %s differs after %016llx at 0x%08x\n", what,
		(unsigned long long)s->w, before.t.pc);
	abort();
}

/* run one cached slot: the cache's own handler, or the interpreter's while it traces */
static bool slot_run(struct sgxemu *e, struct sgxemu_jit *j, struct sgxemu_task *t,
		     const struct jit_slot *s)
{
	j->st.cached++;
	count_class(j, s);
	/* with the MOE's offsets set, a handler that doesn't apply them leaves it to the interpreter */
	if (s->fn == s->base || (e->trace & SGXEMU_TRACE_INSNS_FLAG) || (t->moe_off_on && !s->moe_own))
		return s->base(e, t, s);
	if (j->check)
		return check_one(e, t, s);
	return s->fn(e, t, s);
}

int sgxemu_jit_task_step(struct sgxemu *e, struct sgxemu_task *t)
{
	struct sgxemu_jit *j = e->jit;
	struct jit_slot *s = slot_get(e, j, t, NULL, NULL);

	if (!s) {
		j->st.uncached++;
		return SGXEMU_JIT_NOT_CACHED;
	}
	if (slot_run(e, j, t, s))
		return SGXEMU_TASK_STEP_RUNNING;
	return t->failed ? SGXEMU_TASK_STEP_FAILED : SGXEMU_TASK_STEP_ENDED;
}

struct jit_snap;
static void snap_take(const struct sgxemu *e, struct sgxemu_task *const t[SGXEMU_JIT_QUAD_TASKS],
		      unsigned int core, struct jit_snap *s);
static void check_stretch(struct sgxemu *e, struct sgxemu_task *const t[SGXEMU_JIT_QUAD_TASKS],
			  const bool running[SGXEMU_JIT_QUAD_TASKS], const bool ended[SGXEMU_JIT_QUAD_TASKS],
			  unsigned int n, const struct jit_snap *before,
			  const uint32_t pc[SGXEMU_JIT_QUAD_TASKS]);

/*
 * SGXEMU_JIT=2 on a task run alone (a vertex, state or microkernel task): the private run at
 * slot @i of @p as its host function, if it fits @budget. JIT_X86_RAN or JIT_X86_ENDED with
 * *@n words run, or JIT_X86_TURNED_BACK with nothing run (the caller runs the slot).
 */
static int alone_run(struct sgxemu *e, struct sgxemu_jit *j, struct sgxemu_task *t,
		     struct jit_page *p, unsigned int i, uint64_t budget, unsigned int *n)
{
	struct sgxemu_task *q[SGXEMU_JIT_QUAD_TASKS] = { t };
	bool running[SGXEMU_JIT_QUAD_TASKS] = { true }, ended[SGXEMU_JIT_QUAD_TASKS] = { false };
	uint32_t pc[SGXEMU_JIT_QUAD_TASKS] = { t->pc };
	unsigned int m;
	int r;

	/* the USSE2's lone tasks run word by word, as before */
	if (!j->usse1 || !j->x86 || (e->trace & SGXEMU_TRACE_INSNS_FLAG) ||
	    !(p->slot[i].info & JIT_INFO_PRIVATE_FLAG))
		return JIT_X86_TURNED_BACK;
	m = private_run(e, j, p, i, false);
	if (!m || m > budget)
		return JIT_X86_TURNED_BACK;
	if (j->check)
		snap_take(e, q, t->core, &j->snap[0]);
	r = native_run(e, j, p, i, m, false, t);
	if (r == JIT_X86_TURNED_BACK)
		return r;
	j->st.cached += m;
	j->st.alone_runs++;
	j->st.alone_insns += m;
	if (j->check) {
		ended[0] = r == JIT_X86_ENDED;
		check_stretch(e, q, running, ended, m, &j->snap[0], pc);
	}
	*n = m;
	return r;
}

bool sgxemu_jit_run(struct sgxemu *e, struct sgxemu_task *t, uint64_t budget)
{
	struct sgxemu_jit *j = e->jit;

	while (budget) {
		struct jit_page *p;
		unsigned int i, n;
		struct jit_slot *s = slot_get(e, j, t, &p, &i);
		int r;

		if (s) {
			r = alone_run(e, j, t, p, i, budget, &n);
			if (r != JIT_X86_TURNED_BACK) {
				budget -= n;
				if (r == JIT_X86_ENDED)
					return !t->failed;
				continue;
			}
			budget--;
			if (!slot_run(e, j, t, s))
				return !t->failed;
			continue;
		}
		budget--;
		j->st.uncached++;
		r = isa_fetch_exec(j, e, t, NULL);
		if (r == SGXEMU_USSE_FETCH_FAULT)
			return false;
		if (r == SGXEMU_USSE_FETCH_STOPPED)
			return !t->failed;
	}
	return isa_stall(j, e, t, "ran past the instruction budget");
}

bool sgxemu_jit_usse_step(struct sgxemu *e, uint64_t *budget)
{
	struct sgxemu_jit *j = e->jit;
	struct sgxemu_task *t = &e->task;

	while (*budget && e->task_live) {
		struct jit_page *p;
		unsigned int i, n;
		struct jit_slot *s = slot_get(e, j, t, &p, &i);

		if (s) {
			int r = alone_run(e, j, t, p, i, *budget, &n);

			if (r != JIT_X86_TURNED_BACK) {
				*budget -= n;
				if (r == JIT_X86_ENDED)
					return false;
				continue;
			}
			(*budget)--;
			if (!slot_run(e, j, t, s))
				return false;
			continue;
		}
		j->st.uncached++;
		if (isa_fetch_exec(j, e, t, budget) != SGXEMU_USSE_FETCH_RAN)
			return false;
	}
	return true;
}

/* ---- the quad ------------------------------------------------------------- */

static void snap_take(const struct sgxemu *e, struct sgxemu_task *const t[SGXEMU_JIT_QUAD_TASKS],
		      unsigned int core, struct jit_snap *s)
{
	for (unsigned int k = 0; k < SGXEMU_JIT_QUAD_TASKS; k++)
		if (t[k])
			memcpy(&s->t[k], t[k], sizeof(s->t[k]));
	locks_take(e, &s->locks);
	memcpy(s->sa, e->sa[core], sizeof(s->sa));
	s->stats = e->stats;
	memcpy(s->err, e->err, sizeof(s->err));
}

static void snap_put(struct sgxemu *e, struct sgxemu_task *const t[SGXEMU_JIT_QUAD_TASKS],
		     unsigned int core, const struct jit_snap *s)
{
	for (unsigned int k = 0; k < SGXEMU_JIT_QUAD_TASKS; k++)
		if (t[k])
			memcpy(t[k], &s->t[k], sizeof(s->t[k]));
	locks_put(e, &s->locks);
	memcpy(e->sa[core], s->sa, sizeof(s->sa));
	e->stats = s->stats;
	memcpy(e->err, s->err, sizeof(e->err));
}

/* SGXEMU_JIT_CHECK: the stretch's state against the interpreter's in lock step */
static void check_stretch(struct sgxemu *e, struct sgxemu_task *const t[SGXEMU_JIT_QUAD_TASKS],
			  const bool running[SGXEMU_JIT_QUAD_TASKS], const bool ended[SGXEMU_JIT_QUAD_TASKS],
			  unsigned int n, const struct jit_snap *before,
			  const uint32_t pc[SGXEMU_JIT_QUAD_TASKS])
{
	struct sgxemu_jit *j = e->jit;
	struct jit_snap *mine = &j->snap[1], *ref = &j->snap[2];
	unsigned int core = 0;
	const char *what = NULL;
	unsigned int who = 0;

	for (unsigned int k = 0; k < SGXEMU_JIT_QUAD_TASKS; k++)
		if (t[k])
			core = t[k]->core;
	snap_take(e, t, core, mine);
	snap_put(e, t, core, before);
	for (unsigned int i = 0; i < n; i++)
		for (unsigned int k = 0; k < SGXEMU_JIT_QUAD_TASKS; k++) {
			int r;

			if (!running[k])
				continue;
			r = isa_fetch_exec(j, e, t[k], NULL);
			/* the stretch's last word may end its task: the interpreter's must too */
			if (i + 1 == n && r != (ended[k] ? SGXEMU_USSE_FETCH_STOPPED : SGXEMU_USSE_FETCH_RAN))
				what = "the end of a task in a private stretch";
			else if (i + 1 < n && r != SGXEMU_USSE_FETCH_RAN)
				what = "the interpreter stopped a task in a private stretch";
		}
	snap_take(e, t, core, ref);
	j->st.checked++;
	for (unsigned int k = 0; k < SGXEMU_JIT_QUAD_TASKS && !what; k++)
		if (t[k] && memcmp(&mine->t[k], &ref->t[k], sizeof(ref->t[k]))) {
			what = "a task's state";
			who = k;
		}
	if (!what && !locks_same(&mine->locks, &ref->locks))
		what = "the locks";
	if (!what && memcmp(mine->sa, ref->sa, sizeof(ref->sa)))
		what = "the secondary attributes";
	if (!what && memcmp(&mine->stats, &ref->stats, sizeof(ref->stats)))
		what = "the counters";
	if (!what && memcmp(mine->err, ref->err, sizeof(ref->err)))
		what = "the error";
	if (!what)
		return;
	fprintf(stderr, "sgxemu-jit: CHECK FAILED: %s differs after a stretch of %u from 0x%08x (task %u)\n",
		what, n, pc[who], who);
	for (unsigned int i = 0; i < JIT_REGS; i++)
		if (mine->t[who].r[i] != ref->t[who].r[i])
			fprintf(stderr, "sgxemu-jit:   r%u: cache 0x%08x, interpreter 0x%08x\n", i,
				mine->t[who].r[i], ref->t[who].r[i]);
	abort();
}

bool sgxemu_jit_quad(struct sgxemu *e, struct sgxemu_task *const t[SGXEMU_JIT_QUAD_TASKS],
		     bool running[SGXEMU_JIT_QUAD_TASKS], unsigned int *live, uint64_t *budget)
{
	struct sgxemu_jit *j = e->jit;

	if (e->trace & SGXEMU_TRACE_INSNS_FLAG)
		return false;
	j->st.quads++;
	while (*live) {
		struct jit_page *p[SGXEMU_JIT_QUAD_TASKS] = { NULL };
		unsigned int idx[SGXEMU_JIT_QUAD_TASKS] = { 0 }, n = JIT_RUN_MAX;
		bool moe = false;
		int seen = -1;

		/* a task with the MOE's offsets set: runs of the words that run alike under them */
		for (unsigned int k = 0; k < SGXEMU_JIT_QUAD_TASKS; k++)
			if (running[k] && t[k]->moe_off_on)
				moe = true;
		for (unsigned int k = 0; k < SGXEMU_JIT_QUAD_TASKS && n; k++) {
			if (!running[k])
				continue;
			/* the quad's tasks share their core and requestor: one at the same pc is at
			 * the same slot */
			if (seen >= 0 && t[k]->pc == t[seen]->pc) {
				p[k] = p[seen];
				idx[k] = idx[seen];
				continue;
			}
			seen = (int)k;
			if (!slot_get(e, j, t[k], &p[k], &idx[k]))
				n = 0;
			else {
				unsigned int r = private_run(e, j, p[k], idx[k], moe);

				if (r < n)
					n = r;
			}
		}
		if (n && *budget >= (uint64_t)n * *live) {
			uint32_t pc[SGXEMU_JIT_QUAD_TASKS] = { 0 };
			bool ended[SGXEMU_JIT_QUAD_TASKS] = { false };
			unsigned int was_live = *live;

			if (j->check) {
				unsigned int core = 0;

				for (unsigned int k = 0; k < SGXEMU_JIT_QUAD_TASKS; k++) {
					if (t[k])
						core = t[k]->core;
					if (t[k])
						pc[k] = t[k]->pc;
				}
				snap_take(e, t, core, &j->snap[0]);
			}
			/* a task at a time: none of these instructions looks outside its task */
			for (unsigned int k = 0; k < SGXEMU_JIT_QUAD_TASKS; k++) {
				int r;

				if (!running[k])
					continue;
				r = native_run(e, j, p[k], idx[k], n, moe, t[k]);
				if (r == JIT_X86_TURNED_BACK)
					r = handlers_run(e, j, p[k], idx[k], n, t[k]);
				ended[k] = r == JIT_X86_ENDED;
			}
			*budget -= (uint64_t)n * was_live;
			j->st.stretches++;
			j->st.stretch_insns += (uint64_t)n * was_live;
			j->st.cached += (uint64_t)n * was_live;
			if (j->check)
				check_stretch(e, t, running, ended, n, &j->snap[0], pc);
			/* a USSE1 run's last word may be an [end] */
			for (unsigned int k = 0; k < SGXEMU_JIT_QUAD_TASKS; k++)
				if (running[k] && ended[k]) {
					running[k] = false;
					(*live)--;
				}
			continue;
		}
		/* one round in lock step, as shade_quad() runs it; too little budget: its loop */
		if (*budget < *live)
			return false;
		j->st.rounds++;
		{
			struct jit_slot *last = NULL;
			uint32_t last_pc = 0, last_gen = 0;

			for (unsigned int k = 0; k < SGXEMU_JIT_QUAD_TASKS; k++) {
				struct jit_slot *s;
				int r;

				if (!running[k])
					continue;
				(*budget)--;
				/* a task at the pc the last one ran at, in the same epoch: its slot */
				if (last && t[k]->pc == last_pc && j->gen == last_gen) {
					s = last;
				} else {
					s = slot_get(e, j, t[k], NULL, NULL);
					last = s;
					last_pc = t[k]->pc;
					last_gen = j->gen;
				}
				if (!s)
					r = sgxemu_usse_task_step(e, t[k]);
				else if (slot_run(e, j, t[k], s))
					r = SGXEMU_TASK_STEP_RUNNING;
				else
					r = t[k]->failed ? SGXEMU_TASK_STEP_FAILED : SGXEMU_TASK_STEP_ENDED;
				if (r == SGXEMU_TASK_STEP_RUNNING)
					continue;
				running[k] = false;
				(*live)--;
			}
		}
	}
	return true;
}

/* ---- epochs and writes ---------------------------------------------------- */

void sgxemu_jit_epoch(struct sgxemu *e)
{
	struct sgxemu_jit *j = e->jit;

	j->gen++;
	j->st.epochs++;
	watch_clear(j);
}

void sgxemu_jit_written(struct sgxemu *e, uint64_t pa, size_t len)
{
	struct sgxemu_jit *j = e->jit;
	uint64_t end = pa + len;

	if (!j->nwatch || !len)
		return;
	for (uint64_t p = pa & ~(uint64_t)(SGX_MMU_PAGE_BYTES - 1); p < end; p += SGX_MMU_PAGE_BYTES)
		if (watched(j, p)) {
			sgxemu_jit_epoch(e);
			return;
		}
}

/* ---- create and destroy --------------------------------------------------- */

static void print_stats(const struct sgxemu_jit *j)
{
	const struct jit_stats *s = &j->st;

	fprintf(stderr,
		"sgxemu-jit: mode %d%s: %llu pages, %llu checks (%llu changed), %llu epochs, %llu flushes, "
		"%llu decoded, %llu probed; %llu instructions from the cache, %llu fetched\n",
		j->mode, j->check ? " (checked)" : "", (unsigned long long)s->pages,
		(unsigned long long)s->checks, (unsigned long long)s->changed,
		(unsigned long long)s->epochs, (unsigned long long)s->flushes,
		(unsigned long long)s->decoded, (unsigned long long)s->probes,
		(unsigned long long)s->cached, (unsigned long long)s->uncached);
	fprintf(stderr,
		"sgxemu-jit: %llu quads: %llu stretches (%llu instructions), %llu lock-step rounds; "
		"%llu stretches checked\n",
		(unsigned long long)s->quads, (unsigned long long)s->stretches,
		(unsigned long long)s->stretch_insns, (unsigned long long)s->rounds,
		(unsigned long long)s->checked);
	fprintf(stderr, "sgxemu-jit: %llu MMU walks kept\n", (unsigned long long)s->walks);
	if (j->x86) {
		uint64_t all = s->cached + s->uncached;

		fprintf(stderr, "sgxemu-jit: %llu runs compiled, %llu buffer resets, %llu runs as host code "
			"(%llu of them on a task alone, %llu instructions)\n",
			(unsigned long long)s->compiled, (unsigned long long)s->x86_resets,
			(unsigned long long)s->native_runs, (unsigned long long)s->alone_runs,
			(unsigned long long)s->alone_insns);
		fprintf(stderr, "sgxemu-jit: %llu instructions as host instructions (%.1f%% of all), "
			"%llu runs turned back by their MOE guard\n",
			(unsigned long long)s->native_insns,
			all ? JIT_PERCENT * (double)s->native_insns / (double)all : 0.0,
			(unsigned long long)s->guard_misses);
	}
	for (unsigned int c = 0; c < JIT_CLASSES; c++)
		if (s->cls[c])
			fprintf(stderr, "sgxemu-jit:   class 0x%02x: %llu (%llu by the interpreter)\n", c,
				(unsigned long long)s->cls[c], (unsigned long long)s->cls_base[c]);
}

/* SGXEMU_JIT_STATS for a host that never destroys its device: printed at exit */
static struct sgxemu_jit *stats_jit;

static void stats_at_exit(void)
{
	if (stats_jit)
		print_stats(stats_jit);
}

struct sgxemu_jit *sgxemu_jit_create(struct sgxemu *e)
{
	int mode = env_int("SGXEMU_JIT", SGXEMU_JIT_DEFAULT);
	struct sgxemu_jit *j;

	if (mode <= SGXEMU_JIT_MODE_OFF)
		return NULL;
	j = calloc(1, sizeof(*j));
	if (!j)
		return NULL;
	j->mode = mode > SGXEMU_JIT_MODE_NATIVE ? SGXEMU_JIT_MODE_NATIVE : mode;
	j->usse1 = e->p->isa == SGXEMU_ISA_USSE1;
	j->dev = e;
	j->check = env_int("SGXEMU_JIT_CHECK", 0) != 0;
	j->show_stats = env_int("SGXEMU_JIT_STATS", 0) != 0;
	/* the scratch device word_info() runs a word on: no host, no log, no trace */
	j->probe = calloc(1, sizeof(*j->probe));
	if (j->probe)
		j->probe->p = e->p;
	if (j->check)
		j->snap = calloc(JIT_SNAPS, sizeof(*j->snap));
	if (j->check && !j->snap)
		j->check = false;
	if (j->mode == SGXEMU_JIT_MODE_NATIVE) {
		j->x86 = jit_x86_create();
		j->x86_ops = calloc(JIT_RUN_MAX, sizeof(*j->x86_ops));
		if (!j->x86 || !j->x86_ops) {
			jit_x86_destroy(j->x86);
			j->x86 = NULL;
			j->mode = SGXEMU_JIT_MODE_CACHE;
		}
	}
	if (j->show_stats && !stats_jit) {
		stats_jit = j;
		atexit(stats_at_exit);
	}
	return j;
}

void sgxemu_jit_destroy(struct sgxemu *e)
{
	struct sgxemu_jit *j = e->jit;

	if (!j)
		return;
	if (j == stats_jit) {
		print_stats(j);
		stats_jit = NULL;
	}
	flush_all(j);
	free(j->probe);
	jit_x86_destroy(j->x86);
	free(j->x86_ops);
	free(j->snap);
	free(j);
	e->jit = NULL;
}

/* ---- for tests/usse2-jit-test.c -------------------------------------------- */

static uint32_t test_rand(uint32_t *s)
{
	/* xorshift32 */
	*s ^= *s << JIT_TEST_XS_A;
	*s ^= *s >> JIT_TEST_XS_B;
	*s ^= *s << JIT_TEST_XS_C;
	return *s;
}

/*
 * A register value for the self-test: each byte random, or half the time one of the U8
 * values where rounding and saturation turn (0, 1, a half, 1 less one, 1)
 */
static uint32_t test_value(uint32_t *s)
{
	static const uint8_t edge[JIT_TEST_EDGES] = { 0x00, 0x01, 0x40, 0x7f, 0x80, 0x81, 0xfe, 0xff };
	uint32_t v = test_rand(s), how = test_rand(s);

	/* a quarter of them floats where a U8 pack rounds, n/510 for n up to 600, some negative */
	if (!(v & JIT_TEST_FLOAT_PICK_MASK)) {
		float f = (float)(how % JIT_TEST_FLOAT_STEPS) / JIT_TEST_FLOAT_DIV;
		uint32_t b;

		if (how & JIT_TEST_FLOAT_NEG_FLAG)
			f = -f;
		memcpy(&b, &f, sizeof(b));
		return b;
	}
	for (unsigned int i = 0; i < JIT_U8_LANES; i++, how >>= JIT_TEST_EDGE_BITS)
		if (how & JIT_TEST_EDGE_FLAG)
			v = u8_set(v, i, edge[(how >> JIT_TEST_EDGE_PICK_SHIFT) & (JIT_TEST_EDGES - 1)]);
	return v;
}

/*
 * the self-test's extra state, beside the pool's registers: the MOE's offsets set a quarter of
 * the time (each 0 .. JIT_TEST_MOE_OFF_MAX), the locks at random with the task in a quad half
 * the time, phase 1 named half the time
 */
#define JIT_TEST_MOE_PICK_MASK		0x3u
#define JIT_TEST_MOE_OFF_MASK		0xfu
#define JIT_TEST_LOCKS_MASK		0xffu
#define JIT_TEST_QUAD_SERIAL		0x51u
#define JIT_TEST_LOCK_OWNERS		3	/* none, the test's quad, another */
#define JIT_TEST_QUAD_TASKS_MASK	0xfu

static void test_extra(struct sgxemu *e, struct sgxemu_task *t, struct sgxemu_quad *q,
		       uint32_t *x)
{
	static const uint64_t owners[JIT_TEST_LOCK_OWNERS] = {
		0, JIT_TEST_QUAD_SERIAL, JIT_TEST_QUAD_SERIAL + 1,
	};

	t->moe_off_on = false;
	memset(t->moe_off, 0, sizeof(t->moe_off));
	if (!(test_rand(x) & JIT_TEST_MOE_PICK_MASK))
		for (unsigned int k = 0; k < SGXEMU_MOE_OPERANDS; k++) {
			uint32_t r = test_rand(x);

			t->moe_off[k] = (r & 1) ? (int16_t)((r >> 1) & JIT_TEST_MOE_OFF_MASK) : 0;
			if (t->moe_off[k])
				t->moe_off_on = true;
		}
	e->locks_held = test_rand(x) & JIT_TEST_LOCKS_MASK;
	for (unsigned int n = 0; n < SGXEMU_LOCKS; n++) {
		e->lock_quad[n] = owners[test_rand(x) % JIT_TEST_LOCK_OWNERS];
		e->lock_tasks[n] = test_rand(x) & JIT_TEST_QUAD_TASKS_MASK;
	}
	q->serial = JIT_TEST_QUAD_SERIAL;
	t->quad = (test_rand(x) & 1) ? q : NULL;
	t->quad_idx = test_rand(x) % SGXEMU_QUAD_TASKS;
	t->has_phase1 = test_rand(x) & 1;
	t->phase1 = test_rand(x) & ~(uint32_t)(JIT_INSN_BYTES - 1);
}

/*
 * A USSE1 task's own state for the self-test: its internal registers and index registers,
 * the format control, and per operand slot an increment or a swizzle (usse1.h)
 */
static void test_usse1_state(struct sgxemu_task *p, uint32_t *x)
{
	for (unsigned int i = 0; i < USSE1_IREGS; i++)
		p->i[i] = test_value(x);
	for (unsigned int i = JIT_USSE1_IDX_FIRST; i < JIT_USSE1_IDXS; i++)
		p->idx[i] = test_rand(x) % JIT_REGS;
	p->fc = (uint8_t)(test_rand(x) & (USSE1_FC_EFO_F16_FLAG | USSE1_FC_C10_FLAG));
	for (unsigned int s = 0; s < USSE1_SLOTS; s++) {
		uint32_t r = test_rand(x);

		/* a quarter of them swizzled, the rest an increment from -2 to 2 */
		p->moe_swz[s] = !(r & JIT_TEST_USSE1_SWZ_PICK_MASK);
		p->moe_sel[s] = (uint8_t)(r >> JIT_TEST_USSE1_SEL_SHIFT);
		p->moe_inc[s] = (int8_t)((r >> JIT_TEST_USSE1_INC_SHIFT) % JIT_TEST_USSE1_INCS) -
				JIT_TEST_USSE1_INC_MAX;
	}
}

/* the USSE1 words the self-test ran as host instructions, not calls */
static uint64_t test_native_words;

uint64_t sgxemu_jit_selftest_native_words(void)
{
	return test_native_words;
}

int sgxemu_jit_selftest_word(struct sgxemu *e, uint64_t w, uint32_t seed)
{
	static struct jit_slot s;
	static struct sgxemu_task t, ref, init;
	static uint64_t last_w, last_resets;
	static bool last_moe;
	static jit_x86_stretch last_f;
	static struct sgxemu_pixel pix;
	static struct sgxemu_quad quad;
	static uint32_t sa[JIT_REGS];
	static struct {
		struct sgxemu_task t;
		uint32_t sa[JIT_REGS];
	} pool[JIT_TEST_POOL];
	static bool pool_made;
	struct jit_locks locks, own_locks;
	unsigned int pick;
	struct sgxemu_stats stats;
	bool r_own, r_ref;
	uint32_t x = JIT_PROBE_MUL;

	slot_forget(&s);
	s.w = w;
	if (!e->jit)
		return SGXEMU_JIT_TEST_NO_HANDLER;
	decode(e->jit, &s);
	/* a sample, a derivative or an emit needs a real pixel and quad: CHECK covers those */
	if (s.fn == s.base || ((s.fn == own_float || s.fn == own_float_form) && reaches_out(w)))
		return SGXEMU_JIT_TEST_NO_HANDLER;
	/* the registers: one of a pool of random states, made once */
	if (!pool_made) {
		for (unsigned int k = 0; k < JIT_TEST_POOL; k++) {
			struct sgxemu_task *p = &pool[k].t;

			memset(p, 0, sizeof(*p));
			for (unsigned int i = 0; i < JIT_REGS; i++) {
				p->r[i] = test_value(&x);
				p->pa[i] = test_value(&x);
				pool[k].sa[i] = test_value(&x);
			}
			for (unsigned int i = 0; i < SGXEMU_USSE_OUTPUTS; i++)
				p->o[i] = test_value(&x);
			for (unsigned int i = 0; i < SGXEMU_USSE_IREGS; i++)
				for (unsigned int l = 0; l < SGXEMU_USSE_IREG_LANES; l++)
					p->iv[i][l] = test_rand(&x);
			for (unsigned int i = 0; i < JIT_PREDS; i++)
				p->p[i] = test_rand(&x) & 1;
			if (e->jit->usse1)
				test_usse1_state(p, &x);
		}
		pool_made = true;
	}
	x = seed ? seed : JIT_PROBE_MUL;
	pick = test_rand(&x) % JIT_TEST_POOL;
	t = pool[pick].t;
	memcpy(e->sa[0], pool[pick].sa, sizeof(pool[pick].sa));
	/* one pc a word, so SGXEMU_JIT=2's function of it serves each state */
	t.pc = (uint32_t)hash64(w, JIT_WORD_HIGH_SHIFT) & ~(uint32_t)(JIT_INSN_BYTES - 1);
	t.link = test_rand(&x) & ~(uint32_t)(JIT_INSN_BYTES - 1);
	t.code_base = test_rand(&x) & ~(uint32_t)(JIT_INSN_BYTES - 1);
	t.pix = &pix;
	if (!e->jit->usse1)
		test_extra(e, &t, &quad, &x);
	/* with the offsets set, slot_run() gives a handler that doesn't apply them to base */
	if (t.moe_off_on && !s.moe_own)
		return SGXEMU_JIT_TEST_SAME;
	ref = t;
	init = t;
	memcpy(sa, e->sa[0], sizeof(sa));
	locks_take(e, &locks);
	stats = e->stats;
	e->err[0] = 0;
	r_own = s.fn(e, &t, &s);
	locks_take(e, &own_locks);
	{
		uint32_t own_sa[JIT_REGS];
		struct sgxemu_stats own_stats = e->stats;
		char own_err[SGXEMU_LOG_BYTES];
		struct jit_locks ref_locks;

		memcpy(own_err, e->err, sizeof(own_err));
		e->err[0] = 0;

		memcpy(own_sa, e->sa[0], sizeof(own_sa));
		memcpy(e->sa[0], sa, sizeof(sa));
		e->stats = stats;
		locks_put(e, &locks);
		r_ref = s.base(e, &ref, &s);
		locks_take(e, &ref_locks);
		if (r_own != r_ref || memcmp(&t, &ref, sizeof(t)) ||
		    memcmp(own_sa, e->sa[0], sizeof(own_sa)) ||
		    memcmp(&own_stats, &e->stats, sizeof(own_stats)) ||
		    strcmp(own_err, e->err) || !locks_same(&own_locks, &ref_locks))
			return SGXEMU_JIT_TEST_DIFFERS;
	}
	/* SGXEMU_JIT=2: a private word as a host function of one word, as a run under offsets
	 * takes it where they are set */
	if (e->jit->x86 && (s.info & JIT_INFO_PRIVATE_FLAG) &&
	    (!init.moe_off_on || (s.info & JIT_INFO_MOE_SAFE_FLAG))) {
		struct jit_x86_op op;
		jit_x86_stretch f;
		uint32_t ref_sa[JIT_REGS];
		struct sgxemu_stats ref_stats = e->stats;
		struct jit_locks ref_locks;

		bool own = false, moe = false;
		struct jit_x86_guard g;

		memcpy(ref_sa, e->sa[0], sizeof(ref_sa));
		locks_take(e, &ref_locks);
		/* a USSE1 word's function is made for the MOE state it runs under: each time */
		if (e->jit->usse1 || w != last_w || init.moe_off_on != last_moe ||
		    e->jit->st.x86_resets != last_resets) {
			if (e->jit->usse1) {
				own = x86_op1(&s, &init, &moe, &op);
				x86_guard1(&init, &g);
			} else
				x86_op(&s, &op, init.moe_off_on);
			last_f = jit_x86_compile(e->jit->x86, init.pc, &op, 1, own ? &g : NULL);
			if (!last_f) {
				x86_reset(e->jit);
				last_f = jit_x86_compile(e->jit->x86, init.pc, &op, 1, own ? &g : NULL);
			}
			last_w = w;
			last_moe = init.moe_off_on;
			last_resets = e->jit->st.x86_resets;
		}
		f = last_f;
		if (!f || (!r_ref && !(s.info & JIT_INFO_END_FLAG)))
			return SGXEMU_JIT_TEST_DIFFERS;
		t = init;
		memcpy(e->sa[0], sa, sizeof(sa));
		e->stats = stats;
		locks_put(e, &locks);
		if (f(e, &t) != (r_ref ? JIT_X86_RAN : JIT_X86_ENDED)) {
			locks_take(e, &own_locks);
			return SGXEMU_JIT_TEST_DIFFERS;
		}
		locks_take(e, &own_locks);
		if (memcmp(&t, &ref, sizeof(t)) || memcmp(ref_sa, e->sa[0], sizeof(ref_sa)) ||
		    memcmp(&ref_stats, &e->stats, sizeof(ref_stats)) ||
		    !locks_same(&own_locks, &ref_locks))
			return SGXEMU_JIT_TEST_DIFFERS;
		if (own) {
			/* another MOE state: the guard turns the function back, and nothing ran */
			struct sgxemu_task other = init;

			test_native_words++;
			other.moe_inc[test_rand(&x) % USSE1_SLOTS] ^= JIT_TEST_USSE1_MOE_FLIP;
			t = other;
			memcpy(e->sa[0], sa, sizeof(sa));
			e->stats = stats;
			if (f(e, &t) || memcmp(&t, &other, sizeof(t)) ||
			    memcmp(sa, e->sa[0], sizeof(sa)) || memcmp(&stats, &e->stats, sizeof(stats)))
				return SGXEMU_JIT_TEST_DIFFERS;
			memcpy(e->sa[0], ref_sa, sizeof(ref_sa));
			e->stats = ref_stats;
		}
	}
	return SGXEMU_JIT_TEST_SAME;
}
