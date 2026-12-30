// SPDX-License-Identifier: MIT
/* Copyright © 2026 Andrew Haines */

/*
 * The register window: the master and the cores' banks, what bank 0 is, the
 * reset, the clocks, the event registers and the interrupt line, and the done
 * bits the units report (docs/porting/sgx544-emulator.md, "The register
 * window"). Bank 0's rules are sgx544-a31.md's "What bank 0 is": a write goes
 * to every core (and to the master where the master has the register), a read
 * comes from the master where it has the register, else from core 0.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pixel.h"
#include "sgx545.h"
#include "usse2_jit.h"

#define NS_PER_S			1000000000ull

void sgxemu_logf(struct sgxemu *e, uint32_t cls, const char *fmt, ...)
{
	char line[SGXEMU_LOG_BYTES];
	va_list ap;

	if (!(e->trace & cls) || !e->host.log)
		return;
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	e->host.log(e->host.opaque, line);
}

void sgxemu_fail(struct sgxemu *e, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(e->err, sizeof(e->err), fmt, ap);
	va_end(ap);
	if (e->host.log)
		e->host.log(e->host.opaque, e->err);
}

/* ---- which registers the master holds -------------------------------- */

static bool is_dir_list(uint32_t off)
{
	return off == SGX_CR_BIF_DIR_LIST_BASE0 ||
	       (off >= SGX_CR_BIF_DIR_LIST_BASE1 &&
		off < SGX_CR_BIF_DIR_LIST_BASE1 + 4 * (SGX_MAX_DIR_LISTS - 1));
}

/* The registers bank 0 reads and writes in the master's copy only (sgx544-a31.md "What bank 0 is"). */
static bool master_only(uint32_t off)
{
	switch (off) {
	case SGX_CR_EVENT_STATUS:
	case SGX_CR_EVENT_STATUS2:
	case SGX_CR_EVENT_HOST_ENABLE:
	case SGX_CR_EVENT_HOST_ENABLE2:
	case SGX_CR_EVENT_HOST_CLEAR:
	case SGX_CR_EVENT_HOST_CLEAR2:
	case SGX_CR_EVENT_PDS_ENABLE:
		return true;
	}
	return false;
}

struct sgxemu_bank *sgxemu_bank0(struct sgxemu *e)
{
	return e->p->master ? &e->master : &e->core[0];
}

/* ---- the interrupt ------------------------------------------------------ */

static uint32_t pending(const struct sgxemu_bank *b)
{
	return (b->w[SGX_CR_EVENT_STATUS / 4] & b->w[SGX_CR_EVENT_HOST_ENABLE / 4] &
		~SGX_CR_EVENT_STATUS_MASTER_INTERRUPT_FLAG) |
	       (b->w[SGX_CR_EVENT_STATUS2 / 4] & b->w[SGX_CR_EVENT_HOST_ENABLE2 / 4]);
}

static void set_b31(struct sgxemu_bank *b)
{
	uint32_t *st = &b->w[SGX_CR_EVENT_STATUS / 4];

	if (pending(b))
		*st |= SGX_CR_EVENT_STATUS_MASTER_INTERRUPT_FLAG;
	else
		*st &= ~SGX_CR_EVENT_STATUS_MASTER_INTERRUPT_FLAG;
}

/*
 * Each bank's b31 follows its own status and enable; the line follows bank 0's
 * (a core's own enable raises its b31 but not the line: "The event timer and
 * the interrupt"). TI's wrapper holds it back until OCP_DEBUG_CONFIG b31.
 */
/* TI's OCP wrapper is there: an SoC front end and a profile that has it (sgx544-omap4470.md) */
static bool ocp_wrapper(const struct sgxemu *e)
{
	return e->p->wrapper == SGXEMU_WRAPPER_TI_OCP && !e->host.no_wrapper;
}

void sgxemu_update_irq(struct sgxemu *e)
{
	int level;

	if (e->p->master)
		set_b31(&e->master);
	for (unsigned int c = 0; c < e->p->cores; c++)
		set_b31(&e->core[c]);
	level = !!(sgxemu_bank0(e)->w[SGX_CR_EVENT_STATUS / 4] &
		   SGX_CR_EVENT_STATUS_MASTER_INTERRUPT_FLAG);
	if (ocp_wrapper(e) && !(e->ocp_debug_config & SGX_OCP_DEBUG_CONFIG_INT_BYPASS_FLAG))
		level = 0;
	if (level != e->irq_level) {
		e->irq_level = level;
		if (e->host.irq)
			e->host.irq(e->host.opaque, level);
	}
}

/*
 * A unit on core @core reports @bits in @status_reg (EVENT_STATUS or
 * EVENT_STATUS2): the core's copy and the master's take them (the timer's
 * event showed in both, "The event timer and the interrupt"), and an event the
 * EDM is enabled for starts the event program.
 */
void sgxemu_raise(struct sgxemu *e, unsigned int core, uint32_t status_reg, uint32_t bits)
{
	uint32_t rising = bits & ~e->core[core].w[status_reg / 4];
	uint32_t mrising = e->p->master ? bits & ~e->master.w[status_reg / 4] : 0;

	sgxemu_ring(e, SGXEMU_RING_RAISE, status_reg, bits);
	e->core[core].w[status_reg / 4] |= bits;
	if (e->p->master)
		e->master.w[status_reg / 4] |= bits;
	sgxemu_update_irq(e);
	if (status_reg == SGX_CR_EVENT_STATUS && (rising || mrising))
		sgxemu_edm_event(e, core, rising, mrising);
}

