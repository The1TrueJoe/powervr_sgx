// SPDX-License-Identifier: MIT
/* Copyright © 2026 Joseph Telaak */

/*
 * The SGX545's own work, behind the profile's core operations (sgxemu_int.h), as
 * sgx544.c is the SGX544's. The event program starts on EVENT_KICK and EVENT_KICK2
 * (core.c, edm.c), and the microkernel runs in the event task itself
 * (ukernel/cores/sgx545, EVENT_EMIT 0). Its TA and 3D are sgx545_ta.c's and
 * sgx545_3d.c's.
 */
#include "sgx545.h"

static bool sgx545_write(struct sgxemu *e, unsigned int core, uint32_t off, uint32_t v)
{
	return sgxemu_ta545_write(e, core, off, v) || sgxemu_3d545_write(e, core, off, v);
}

static bool sgx545_pending(const struct sgxemu *e)
{
	return sgxemu_ta545_pending(e) || sgxemu_3d545_pending(e);
}

/* model: a kick runs to its end at once, between EDM instructions; the TA before the 3D */
static void sgx545_run(struct sgxemu *e)
{
	if (sgxemu_ta545_pending(e))
		sgxemu_ta545_run(e);
	else if (sgxemu_3d545_pending(e))
		sgxemu_3d545_run(e);
}

static void sgx545_destroy(struct sgxemu *e)
{
	sgxemu_ta545_free(e);
	sgxemu_3d545_free(e);
}

const struct sgxemu_core_ops sgxemu_sgx545_ops = {
	.write = sgx545_write,
	.pending = sgx545_pending,
	.run = sgx545_run,
	.destroy = sgx545_destroy,
};

/*
 * ISA.md hw 1f "other", op 3: t1 and t3 feed the MTE (the TA's), t0 is the pixel
 * event's (the 3D's), t2 starts a PDS task. Which source holds t2's PDS address on
 * the SGX545 is not in our docs, and the microkernel doesn't emit, so t2 stops the
 * task with the reason.
 */
bool sgxemu_usse1_emit(struct sgxemu *e, struct sgxemu_task *t, const struct usse1_emit *em)
{
	switch (em->tgt) {
	case 0:
		return sgxemu_3d545_emit(e, t, em);
	case 1:
	case 3:
		return sgxemu_ta545_emit(e, t, em);
	}
	sgxemu_fail(e, "emit.t%u at 0x%08x: not modeled on this core", em->tgt, t->pc);
	return false;
}
