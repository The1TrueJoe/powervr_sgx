// SPDX-License-Identifier: MIT
/* Copyright © 2026 Andrew Haines */

/*
 * The EDM: which task runs next (docs/porting/sgx544-emulator.md, "The EDM").
 *
 * - EVENT_KICK2 (core 0) and an event that EVENT_PDS_ENABLE has on start the
 *   event PDS program at EVENT_PDS_BASE; its DOUTU starts the event task, a
 *   limited one (ten memory operations).
 * - An event task's emit queues a PDS program; it starts once the event task
 *   ends, and only if the task ran fa440700. A task that ends without it
 *   leaves the EDM starting no further event task until a reset (hardware,
 *   sgx544-a31.md "One event task per reset without fa440700").
 * - One task runs at a time (model: the EDM's tasks don't overlap).
 * - The doorbell (a write of any value to EVENT_KICK, 0x0ac8, in core 0's bank or bank 0)
 *   reads the word at EVENT_KICKER's address through the PDS's requestor and starts the
 *   event program with in0 0 and in2 b6 set; in2 b16 up count the doorbells before it
 *   since the reset, in every start (hardware, round 3). An unmapped EVENT_KICKER faults
 *   and starts nothing.
 * - The event timer starts the event program each period whatever EVENT_STATUS b29 holds
 *   (hardware, round 3). Round 3's five starts were the limited tasks' budget: ten memory
 *   operations in all between resets, shared by every limited task (hardware, round 4);
 *   a timer task of two stores runs five times, and the sixth stalls and holds the EDM.
 *   With an unlimited event program the timer started its task every period.
 * - The suspend word starts its task again from its first instruction, at once and over
 *   and over, the registers kept (usse2.c K_SUSPEND).
 * - The SGX545 and SGX530 start the event program on EVENT_KICK's NOW bit, and have
 *   neither the limit nor the fa440700 rule (UKERNEL.md section 3).
 */
#include "sgxemu_int.h"

uint32_t sgxemu_code_base(struct sgxemu *e, unsigned int core, unsigned int idx)
{
	uint32_t v = e->core[core].w[SGX_CR_USE_CODE_BASE_0 / 4 + idx % SGX_USE_CODE_BASES];

	return (v & e->p->code_base_addr_mask) << e->p->code_base_unit_shift;
}

/*
 * @in0: the cause (SGXEMU_PDS_IN0_*); @in2: the doorbell's flag and count; EVENT_TIMER in in4
 * (round 5: on the S4 every start the driver logged had it, the timer's as round 3 found).
 * These are the SGX544's; the other families' event programs get zeros, as before.
 */
static void start_event(struct sgxemu *e, unsigned int core, uint32_t in0, uint32_t in2)
{
	uint32_t base = e->core[core].w[SGX_CR_EVENT_PDS_BASE / 4];
	uint32_t in[SGXEMU_PDS_EVENT_INPUTS] = { 0 };

	if (e->p->family == SGXEMU_FAMILY_SGX544) {
		in[SGXEMU_PDS_IN_CAUSE] = in0;
		in[SGXEMU_PDS_IN_DOORBELL] = in2;
		/* hardware: the timer's start (round 3) and every other start (round 5) */
		in[SGXEMU_PDS_IN_TIMER] = e->core[core].w[SGX_CR_EVENT_TIMER / 4];
	}
	if (e->p->event_pds_offset)
		base += e->core[core].w[SGX_CR_PDS_EXEC_BASE / 4];

	sgxemu_logf(e, SGXEMU_TRACE_TASKS_FLAG,
		    "core %u: event PDS at 0x%08x, in0 0x%08x (EVENT_STATUS 0x%08x, STATUS2 0x%08x)",
		    core, base, in0, e->core[core].w[SGX_CR_EVENT_STATUS / 4],
		    e->core[core].w[SGX_CR_EVENT_STATUS2 / 4]);
	/* the ten-operation limit is the SGX544's (UKERNEL.md "The SGX544"); pds.c applies it */
	if (sgxemu_pds_run(e, core, base, true, -1, in, 0) == 0 && !e->task_live)
		sgxemu_logf(e, SGXEMU_TRACE_TASKS_FLAG, "event PDS started nothing");
}