/* ---- reset values ------------------------------------------------------- */

static void core_reset(struct sgxemu *e, unsigned int c)
{
	struct sgxemu_bank *b = &e->core[c];
	uint32_t clk = b->w[SGX_CR_CLKGATECTL / 4], clk2 = b->w[SGX_CR_CLKGATECTL2 / 4];

	memset(b, 0, sizeof(*b));
	/* the clock-gating registers keep their values over the master's reset ("The MP reset") */
	b->w[SGX_CR_CLKGATECTL / 4] = clk;
	b->w[SGX_CR_CLKGATECTL2 / 4] = clk2;
	b->w[e->p->core_id_off / 4] = e->p->core_id;
	b->w[e->p->core_rev_off / 4] = e->p->core_rev;
	if (e->p->family == SGXEMU_FAMILY_SGX544) {
		b->w[SGX_CR_BIF_CTRL / 4] = SGX544_CR_BIF_CTRL_RESET_RAW;
		b->w[SGX_CR_POWER / 4] = SGX_CR_POWER_PIPE_DISABLE_FLAG;
		b->w[SGX544_CR_0AB8 / 4] = SGX544_CR_0AB8_RESET_RAW;
		b->w[SGX544_CR_0804 / 4] = SGX544_CR_0804_RESET_RAW;
		b->w[SGX544_CR_0BB4 / 4] = SGX544_CR_0BB4_RESET_RAW;
	}
}

static void master_reset(struct sgxemu *e)
{
	struct sgxemu_bank *m = &e->master;

	memset(m, 0, sizeof(*m));
	if (!e->p->master)
		return;
	m->w[(SGX544_CR_MASTER_CORE - SGX_MASTER_BANK_OFF) / 4] = SGX544_CR_MASTER_CORE_RESET_RAW;
	m->w[(SGX544_CR_MASTER_CORE_ID - SGX_MASTER_BANK_OFF) / 4] = e->p->master_core_id;
	m->w[(SGX544_CR_MASTER_CORE_REVISION - SGX_MASTER_BANK_OFF) / 4] = e->p->master_core_rev;
	m->w[(SGX544_CR_MASTER_CLKGATESTATUS_4008 - SGX_MASTER_BANK_OFF) / 4] =
		e->p->master_clkgate_4008 ?: SGX544_CR_MASTER_CLKGATESTATUS_4008_RAW_FOR(e->p->cores);
	m->w[(SGX544_CR_MASTER_4808 - SGX_MASTER_BANK_OFF) / 4] = SGX544_CR_MASTER_4808_RESET_RAW;
	m->w[(SGX544_CR_MASTER_4144 - SGX_MASTER_BANK_OFF) / 4] = SGX544_CR_MASTER_4144_RESET_RAW;
	m->w[(SGX544_CR_MASTER_SLC_CTRL - SGX_MASTER_BANK_OFF) / 4] = SGX544_CR_MASTER_SLC_CTRL_RESET_RAW;
	m->w[(SGX544_CR_MASTER_SLC_CTRL_BYPASS - SGX_MASTER_BANK_OFF) / 4] =
		SGX544_CR_MASTER_SLC_CTRL_BYPASS_RESET_RAW;
	m->w[(SGX544_CR_MASTER_SLC_STATUS - SGX_MASTER_BANK_OFF) / 4] = SGX544_CR_MASTER_SLC_STATUS_RESET_RAW;
	m->w[(SGX544_CR_MASTER_SLC_CMD - SGX_MASTER_BANK_OFF) / 4] = SGX544_CR_MASTER_SLC_CMD_RESET_RAW;
}

/*
 * The cores MASTER_CORE's value enables: its field + 1 (the cores - 1, sgx544-a31.md), at
 * most the part's; every core of a part with no master.
 */
static unsigned int master_cores_on(const struct sgxemu *e, uint32_t v)
{
	unsigned int n = FIELD_GET(SGX544_CR_MASTER_CORE_ENABLED_MASK, v) + 1;

	if (!e->p->master || n > e->p->cores)
		return e->p->cores;
	return n;
}

/* What a reset does to the work in flight: the task stops, the queues empty, the EDM may start again. */
static void edm_reset(struct sgxemu *e)
{
	e->task_live = false;
	e->edm_running = false;
	e->edm_wedged = false;
	e->event_pending = 0;
	e->emit_n = 0;
	e->emit_held = 0;
	e->tasks_ended_fa44 = 0;
	e->dcu_pending = 0;
	e->doorbells = 0;
	e->timer_starts = 0;
	e->limited_ops = 0;
	e->edm_refused = false;
	/* the secondaries take an EDM task's writes again only after the next DOUTD load */
	memset(e->sa_loaded, 0, sizeof(e->sa_loaded));
}

