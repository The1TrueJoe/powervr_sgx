// SPDX-License-Identifier: MIT
/* Copyright © 2026 Andrew Haines */

/*
 * sgxemu-edm: run debugfs edm_task lines (drm/powervr_sgx/pvrsgx_edm_task.c)
 * on the model, the way the bring-up harness runs them on the tablet, so a
 * probe can be tried on the PC first and its tablet result compared with the
 * model's afterwards.
 *
 *   sgxemu-edm [FILE]     one line per run, '#' lines are case names
 *
 * Each line: code=W0,W1,... (hex, low word first) and the harness's keys this
 * tool takes: fill=, wait_ms= (the timer's ticks, below), poke_off=, poke_val= (written after
 * the first EDM_POKE_INSNS instructions; the model has no time), the rest
 * ignored with a note; "run" ends the line. Parameters carry over from line to
 * line, as in the harness. The program's area sits at EDM_AREA_VA and the
 * probe area at EDM_PROBE_VA (the probes are built for these addresses with
 * AREA= and PROBE=), the event PDS program at area + pds_off (0x800) is the
 * harness's bare DOUTU to code base 15's offset 0, or pds_words='s words.
 * data0= is EVENT_PDS_DATA0 (1); kick=kick2|timer|none (timer=: the timer
 * starts it, the model's tick at once); wr=OFF:V,... are register writes
 * before the kick, wr2=OFF:V,... register writes after the first
 * EDM_POKE_INSNS instructions (after the poke; wr2_ms= is ignored), and
 * enable= is core 0's EVENT_PDS_ENABLE. With kick=timer the model's time moves from tick
 * to tick of the event timer for wait_ms= (100) of the model's time, at most
 * EDM_TIMER_TICKS_MAX ticks. One device serves every line, as the tablet's GPU does:
 * prereset=never runs without the reset before it (the master's soft-reset pulse), so
 * what survives a reset (the index registers, 0x4d10 b1, the secondaries) or a run (the
 * limited tasks' budget, a wedged EDM, a held lock) carries over; auto and always reset.
 * power=on (this line only) powers the device up first, as the harness's module load
 * does: a new batch on the tablet. Prints, per
 * run, the probe words that changed, the model's error, and the tasks counted in it.
 * SGXEMU_PROFILE names the part (default a31-mp2); the master's clock writes then enable
 * every core it has, as our kernel's do (pvrsgx_device.c, mp_clocks_on).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "testmem.h"
#include "../src/sgxemu_hw.h"

#define EDM_AREA_VA		0x00010000u
#define EDM_AREA_BYTES		0x2000u
#define EDM_EVENT_PDS_OFF	0x800u
#define EDM_PROBE_VA		0x00030000u
#define EDM_PROBE_BYTES		0x8000u
#define EDM_MAX_WORDS		512
#define EDM_MAX_PDS_WORDS	256
#define EDM_MAX_REGS		32
#define EDM_DEFAULT_DATA0	1u
/* the harness's EVENT_PDS_ENABLE (the kernel's SGX544 value, the timer's b29 in it) */
#define EDM_DEFAULT_ENABLE	0x2200c000u
#define EDM_CORE0_BANK		0x8000u
#define EDM_LINE_MAX		16384
#define EDM_DEFAULT_FILL	0x5a5a5a5au
#define EDM_POKE_INSNS		2000u
#define EDM_TICK_INSNS		20000u	/* a timer period's instructions at most */
#define EDM_RUN_INSNS		2000000u
#define EDM_MAX_CHANGED		64
#define EDM_CODE_BASE_KERNEL	15u
#define EDM_USE_CODE_BASE_DM3	(3u << 26)
#define EDM_USE_CODE_BASE_UNIT	64u
/* the harness's event program: DOUTU words 0x0000000f 0x04000000 0x00000001, MOVS, HALT */
#define EDM_DOUTU0_RAW		0x0000000fu
#define EDM_DOUTU1_RAW		0x04000000u
#define EDM_DOUTU2_RAW		0x00000001u
#define EDM_PDS_MOVS_DOUTU_RAW	0x07000185u
#define EDM_PDS_HALT_RAW	0xaf000000u
#define EDM_DEFAULT_WAIT_MS	100u
#define EDM_TIMER_TICKS_MAX	4096u
#define EDM_NS_PER_MS		1000000ull
#define EDM_RESET_PULSE_RAW	0x57fu
#define EDM_CLOCK_WRITE_4020	0x2aau
#define EDM_CLOCK_GATE_AUTO	2u	/* each core's 0x4004 field: automatic (0xa for the A31's two) */
#define EDM_DEFAULT_PROFILE	"a31-mp2"