static void kick(struct sgxemu *e, unsigned int core, uint32_t in0, uint32_t in2)
{
	if (core) {
		/* only core 0's EDM was seen to start tasks */
		sgxemu_logf(e, SGXEMU_TRACE_TASKS_FLAG, "kick on core %u: ignored", core);
		return;
	}
	if (e->edm_wedged) {
		sgxemu_logf(e, SGXEMU_TRACE_TASKS_FLAG, "kick: the EDM starts no event task until a reset");
		e->edm_refused = true;
		return;
	}
	if (e->task_live || e->emit_n > e->emit_held) {
		if (e->event_pending < SGXEMU_TASK_QUEUE) {
			e->event_pending_in0[e->event_pending] = in0;
			e->event_pending_in2[e->event_pending] = in2;
		}
		e->event_pending++;
		return;
	}
	start_event(e, core, in0, in2);
}

void sgxemu_edm_kick(struct sgxemu *e, unsigned int core, uint32_t in0)
{
	kick(e, core, in0, FIELD_PREP(SGXEMU_PDS_IN2_DOORBELLS_MASK, e->doorbells));
}

void sgxemu_edm_doorbell(struct sgxemu *e, unsigned int core)
{
	uint32_t va = e->core[core].w[SGX_CR_EVENT_KICKER / 4], in2;
	uint8_t b[4];

	if (core) {
		/* hardware: core 1's doorbell runs core 1's own event program (not modeled) */
		sgxemu_logf(e, SGXEMU_TRACE_TASKS_FLAG, "doorbell on core %u: ignored", core);
		return;
	}
	/* the word is read (an unmapped address faults with the PDS's requestor); its value
	 * reaches none of the inputs */
	if (sgxemu_mmu_read(e, core, SGXEMU_REQ_EDM, SGX544_BIF_REQ_PDS_SHIFT, va, b, sizeof(b))) {
		sgxemu_logf(e, SGXEMU_TRACE_TASKS_FLAG, "doorbell: EVENT_KICKER 0x%08x faulted", va);
		return;
	}
	in2 = SGXEMU_PDS_IN2_DOORBELL_FLAG | FIELD_PREP(SGXEMU_PDS_IN2_DOORBELLS_MASK, e->doorbells);
	e->doorbells++;
	sgxemu_logf(e, SGXEMU_TRACE_TASKS_FLAG, "doorbell %u", e->doorbells);
	kick(e, core, 0, in2);
}

void sgxemu_edm_timer(struct sgxemu *e, unsigned int core)
{
	uint32_t en = e->core[0].w[SGX_CR_EVENT_PDS_ENABLE / 4];

	/* core 0's enable (hardware) or, as sgxemu_edm_event() has it, the master's (model) */
	if (e->p->master)
		en |= e->master.w[SGX_CR_EVENT_PDS_ENABLE / 4];
	if (core || !(en & SGX_CR_EVENT_STATUS_TIMER_FLAG))
		return;
	e->timer_starts++;
	sgxemu_edm_kick(e, 0, SGXEMU_PDS_IN0_RAW_TIMER);
}

/*
 * @bits rose in core @core's EVENT_STATUS and @master_bits in the master's copy. Core 0's
 * enable starts the event program for its own events; the master's enable (0x4a58) for
 * any core's, as they reach the master (pvrsgx_hw.h: "the master's events start the event
 * program through the cores' 0x0a68 registers"; the microkernel waits for a render's end
 * this way, b18 being in the master's enable and not in the cores').
 */
void sgxemu_edm_event(struct sgxemu *e, unsigned int core, uint32_t bits, uint32_t master_bits)
{
	uint32_t on = core ? 0 : bits & e->core[0].w[SGX_CR_EVENT_PDS_ENABLE / 4];
	uint32_t mon = 0, in0 = 0;

	if (e->p->master)
		mon = master_bits & e->master.w[SGX_CR_EVENT_PDS_ENABLE / 4];
	on |= mon;
	if (!on)
		return;
	sgxemu_logf(e, SGXEMU_TRACE_TASKS_FLAG, "event 0x%08x starts the event program", on);
	/*
	 * Hardware (round 5): the master's events have an in0 flag each, core 0's own give 0.
	 * ASSUMPTION: events rising together give their flags ORed, in one start (each was seen
	 * alone); the timer's in0 wins, and an event with no flag known gives 0.
	 */
	if (mon & SGX_CR_EVENT_STATUS_DPM_COMMIT_FLAG)
		in0 |= SGXEMU_PDS_IN0_DPM_COMMIT_FLAG;
	if (mon & SGX_CR_EVENT_STATUS_PIXELBE_END_RENDER_FLAG)
		in0 |= SGXEMU_PDS_IN0_END_RENDER_FLAG;
	if (mon & SGX544_EVENT_STATUS_TA_FINISHED_FLAG)
		in0 |= SGXEMU_PDS_IN0_TA_FINISHED_FLAG;
	if (on & SGX_CR_EVENT_STATUS_TIMER_FLAG)
		in0 = SGXEMU_PDS_IN0_RAW_TIMER;
	sgxemu_edm_kick(e, 0, in0);
}