void sgxemu_power_on(struct sgxemu *e)
{
	if (e->jit)
		sgxemu_jit_epoch(e);
	memset(e->core, 0, sizeof(e->core));
	master_reset(e);
	for (unsigned int c = 0; c < e->p->cores; c++)
		core_reset(e, c);
	e->clocks_on = !e->p->clocks_off_at_power_on;
	e->cores_on = master_cores_on(e, e->master.w[(SGX544_CR_MASTER_CORE - SGX_MASTER_BANK_OFF) / 4]);
	e->ocp_debug_config = 0;
	e->timer_base_ns = e->now_ns;
	for (unsigned int c = 0; c < SGX_MAX_CORES; c++)
		e->event_timer_next_ns[c] = UINT64_MAX;
	edm_reset(e);
	/* only the power-up frees a held lock, not the soft reset (edm_reset()) */
	e->locks_held = 0;
	memset(e->lock_quad, 0, sizeof(e->lock_quad));
	memset(e->lock_tasks, 0, sizeof(e->lock_tasks));
	for (unsigned int c = 0; c < SGX_MAX_CORES; c++)
		for (unsigned int i = 0; i < SGXEMU_IDX_REGS; i++)
			e->idx[c][i] = SGXEMU_IDX_POWER_ON_RAW;
	e->err[0] = 0;
	sgxemu_update_irq(e);
}

/* ---- time ---------------------------------------------------------------- */

static uint64_t clocks_to_ns(const struct sgxemu *e, uint64_t clocks)
{
	return clocks * NS_PER_S / e->p->clock_hz;
}

static uint32_t timer_now(const struct sgxemu *e)
{
	uint64_t clocks = (e->now_ns - e->timer_base_ns) * e->p->clock_hz / NS_PER_S;

	return (uint32_t)(clocks / SGX_TIMER_CORE_CLOCKS_PER_TICK);
}

/* EVENT_TIMER written on core @c: b24 runs it, b0-23 its period in core clocks. */
static void event_timer_set(struct sgxemu *e, unsigned int c, uint32_t v)
{
	uint32_t period = FIELD_GET(SGX_CR_EVENT_TIMER_PERIOD_MASK, v);

	/* only core 0's timer was seen to run ("The event timer and the interrupt") */
	if (c || !(v & SGX_CR_EVENT_TIMER_RUN_FLAG) || !period)
		e->event_timer_next_ns[c] = UINT64_MAX;
	else
		e->event_timer_next_ns[c] = e->now_ns + clocks_to_ns(e, period);
}

void sgxemu_set_time(struct sgxemu *e, uint64_t now_ns)
{
	if (now_ns < e->now_ns)
		return;
	e->now_ns = now_ns;
	for (unsigned int c = 0; c < e->p->cores; c++) {
		uint32_t v = e->core[c].w[SGX_CR_EVENT_TIMER / 4];
		uint64_t period_ns;

		if (e->event_timer_next_ns[c] > now_ns)
			continue;
		period_ns = clocks_to_ns(e, FIELD_GET(SGX_CR_EVENT_TIMER_PERIOD_MASK, v));
		/* one event however many periods passed: the host may have been away */
		e->event_timer_next_ns[c] += period_ns ? ((now_ns - e->event_timer_next_ns[c]) /
							  period_ns + 1) * period_ns : 0;
		if (e->p->family != SGXEMU_FAMILY_SGX544) {
			sgxemu_raise(e, c, SGX_CR_EVENT_STATUS, SGX_CR_EVENT_STATUS_TIMER_FLAG);
			continue;
		}
		/* hardware (round 3): each period starts the event program, b29 set or not */
		e->core[c].w[SGX_CR_EVENT_STATUS / 4] |= SGX_CR_EVENT_STATUS_TIMER_FLAG;
		if (e->p->master)
			e->master.w[SGX_CR_EVENT_STATUS / 4] |= SGX_CR_EVENT_STATUS_TIMER_FLAG;
		sgxemu_update_irq(e);
		sgxemu_edm_timer(e, c);
	}
}

uint64_t sgxemu_next_event_ns(const struct sgxemu *e)
{
	uint64_t t = UINT64_MAX;

	for (unsigned int c = 0; c < e->p->cores; c++)
		if (e->event_timer_next_ns[c] < t)
			t = e->event_timer_next_ns[c];
	return t;
}

/* ---- a core's registers and their side effects ------------------------- */

/*
 * A DPM state/control op's done bits. The microkernel simulator held them back until
 * 0x0204 was programmed; our kernel's clear runs before it writes 0x0204 (0 for one
 * sample) and gets its done bits on the hardware, so the model raises them at once.
 */
static void dpm_op(struct sgxemu *e, unsigned int c, uint32_t v, uint32_t store, uint32_t clear,
		   uint32_t load)
{
	uint32_t bits = 0;

	if (v & SGX_CR_DPM_STATE_CTL_STORE_FLAG)
		bits |= store;
	if (v & SGX_CR_DPM_STATE_CTL_CLEAR_FLAG)
		bits |= clear;
	if (v & SGX_CR_DPM_STATE_CTL_LOAD_FLAG)
		bits |= load;
	if (bits)
		sgxemu_raise(e, c, SGX_CR_EVENT_STATUS, bits);
}

static void inv_done(struct sgxemu *e, unsigned int c, uint32_t v, uint32_t bits)
{
	if (v & SGX_CR_PDS_INV_REQ_FLAG)
		e->core[c].w[SGX_CR_INV_DONE / 4] |= bits;
}

