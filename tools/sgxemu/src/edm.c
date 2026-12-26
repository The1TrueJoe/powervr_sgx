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
 * - The SGX545 and SGX530 start the event program on EVENT_KICK instead, and
 *   have neither the limit nor the fa440700 rule (UKERNEL.md section 3).
 */
#include "sgxemu_int.h"

uint32_t sgxemu_code_base(struct sgxemu *e, unsigned int core, unsigned int idx)
{
	uint32_t v = e->core[core].w[SGX_CR_USE_CODE_BASE_0 / 4 + idx % SGX_USE_CODE_BASES];

	return (v & e->p->code_base_addr_mask) << e->p->code_base_unit_shift;
}

static void start_event(struct sgxemu *e, unsigned int core)
{
	uint32_t base = e->core[core].w[SGX_CR_EVENT_PDS_BASE / 4];

	if (e->p->event_pds_offset)
		base += e->core[core].w[SGX_CR_PDS_EXEC_BASE / 4];

	sgxemu_logf(e, SGXEMU_TRACE_TASKS_FLAG,
		    "core %u: event PDS at 0x%08x (EVENT_STATUS 0x%08x, STATUS2 0x%08x)", core, base,
		    e->core[core].w[SGX_CR_EVENT_STATUS / 4], e->core[core].w[SGX_CR_EVENT_STATUS2 / 4]);
	/* the ten-operation limit is the SGX544's (UKERNEL.md "The SGX544") */
	if (sgxemu_pds_run(e, core, base, true, e->p->family == SGXEMU_FAMILY_SGX544) == 0 &&
	    !e->task_live)
		sgxemu_logf(e, SGXEMU_TRACE_TASKS_FLAG, "event PDS started nothing");
}

void sgxemu_edm_kick(struct sgxemu *e, unsigned int core)
{
	if (core) {
		/* only core 0's EDM was seen to start tasks */
		sgxemu_logf(e, SGXEMU_TRACE_TASKS_FLAG, "kick on core %u: ignored", core);
		return;
	}
	if (e->edm_wedged) {
		sgxemu_logf(e, SGXEMU_TRACE_TASKS_FLAG, "kick: the EDM starts no event task until a reset");
		return;
	}
	if (e->task_live || e->emit_n > e->emit_held) {
		e->event_pending++;
		return;
	}
	start_event(e, core);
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

	if (e->p->master)
		on |= master_bits & e->master.w[SGX_CR_EVENT_PDS_ENABLE / 4];
	if (!on)
		return;
	sgxemu_logf(e, SGXEMU_TRACE_TASKS_FLAG, "event 0x%08x starts the event program", on);
	sgxemu_edm_kick(e, 0);
}

void sgxemu_edm_emit(struct sgxemu *e, uint32_t pds_addr, uint32_t ctrl)
{
	if (e->emit_n >= SGXEMU_TASK_QUEUE) {
		sgxemu_fail(e, "emit queue full (%u)", SGXEMU_TASK_QUEUE);
		return;
	}
	e->emit_queue[e->emit_n] = pds_addr;
	e->emit_ctrl[e->emit_n] = ctrl;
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
		uint32_t a = e->emit_queue[0], ctrl = e->emit_ctrl[0];

		e->emit_n--;
		for (unsigned int i = 0; i < e->emit_n; i++) {
			e->emit_queue[i] = e->emit_queue[i + 1];
			e->emit_ctrl[i] = e->emit_ctrl[i + 1];
		}
		e->stats.emitted_tasks++;
		sgxemu_pds_run(e, 0, a, false, sgxemu_usse_emit_limited(ctrl));
		return true;
	}
	if (e->event_pending && !e->edm_wedged) {
		e->event_pending--;
		start_event(e, 0);
		return true;
	}
	return false;
}