void sgxemu_edm_emit(struct sgxemu *e, uint32_t pds_addr, uint32_t ctrl, uint32_t in,
		     unsigned int flags)
{
	if (e->emit_n >= SGXEMU_TASK_QUEUE) {
		sgxemu_fail(e, "emit queue full (%u)", SGXEMU_TASK_QUEUE);
		return;
	}
	e->emit_queue[e->emit_n] = pds_addr;
	e->emit_ctrl[e->emit_n] = ctrl;
	e->emit_in[e->emit_n] = in;
	e->emit_flags[e->emit_n] = flags;
	e->emit_n++;
	if (e->task.event)
		e->emit_held++;
	sgxemu_logf(e, SGXEMU_TRACE_TASKS_FLAG, "emit: PDS at 0x%08x, control 0x%08x", pds_addr, ctrl);
}

void sgxemu_edm_task_end(struct sgxemu *e)
{
	struct sgxemu_task *t = &e->task;

	e->task_live = false;
	sgxemu_logf(e, SGXEMU_TRACE_TASKS_FLAG, "%s task ended at 0x%08x%s",
		    t->event ? "event" : "emitted", t->pc, t->ran_fa44 ? " (fa440700)" : "");
	if (!t->event)
		return;
	/* the fa440700 rule is the SGX544's; other cores start the next event task as they come */
	if (e->p->family != SGXEMU_FAMILY_SGX544) {
		e->emit_held = 0;
		return;
	}
	if (t->ran_fa44) {
		e->tasks_ended_fa44++;
		e->emit_held = 0;
		return;
	}
	/* the held emits never start, and no further event task does */
	e->emit_n -= e->emit_held;
	e->emit_held = 0;
	e->edm_wedged = true;
	sgxemu_logf(e, SGXEMU_TRACE_TASKS_FLAG, "event task ended without fa440700: EDM wedged");
}

bool sgxemu_edm_next(struct sgxemu *e)
{
	if (e->emit_n > e->emit_held) {
		uint32_t a = e->emit_queue[0], ctrl = e->emit_ctrl[0], in[SGXEMU_PDS_EVENT_INPUTS] = { 0 };
		unsigned int flags = e->emit_flags[0];

		/* hardware: the emit's third operand reaches its program as in0 and in2 */
		in[0] = FIELD_GET(SGXEMU_PDS_EMIT_IN0_MASK, e->emit_in[0]);
		in[SGXEMU_PDS_IN_EMIT_HIGH] = FIELD_GET(SGXEMU_PDS_EMIT_IN2_MASK, e->emit_in[0]);
		e->emit_n--;
		for (unsigned int i = 0; i < e->emit_n; i++) {
			e->emit_queue[i] = e->emit_queue[i + 1];
			e->emit_ctrl[i] = e->emit_ctrl[i + 1];
			e->emit_in[i] = e->emit_in[i + 1];
			e->emit_flags[i] = e->emit_flags[i + 1];
		}
		e->stats.emitted_tasks++;
		sgxemu_pds_run(e, 0, a, false, (int)sgxemu_usse_emit_data_words(ctrl), in, flags);
		return true;
	}
	if (e->event_pending && !e->edm_wedged) {
		uint32_t in0 = e->event_pending_in0[0], in2 = e->event_pending_in2[0];

		e->event_pending--;
		for (unsigned int i = 0; i < e->event_pending && i + 1 < SGXEMU_TASK_QUEUE; i++) {
			e->event_pending_in0[i] = e->event_pending_in0[i + 1];
			e->event_pending_in2[i] = e->event_pending_in2[i + 1];
		}
		start_event(e, 0, in0, in2);
		return true;
	}
	return false;
}