static void core_write(struct sgxemu *e, unsigned int c, uint32_t off, uint32_t v)
{
	struct sgxemu_bank *b = &e->core[c];
	bool sgx530 = sgxemu_layout_530(e->p);

	if (e->p->ops && e->p->ops->write(e, c, off, v))
		return;
	switch (off) {
	case SGX_CR_EVENT_HOST_CLEAR:
		b->w[SGX_CR_EVENT_STATUS / 4] &= ~v;
		sgxemu_update_irq(e);
		return;
	case SGX_CR_EVENT_HOST_CLEAR2:
		b->w[SGX_CR_EVENT_STATUS2 / 4] &= ~v;
		sgxemu_update_irq(e);
		return;
	case SGX_CR_EVENT_STATUS:
		/* model: a write sets the software event, as the microkernel raises it */
		b->w[off / 4] |= v & SGX_CR_EVENT_STATUS_SW_EVENT_FLAG;
		sgxemu_update_irq(e);
		return;
	case SGX_CR_EVENT_HOST_ENABLE:
	case SGX_CR_EVENT_HOST_ENABLE2:
		b->w[off / 4] = v;
		sgxemu_update_irq(e);
		return;
	case SGX_CR_EVENT_PDS_ENABLE:
		/* b14 doesn't stick in core 0's ("The first task ran") */
		b->w[off / 4] = v & (e->p->family == SGXEMU_FAMILY_SGX544 ?
				     SGX544_CORE_EVENT_PDS_ENABLE_HOLDS_RAW : ~0u);
		return;
	case SGX_CR_EVENT_TIMER:
		b->w[off / 4] = v;
		event_timer_set(e, c, v);
		return;
	case SGX544_CR_EVENT_KICK2:
		if (e->p->family == SGXEMU_FAMILY_SGX544 && (v & SGX_CR_EVENT_KICK2_NOW_FLAG))
			sgxemu_edm_kick(e, c, SGXEMU_PDS_IN0_RAW_KICK2);
		return;
	case SGX545_CR_EVENT_KICK2:
		if (e->p->family == SGXEMU_FAMILY_SGX545 && (v & SGX_CR_EVENT_KICK2_NOW_FLAG))
			sgxemu_edm_kick(e, c, 0);
		else
			b->w[off / 4] = v;
		return;
	case SGX_CR_EVENT_KICK:
		/*
		 * the SGX545's and SGX530's start, by its NOW bit; on the SGX544 the doorbell
		 * (hardware, round 3: any value starts the event program, EVENT_KICKER mapped)
		 */
		if (e->p->family != SGXEMU_FAMILY_SGX544) {
			if (v & SGX_CR_EVENT_KICK_NOW_FLAG)
				sgxemu_edm_kick(e, c, 0);
			return;
		}
		sgxemu_edm_doorbell(e, c);
		return;
	case SGX_CR_SOFT_RESET:
		b->w[off / 4] = v;
		if (c == 0 && e->p->isa == SGXEMU_ISA_USSE1) {
			/*
			 * model: on the USSE1 cores a soft reset of the USE is the kernel's
			 * recovery (pvrsgx_reset()): the EDM starts tasks again, and the request
			 * that faulted, which the model abandoned rather than stalled, is gone
			 * with its fault, as the kernel expects once it completes on its scratch
			 * page. The microkernel's own unit resets (the TA's at a first kick)
			 * leave its task running.
			 */
			if (!(v & (sgx530 ? SGX530_CR_SOFT_RESET_USE_RESET_FLAG :
					  SGX_CR_SOFT_RESET_USE_RESET_FLAG)))
				return;
			edm_reset(e);
			if (e->p->family == SGXEMU_FAMILY_SGX535)
				sgxemu_3d545_use_reset(e);
			b->w[SGX_CR_BIF_INT_STAT / 4] &= ~(SGX_CR_BIF_INT_STAT_FAULT_REQ_MASK |
							   SGX530_CR_BIF_INT_STAT_RW_FLAG |
							   SGX_CR_BIF_INT_STAT_FAULT_TYPE_MASK);
		} else if (v && c == 0) {
			e->task_live = false;
			e->edm_running = false;
		}
		return;
	case SGX_CR_BIF_CTRL:
		if (v & SGX_CR_BIF_CTRL_CLEAR_FAULT_FLAG)
			b->w[SGX_CR_BIF_INT_STAT / 4] = 0;
		b->w[off / 4] = v & ~(SGX_CR_BIF_CTRL_CLEAR_FAULT_FLAG | SGX_CR_BIF_CTRL_INVALDC_FLAG);
		return;
	case SGX_CR_PDS_INV0:
		inv_done(e, c, v, sgx530 ? SGX530_CR_INV_DONE_PDS0_RAW : SGX_CR_INV_DONE_PDS0_RAW);
		return;
	case SGX_CR_PDS_INV1:
		inv_done(e, c, v, sgx530 ? SGX530_CR_INV_DONE_PDS1_RAW : SGX_CR_INV_DONE_PDS1_RAW);
		return;
	case SGX_CR_PDS_INV2:
	case SGX_CR_PDS_INV3:
		if (!sgx530)
			break;
		inv_done(e, c, v, off == SGX_CR_PDS_INV2 ? SGX530_CR_INV_DONE_PDS2_RAW :
							  SGX530_CR_INV_DONE_PDS3_RAW);
		return;
	case SGX_CR_PDS_INV_CSC:
		inv_done(e, c, v, sgx530 ? SGX530_CR_INV_DONE_CSC_RAW : SGX_CR_INV_DONE_CSC_RAW);
		return;
	case SGX_CR_USE_INVAL:
		inv_done(e, c, v, SGX_CR_INV_DONE_USE_RAW);
		return;
	case SGX_CR_INV_DONE_ACK:
		/* the done bits behave as levels (sgxsim.py) */
		return;
	case SGX544_CR_DCU_INVAL:
		if (v & SGX544_CR_DCU_INVAL_START_FLAG)
			sgxemu_raise(e, c, SGX_CR_EVENT_STATUS2, SGX544_CR_EVENT_STATUS2_DCU_INVAL_FLAG);
		return;
	case SGX544_CR_0804:
		/* SGX535: b28 invalidates the data cache (none modeled), done at once in b26 */
		if (e->p->family == SGXEMU_FAMILY_SGX535) {
			b->w[off / 4] = v & ~SGX535_CR_0804_DC_INVAL_FLAG;
			if (v & SGX535_CR_0804_DC_INVAL_FLAG)
				sgxemu_raise(e, c, SGX_CR_EVENT_STATUS,
					     SGX535_CR_EVENT_STATUS_DC_INVAL_DONE_FLAG);
			return;
		}
		b->w[off / 4] = v & ~SGX_CR_0804_MADD_INVAL_FLAG;
		if (v & SGX_CR_0804_MADD_INVAL_FLAG)
			sgxemu_raise(e, c, SGX_CR_EVENT_STATUS, SGX_CR_EVENT_STATUS_TCU_INVAL_FLAG);
		return;
	case SGX544_CR_TCU_INVAL:
		if (v & SGX544_CR_TCU_INVAL_START_FLAG)
			sgxemu_raise(e, c, SGX_CR_EVENT_STATUS, SGX_CR_EVENT_STATUS_TCU_INVAL_FLAG);
		return;
	case SGX_CR_DPM_TA_FREE_LOAD:
		if (v & SGX_CR_DPM_FREE_LOAD_RUN_FLAG)
			sgxemu_raise(e, c, SGX_CR_EVENT_STATUS2, SGX_CR_EVENT_STATUS2_TA_FREE_LOADED_FLAG);
		return;
	case SGX_CR_DPM_3D_FREE_LOAD:
		if (v & SGX_CR_DPM_FREE_LOAD_RUN_FLAG)
			sgxemu_raise(e, c, SGX_CR_EVENT_STATUS2, SGX_CR_EVENT_STATUS2_3D_FREE_LOADED_FLAG);
		return;
	case SGX_CR_DPM_TA_STATE_CTL:
		dpm_op(e, c, v, SGX_DPM_TA_STORE_DONE_RAW, SGX_DPM_TA_CLEAR_DONE_RAW,
		       SGX_DPM_TA_LOAD_DONE_RAW);
		return;
	case SGX_CR_DPM_3D_STATE_CTL:
		dpm_op(e, c, v, SGX_DPM_3D_STORE_DONE_RAW, SGX_DPM_3D_CLEAR_DONE_RAW,
		       SGX_DPM_3D_LOAD_DONE_RAW);
		return;
	case SGX_CR_OTPM:
		if (v & SGX_CR_OTPM_INVAL_FLAG) {
			sgxemu_raise(e, c, SGX_CR_EVENT_STATUS, SGX_CR_EVENT_STATUS_OTPM_INVAL_FLAG);
			sgxemu_raise(e, c, SGX_CR_EVENT_STATUS2, SGX_CR_EVENT_STATUS2_OTPM_INVAL_FLAG);
		}
		if (v & SGX_CR_OTPM_LOAD_FLAG)
			sgxemu_raise(e, c, SGX_CR_EVENT_STATUS, SGX_CR_EVENT_STATUS_OTPM_LOADED_FLAG);
		if (v & SGX_CR_OTPM_FLUSH_FLAG)
			sgxemu_raise(e, c, SGX_CR_EVENT_STATUS, SGX_CR_EVENT_STATUS_OTPM_FLUSHED_FLAG);
		if (v & SGX_CR_OTPM_CLEAR_FLAG)
			sgxemu_raise(e, c, SGX_CR_EVENT_STATUS2, SGX_CR_EVENT_STATUS2_OTPM_CLEAR_FLAG);
		return;
	case SGX_CR_TPC:
		b->w[off / 4] = v & ~SGX_CR_TPC_FLUSH_FLAG;
		if (v & SGX_CR_TPC_FLUSH_FLAG)
			sgxemu_raise(e, c, SGX_CR_EVENT_STATUS, SGX_CR_EVENT_STATUS_TPC_FLUSH_FLAG);
		return;
	case SGX544_CR_DPM_COMMIT:
		if (v & SGX544_CR_DPM_COMMIT_RUN_FLAG)
			sgxemu_raise(e, c, SGX_CR_EVENT_STATUS, SGX_CR_EVENT_STATUS_DPM_COMMIT_FLAG);
		return;
	}
	if (off == e->p->core_id_off || off == e->p->core_rev_off)
		return;
	b->w[off / 4] = v;
}