enum edm_kick { EDM_KICK_KICK2, EDM_KICK_TIMER, EDM_KICK_NONE };

struct edm_params {
	uint32_t pds_words[EDM_MAX_PDS_WORDS];
	unsigned int npds;
	uint32_t pds_off;
	uint32_t data0;
	enum edm_kick kick;
	uint32_t timer;
	uint32_t wr_off[EDM_MAX_REGS], wr_val[EDM_MAX_REGS];
	unsigned int nwr;
	uint32_t wr2_off[EDM_MAX_REGS], wr2_val[EDM_MAX_REGS];
	unsigned int nwr2;
	uint32_t enable;
	uint32_t fill;
	uint32_t poke_off;
	uint32_t poke_val;
	int poke;
	uint32_t wait_ms;
	int prereset;			/* the reset before the run (auto and always) */
	int power_on;			/* power=on: a power-up before this run only */
};

static int mem_read(void *opaque, uint64_t pa, void *buf, size_t len)
{
	return testmem_read(opaque, pa, buf, len);
}

static int mem_write(void *opaque, uint64_t pa, const void *buf, size_t len)
{
	return testmem_write(opaque, pa, buf, len);
}

static void host_log(void *opaque, const char *line)
{
	if (getenv("SGXEMU_EDM_VERBOSE"))
		printf("  | %s\n", line);
}

static void irq(void *opaque, int level)
{
}

/* OFF:V,... into @off and @val; their count */
static unsigned int parse_regs(char *val, uint32_t *off, uint32_t *v)
{
	unsigned int n = 0;
	char *s2 = NULL;

	for (char *w = strtok_r(val, ",", &s2); w && n < EDM_MAX_REGS; w = strtok_r(NULL, ",", &s2)) {
		char *c = strchr(w, ':');

		if (!c)
			continue;
		*c++ = '\0';
		off[n] = (uint32_t)strtoul(w, NULL, 0);
		v[n++] = (uint32_t)strtoul(c, NULL, 0);
	}
	return n;
}

static struct testmem m;
static struct sgxemu *e;
static const struct sgxemu_profile *prof;

