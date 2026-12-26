// SPDX-License-Identifier: MIT
/* Copyright © 2026 Joseph Telaak */

/*
 * The SGX545's own work, behind the profile's core operations (sgxemu_int.h), as
 * sgx544.c is the SGX544's. The event program starts on EVENT_KICK (core.c, edm.c)
 * and the microkernel runs in the event task itself (ukernel/cores/sgx545,
 * EVENT_EMIT 0), so the core needs no emitted task for it. The TA and the 3D are
 * not modeled yet: a kick of either is logged and starts nothing.
 */
#include "sgxemu_int.h"
#include "usse1.h"

static bool sgx545_write(struct sgxemu *e, unsigned int core, uint32_t off, uint32_t v)
{
	return false;
}

static bool sgx545_pending(const struct sgxemu *e)
{
	return false;
}

static void sgx545_run(struct sgxemu *e)
{
}

const struct sgxemu_core_ops sgxemu_sgx545_ops = {
	.write = sgx545_write,
	.pending = sgx545_pending,
	.run = sgx545_run,
};

/*
 * ISA.md hw 1f "other", op 3: t2 starts a PDS task, t1 and t3 feed the MTE, t0 is the
 * pixel event's. Which source holds the PDS address on the SGX545 is not in our docs,
 * and the microkernel doesn't emit, so no form runs yet: the task stops with the reason.
 */
bool sgxemu_usse1_emit(struct sgxemu *e, struct sgxemu_task *t, const struct usse1_emit *em)
{
	sgxemu_fail(e, "emit.t%u at 0x%08x: not modeled on this core", em->tgt, t->pc);
	return false;
}