static uint32_t core_read(struct sgxemu *e, unsigned int c, uint32_t off)
{
	const struct sgxemu_bank *b = &e->core[c];

	switch (off) {
	case SGX_CR_TIMER:
		/* core 1 counts only while clocked; the model counts core 0's alone (G) */
		return c ? 0 : timer_now(e);
	case SGX_CR_CLKGATESTATUS:
		/* automatic gating at idle reads 0, and nothing is clocked between tasks */
		return 0;
	case SGX_CR_BIF_INT_STAT:
		return b->w[off / 4] | (sgxemu_layout_530(e->p) ?
					SGX530_CR_BIF_INT_STAT_FLUSH_COMPLETE_FLAG :
					SGX_CR_BIF_INT_STAT_FLUSH_COMPLETE_FLAG);
	case SGX544_CR_EDM_BUSY_A:
		/*
		 * hardware (round 4): b16 clears once an event comes while a stalled task holds
		 * the EDM (a limited task past the ten operations, then the next timer start or
		 * KICK2); the stall alone leaves it set
		 */
		if (e->p->family == SGXEMU_FAMILY_SGX544)
			return (c == 0 && e->edm_refused ? 0 : SGX544_CR_EDM_BUSY_IDLE_RAW) |
			       FIELD_PREP(SGX544_CR_EDM_BUSY_A_ENDS_MASK, c ? 0 : e->tasks_ended_fa44);
		break;
	case SGX544_CR_0B04:
		/* hardware (round 3): b0 set in every bank, at rest and at once after an idf */
		if (e->p->family == SGXEMU_FAMILY_SGX544)
			return SGX544_CR_0B04_B0_FLAG;
		break;
	case SGX544_CR_EDM_BUSY_B:
		if (e->p->family == SGXEMU_FAMILY_SGX544)
			return SGX544_CR_EDM_BUSY_IDLE_RAW;
		break;
	}
	return b->w[off / 4];
}