static void run_one(const uint32_t *code, unsigned int n, const struct edm_params *p)
{
	const struct sgxemu_host h = {
		.opaque = &m, .dma_read = mem_read, .dma_write = mem_write, .irq = irq, .log = host_log,
	};
	const uint32_t pds[] = {
		EDM_DOUTU0_RAW, EDM_DOUTU1_RAW, EDM_DOUTU2_RAW, 0, EDM_PDS_MOVS_DOUTU_RAW,
		EDM_PDS_HALT_RAW,
	};
	struct sgxemu_stats s, s0;
	unsigned int changed = 0;

	memset(&m, 0, sizeof(m));
	testmem_map_identity(&m);
	for (unsigned int i = 0; i < EDM_PROBE_BYTES; i += 4)
		testmem_w32(&m, EDM_PROBE_VA + i, p->fill);
	for (unsigned int i = 0; i < n; i++)
		testmem_w32(&m, EDM_AREA_VA + 4 * i, code[i]);
	if (p->npds)
		for (unsigned int i = 0; i < p->npds; i++)
			testmem_w32(&m, EDM_AREA_VA + p->pds_off + 4 * i, p->pds_words[i]);
	else
		for (unsigned int i = 0; i < sizeof(pds) / 4; i++)
			testmem_w32(&m, EDM_AREA_VA + p->pds_off + 4 * i, pds[i]);
	uint32_t gate = 0;

	if (!e) {
		const char *name = getenv("SGXEMU_PROFILE");

		prof = sgxemu_profile_find(name ? name : EDM_DEFAULT_PROFILE);
		if (!prof) {
			fprintf(stderr, "sgxemu-edm: no profile %s\n", name);
			exit(2);
		}
		e = sgxemu_create(prof, &h);
		if (getenv("SGXEMU_EDM_VERBOSE"))
			sgxemu_set_trace(e, SGXEMU_TRACE_TASKS_FLAG | SGXEMU_TRACE_INSNS_FLAG);
	} else if (p->power_on) {
		sgxemu_power_on(e);
	} else if (p->prereset) {
		sgxemu_write(e, SGX544_CR_MASTER_SOFT_RESET, EDM_RESET_PULSE_RAW);
		sgxemu_write(e, SGX544_CR_MASTER_SOFT_RESET, 0);
	}
	sgxemu_get_stats(e, &s0);
	sgxemu_clear_error(e);
	for (unsigned int c = 0; c < sgxemu_profile_cores(prof); c++)
		gate |= FIELD_PREP(SGX544_CR_MASTER_CLKGATECTL_4004_CORE_MASK(c), EDM_CLOCK_GATE_AUTO);
	sgxemu_write(e, SGX544_CR_MASTER_CORE,
		     FIELD_PREP(SGX544_CR_MASTER_CORE_ENABLED_MASK, sgxemu_profile_cores(prof) - 1));
	sgxemu_write(e, SGX544_CR_MASTER_CLKGATECTL_4020, EDM_CLOCK_WRITE_4020);
	sgxemu_write(e, SGX544_CR_MASTER_CLKGATECTL_4004, gate);
	sgxemu_write(e, SGX_CR_BIF_CTRL, 0);
	sgxemu_write(e, SGX_CR_BIF_DIR_LIST_BASE0, TESTMEM_PD_PA);
	sgxemu_write(e, SGX_CR_USE_CODE_BASE_0 + 4 * EDM_CODE_BASE_KERNEL,
		     EDM_AREA_VA / EDM_USE_CODE_BASE_UNIT | EDM_USE_CODE_BASE_DM3);
	sgxemu_write(e, SGX_CR_EVENT_PDS_BASE, EDM_AREA_VA + p->pds_off);
	sgxemu_write(e, EDM_CORE0_BANK + SGX_CR_EVENT_PDS_DATA0, p->data0);
	sgxemu_write(e, EDM_CORE0_BANK + SGX_CR_EVENT_PDS_ENABLE, p->enable);
	for (unsigned int i = 0; i < p->nwr; i++)
		sgxemu_write(e, p->wr_off[i], p->wr_val[i]);
	if (p->kick == EDM_KICK_KICK2)
		sgxemu_write(e, EDM_CORE0_BANK + SGX544_CR_EVENT_KICK2, SGX_CR_EVENT_KICK2_NOW_FLAG);
	else if (p->kick == EDM_KICK_TIMER)
	{
		sgxemu_write(e, EDM_CORE0_BANK + SGX_CR_EVENT_TIMER, p->timer);
		/* the model's time moves to the first tick at once */
		sgxemu_set_time(e, sgxemu_next_event_ns(e));
	}
	if (p->kick == EDM_KICK_TIMER) {
		uint64_t end = sgxemu_next_event_ns(e) + p->wait_ms * EDM_NS_PER_MS;

		/* tick by tick for wait_ms */
		for (unsigned int i = 0; i < EDM_TIMER_TICKS_MAX && sgxemu_next_event_ns(e) <= end; i++) {
			sgxemu_run(e, EDM_TICK_INSNS);
			sgxemu_set_time(e, sgxemu_next_event_ns(e));
		}
	}
	if (p->poke || p->nwr2)
		sgxemu_run(e, EDM_POKE_INSNS);
	if (p->poke)
		testmem_w32(&m, EDM_PROBE_VA + p->poke_off, p->poke_val);
	for (unsigned int i = 0; i < p->nwr2; i++)
		sgxemu_write(e, p->wr2_off[i], p->wr2_val[i]);
	sgxemu_run(e, EDM_RUN_INSNS);
	for (unsigned int i = 0; i < EDM_PROBE_BYTES; i += 4) {
		uint32_t v = testmem_r32(&m, EDM_PROBE_VA + i);

		if (v != p->fill && changed++ < EDM_MAX_CHANGED)
			printf("  +0x%04x 0x%08x\n", i, v);
	}
	sgxemu_get_stats(e, &s);
	printf("  %u words differ; event tasks %llu, emitted %llu, stalled %llu, faults %llu%s%s%s\n",
	       changed, (unsigned long long)(s.event_tasks - s0.event_tasks),
	       (unsigned long long)(s.emitted_tasks - s0.emitted_tasks),
	       (unsigned long long)(s.stalled_tasks - s0.stalled_tasks),
	       (unsigned long long)(s.mmu_faults - s0.mmu_faults),
	       sgxemu_busy(e) ? ", still busy" : "", sgxemu_last_error(e)[0] ? "; error: " : "",
	       sgxemu_last_error(e));
}