/* ---- the master's own registers ---------------------------------------- */

static void master_write(struct sgxemu *e, uint32_t off, uint32_t v)
{
	struct sgxemu_bank *m = &e->master;
	uint32_t moff = off & (SGX_BANK_BYTES - 1);

	switch (off) {
	case SGX544_CR_MASTER_CORE_ID:
	case SGX544_CR_MASTER_CORE_REVISION:
	case SGX544_CR_MASTER_CLKGATESTATUS_4008:
		return;
	case SGX544_CR_MASTER_CORE:
		m->w[moff / 4] = v;
		/*
		 * the first of the three clock writes; the model takes it as the one that turns the
		 * cores on: the A31's 1, the MP3's 2 (every core), or any count up to the part's
		 * (a kernel may run fewer). The cores it enables are
		 * the ones the TA marks arrays for.
		 */
		if (FIELD_GET(SGX544_CR_MASTER_CORE_ENABLED_MASK, v) < e->p->cores) {
			e->clocks_on = true;
			e->cores_on = master_cores_on(e, v);
		}
		return;
	case SGX544_CR_MASTER_SOFT_RESET:
		/* the pulse: the cores' banks go back to their reset values when it is released */
		if (!v && m->w[moff / 4]) {
			for (unsigned int c = 0; c < e->p->cores; c++)
				core_reset(e, c);
			edm_reset(e);
			sgxemu_update_irq(e);
		}
		m->w[moff / 4] = v;
		return;
	case SGX544_CR_MASTER_SLC_CMD:
		/* model: the SLC's command is done at once; the acknowledge clears the done bit */
		m->w[moff / 4] = v;
		m->w[(SGX544_CR_MASTER_SLC_STATUS - SGX_MASTER_BANK_OFF) / 4] |= SGX544_CR_MASTER_SLC_STATUS_DONE_FLAG;
		return;
	case SGX544_CR_MASTER_CMD:
		/* model: the command is done at once */
		m->w[moff / 4] = v;
		m->w[(SGX544_CR_MASTER_CMD_STATUS - SGX_MASTER_BANK_OFF) / 4] |= SGX544_CR_MASTER_CMD_STATUS_BUSY_FLAG;
		m->w[(SGX544_CR_MASTER_CMD_DONE - SGX_MASTER_BANK_OFF) / 4] |= v;
		return;
	case SGX544_CR_MASTER_CMD_ACK:
		m->w[(SGX544_CR_MASTER_CMD_DONE - SGX_MASTER_BANK_OFF) / 4] &= ~v;
		if (!m->w[(SGX544_CR_MASTER_CMD_DONE - SGX_MASTER_BANK_OFF) / 4])
			m->w[(SGX544_CR_MASTER_CMD_STATUS - SGX_MASTER_BANK_OFF) / 4] &= ~SGX544_CR_MASTER_CMD_STATUS_BUSY_FLAG;
		return;
	case SGX544_CR_MASTER_SLC_FLUSH:
		/* hardware (round 4): the write sets the status's b1 at once, from the CPU or a
		 * task's str; the value reads back */
		m->w[moff / 4] = v;
		m->w[(SGX544_CR_MASTER_SLC_STATUS - SGX_MASTER_BANK_OFF) / 4] |= SGX544_CR_MASTER_SLC_STATUS_FLUSHED_FLAG;
		return;
	case SGX544_CR_MASTER_SLC_ACK:
		/* hardware (round 4): clears the status bits written, b1 and b2 */
		m->w[(SGX544_CR_MASTER_SLC_STATUS - SGX_MASTER_BANK_OFF) / 4] &= ~(v & SGX544_CR_MASTER_SLC_STATUS_ACK_MASK);
		return;
	}
	if (master_only(moff) || moff == SGX_CR_EVENT_TIMER) {
		/* the master's copy of a core register: its event registers act as a core's do */
		switch (moff) {
		case SGX_CR_EVENT_HOST_CLEAR:
			m->w[SGX_CR_EVENT_STATUS / 4] &= ~v;
			sgxemu_update_irq(e);
			return;
		case SGX_CR_EVENT_HOST_CLEAR2:
			m->w[SGX_CR_EVENT_STATUS2 / 4] &= ~v;
			sgxemu_update_irq(e);
			return;
		case SGX_CR_EVENT_STATUS:
			m->w[moff / 4] |= v & SGX_CR_EVENT_STATUS_SW_EVENT_FLAG;
			sgxemu_update_irq(e);
			return;
		case SGX_CR_EVENT_PDS_ENABLE:
			m->w[moff / 4] = v & SGX544_MASTER_EVENT_PDS_ENABLE_HOLDS_RAW;
			return;
		}
		m->w[moff / 4] = v;
		sgxemu_update_irq(e);
		return;
	}
	m->w[moff / 4] = v;
}

/* ---- the window ---------------------------------------------------------- */

/* The bank an offset is in: -1 bank 0, -2 the master, a core's number, or -3 nothing. */
#define WIN_BANK0	(-1)
#define WIN_MASTER	(-2)
#define WIN_NONE	(-3)

static int window_bank(const struct sgxemu *e, uint32_t off)
{
	unsigned int bank = off / SGX_BANK_BYTES;

	if (off >= e->p->window_bytes)
		return WIN_NONE;
	if (bank == 0)
		return WIN_BANK0;
	if (!e->p->master)
		return WIN_NONE;
	if (bank == 1)
		return WIN_MASTER;
	if (bank - SGX_CORE_BANK_FIRST < e->p->cores)
		return (int)(bank - SGX_CORE_BANK_FIRST);
	return WIN_NONE;
}

/*
 * A core's own bank with its 0x4004 field 0 hangs the bus (C on the MP3: 0xa, the MP2's,
 * left core 2's stalling); ASSUMPTION: the same for every core of a virtual part. Only on
 * a part whose clocks start off, as the hardware's do, and only for the core's own bank:
 * bank 0's writes reach it.
 */
static bool core_gated(const struct sgxemu *e, int bank)
{
	if (bank < 0 || !e->p->master || !e->p->clocks_off_at_power_on)
		return false;
	return !(e->master.w[(SGX544_CR_MASTER_CLKGATECTL_4004 - SGX_MASTER_BANK_OFF) / 4] &
		 SGX544_CR_MASTER_CLKGATECTL_4004_CORE_MASK((unsigned int)bank));
}

static bool hangs(struct sgxemu *e, int bank, uint32_t off, bool write)
{
	if (bank == WIN_MASTER || bank == WIN_NONE)
		return false;
	if (e->clocks_on && core_gated(e, bank)) {
		e->stats.bus_hangs++;
		sgxemu_fail(e, "bus hang: %s of 0x%05x, core %d's bank, with its 0x4004 field 0 "
			    "(sgx544-emulator.md, \"Virtual parts\")",
			    write ? "write" : "read", off, bank);
		return true;
	}
	if (e->clocks_on)
		return false;
	e->stats.bus_hangs++;
	sgxemu_fail(e, "bus hang: %s of 0x%05x with the cores' clocks off "
		    "(sgx544-a31.md, \"Core clocks before the first core access\")",
		    write ? "write" : "read", off);
	return true;
}

uint32_t sgxemu_window_read(struct sgxemu *e, uint32_t off, bool from_gpu)
{
	int bank = window_bank(e, off);
	uint32_t r = off & (SGX_BANK_BYTES - 1) & ~3u, v = 0;

	(void)from_gpu;
	if (ocp_wrapper(e) && off == SGX_OCP_DEBUG_CONFIG)
		return e->ocp_debug_config;
	if (hangs(e, bank, off, false))
		return 0;
	switch (bank) {
	case WIN_BANK0:
		if (!e->p->master)
			v = core_read(e, 0, r);
		else if (master_only(r) || is_dir_list(r))
			v = e->master.w[r / 4];
		else
			v = core_read(e, 0, r);
		break;
	case WIN_MASTER:
		v = e->master.w[r / 4];
		break;
	case WIN_NONE:
		break;
	default:
		v = core_read(e, (unsigned int)bank, r);
	}
	return v;
}

/* the last register traffic: host and microkernel writes, host status reads, raises */
void sgxemu_ring(struct sgxemu *e, unsigned int kind, uint32_t off, uint32_t v)
{
	unsigned int i = e->ring_n++ % SGXEMU_RING_ENTRIES;

	e->ring[i].kind = (uint8_t)kind;
	e->ring[i].off = off;
	e->ring[i].v = v;
}

void sgxemu_ring_dump(struct sgxemu *e, const char *why)
{
	static const char *const kind[] = { "host wr", "gpu wr", "host rd", "raise" };
	unsigned int n = e->ring_n < SGXEMU_RING_ENTRIES ? e->ring_n : SGXEMU_RING_ENTRIES;

	if (e->ring_dumps >= SGXEMU_RING_DUMPS_MAX)
		return;
	e->ring_dumps++;
	sgxemu_logf(e, SGXEMU_TRACE_TASKS_FLAG, "ring: %s, the last %u register events:", why, n);
	for (unsigned int k = e->ring_n - n; k != e->ring_n; k++) {
		unsigned int i = k % SGXEMU_RING_ENTRIES;

		sgxemu_logf(e, SGXEMU_TRACE_TASKS_FLAG, "ring: %s 0x%04x 0x%08x",
			    kind[e->ring[i].kind], e->ring[i].off, e->ring[i].v);
	}
}