int main(int argc, char **argv)
{
	static char line[EDM_LINE_MAX];
	static uint32_t code[EDM_MAX_WORDS];
	static struct edm_params p = {
		.fill = EDM_DEFAULT_FILL, .pds_off = EDM_EVENT_PDS_OFF, .data0 = EDM_DEFAULT_DATA0,
		.enable = EDM_DEFAULT_ENABLE, .wait_ms = EDM_DEFAULT_WAIT_MS, .prereset = 1,
	};
	FILE *f = argc > 1 ? fopen(argv[1], "r") : stdin;

	if (!f) {
		perror(argv[1]);
		return 1;
	}
	while (fgets(line, sizeof(line), f)) {
		unsigned int n = 0;
		char *save = NULL;

		if (line[0] == '#') {
			fputs(line, stdout);
			continue;
		}
		for (char *tok = strtok_r(line, " \t\n", &save); tok; tok = strtok_r(NULL, " \t\n", &save)) {
			char *val = strchr(tok, '=');

			if (!val)
				continue;
			*val++ = '\0';
			if (!strcmp(tok, "code")) {
				char *s2 = NULL;

				n = 0;
				for (char *w = strtok_r(val, ",", &s2); w && n < EDM_MAX_WORDS;
				     w = strtok_r(NULL, ",", &s2))
					code[n++] = (uint32_t)strtoul(w, NULL, 16);
			} else if (!strcmp(tok, "pds_words")) {
				char *s2 = NULL;

				p.npds = 0;
				for (char *w = strtok_r(val, ",", &s2); w && p.npds < EDM_MAX_PDS_WORDS;
				     w = strtok_r(NULL, ",", &s2))
					p.pds_words[p.npds++] = (uint32_t)strtoul(w, NULL, 16);
			} else if (!strcmp(tok, "pds_off")) {
				p.pds_off = (uint32_t)strtoul(val, NULL, 0);
			} else if (!strcmp(tok, "data0")) {
				p.data0 = (uint32_t)strtoul(val, NULL, 0);
			} else if (!strcmp(tok, "kick")) {
				p.kick = !strcmp(val, "timer") ? EDM_KICK_TIMER :
					 !strcmp(val, "none") ? EDM_KICK_NONE : EDM_KICK_KICK2;
			} else if (!strcmp(tok, "timer")) {
				p.timer = (uint32_t)strtoul(val, NULL, 0);
			} else if (!strcmp(tok, "wr")) {
				p.nwr = parse_regs(val, p.wr_off, p.wr_val);
			} else if (!strcmp(tok, "wr2")) {
				p.nwr2 = parse_regs(val, p.wr2_off, p.wr2_val);
			} else if (!strcmp(tok, "enable")) {
				p.enable = (uint32_t)strtoul(val, NULL, 0);
			} else if (!strcmp(tok, "fill")) {
				p.fill = (uint32_t)strtoul(val, NULL, 0);
			} else if (!strcmp(tok, "poke_off")) {
				p.poke_off = (uint32_t)strtoul(val, NULL, 0) % EDM_PROBE_BYTES;
			} else if (!strcmp(tok, "poke_val")) {
				p.poke_val = (uint32_t)strtoul(val, NULL, 0);
			} else if (!strcmp(tok, "wait_ms")) {
				p.wait_ms = (uint32_t)strtoul(val, NULL, 0);
			} else if (!strcmp(tok, "power")) {
				p.power_on = !strcmp(val, "on");
			} else if (!strcmp(tok, "prereset")) {
				p.prereset = strcmp(val, "never") != 0;
			} else if (!strcmp(tok, "poke_ms")) {
				p.poke = strtoul(val, NULL, 0) != 0;
			}
		}
		if (n)
			run_one(code, n, &p);
		p.power_on = 0;
	}
	if (e)
		sgxemu_destroy(e);
	return 0;
}