void sgxemu_window_write(struct sgxemu *e, uint32_t off, uint32_t v, bool from_gpu)
{
	int bank = window_bank(e, off);
	uint32_t r = off & (SGX_BANK_BYTES - 1) & ~3u;

	sgxemu_ring(e, from_gpu ? SGXEMU_RING_GPU_WR : SGXEMU_RING_HOST_WR, off, v);
	/* the host's recovery after a job it saw no end of (#821): what led up to it */
	if (!from_gpu && r == SGX_CR_SOFT_RESET && v && e->stats.renders)
		sgxemu_ring_dump(e, "a host soft reset");
	/* a register may move the code under its addresses (the MMU's, a reset) */
	if (e->jit)
		sgxemu_jit_epoch(e);
	if (ocp_wrapper(e) && off == SGX_OCP_DEBUG_CONFIG) {
		e->ocp_debug_config = v;
		sgxemu_update_irq(e);
		return;
	}
	if (hangs(e, bank, off, true))
		return;
	switch (bank) {
	case WIN_BANK0:
		if (!e->p->master) {
			core_write(e, 0, r, v);
			return;
		}
		if (master_only(r)) {
			master_write(e, SGX_MASTER_BANK_OFF + r, v);
			return;
		}
		if (is_dir_list(r))
			e->master.w[r / 4] = v;
		/*
		 * the event kick reaches core 0 alone: a kick per core would start one task each;
		 * so do the doorbell and its address (hardware, round 3: 0xcac4 stayed 0)
		 */
		if (r == SGX544_CR_EVENT_KICK2 || r == SGX_CR_EVENT_KICK || r == SGX_CR_EVENT_KICKER) {
			core_write(e, 0, r, v);
			return;
		}
		for (unsigned int c = 0; c < e->p->cores; c++)
			core_write(e, c, r, v);
		return;
	case WIN_MASTER:
		master_write(e, off, v);
		return;
	case WIN_NONE:
		return;
	default:
		core_write(e, (unsigned int)bank, r, v);
	}
}

/* ---- the public entry points ------------------------------------------- */

struct sgxemu *sgxemu_create(const struct sgxemu_profile *p, const struct sgxemu_host *host)
{
	struct sgxemu *e = calloc(1, sizeof(*e));

	if (!e)
		return NULL;
	e->tile = calloc(1, sizeof(*e->tile));
	if (!e->tile) {
		free(e);
		return NULL;
	}
	e->p = p;
	e->host = *host;
	sgxemu_power_on(e);
	/* the code cache (usse2_jit.c; a USSE1 profile's words through usse1_jit.c) */
	e->jit = sgxemu_jit_create(e);
	sgxemu_time_create(e);
	return e;
}

void sgxemu_destroy(struct sgxemu *e)
{
	if (e) {
		sgxemu_jit_destroy(e);
		sgxemu_time_destroy(e);
		free(e->tile);
		if (e->p && e->p->ops && e->p->ops->destroy)
			e->p->ops->destroy(e);
	}
	free(e);
}

uint32_t sgxemu_read(struct sgxemu *e, uint32_t off)
{
	uint32_t v = sgxemu_window_read(e, off, false);

	if ((off & ~3u) == SGX_CR_EVENT_STATUS || (off & ~3u) == SGX_CR_EVENT_STATUS2)
		sgxemu_ring(e, SGXEMU_RING_HOST_RD, off, v);
	sgxemu_logf(e, SGXEMU_TRACE_REGS_FLAG, "rd 0x%04x = 0x%08x", off, v);
	return v;
}

void sgxemu_write(struct sgxemu *e, uint32_t off, uint32_t val)
{
	sgxemu_logf(e, SGXEMU_TRACE_REGS_FLAG, "wr 0x%04x = 0x%08x", off, val);
	sgxemu_window_write(e, off, val, false);
}

void sgxemu_set_trace(struct sgxemu *e, uint32_t flags)
{
	e->trace = flags;
}

void sgxemu_get_stats(const struct sgxemu *e, struct sgxemu_stats *s)
{
	*s = e->stats;
}

const char *sgxemu_last_error(const struct sgxemu *e)
{
	return e->err;
}

void sgxemu_clear_error(struct sgxemu *e)
{
	e->err[0] = 0;
}

bool sgxemu_busy(const struct sgxemu *e)
{
	return e->task_live || (e->p->ops && e->p->ops->pending(e)) || (e->emit_n > e->emit_held) || (e->event_pending && !e->edm_wedged);
}

bool sgxemu_run(struct sgxemu *e, uint64_t max_insns)
{
	uint64_t budget = max_insns ? max_insns : UINT64_MAX;

	/* the host may have rewritten code since: the JIT checks its copies again */
	if (e->jit)
		sgxemu_jit_epoch(e);
	while (budget) {
		if (e->p->ops && e->p->ops->pending(e)) {
			e->p->ops->run(e);
			continue;
		}
		if (!e->task_live && !sgxemu_edm_next(e))
			break;
		if (!e->task_live)
			continue;
		if (!sgxemu_usse_step(e, &budget) && e->task_live)
			sgxemu_edm_task_end(e);
	}
	return sgxemu_busy(e);
}
