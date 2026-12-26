// SPDX-License-Identifier: MIT
/* Copyright © 2026 Joseph Telaak */

/* The SGX545's 3D: not modeled yet. A kick (0x0428) is logged and starts nothing. */
#include "sgx545.h"

#define SGX545_CR_3D_KICK		0x0428

bool sgxemu_3d545_write(struct sgxemu *e, unsigned int core, uint32_t off, uint32_t v)
{
	if (off != SGX545_CR_3D_KICK)
		return false;
	e->core[core].w[off / 4] = v;
	sgxemu_logf(e, SGXEMU_TRACE_TASKS_FLAG, "3D kick 0x%08x: the 3D is not modeled", v);
	return true;
}

bool sgxemu_3d545_pending(const struct sgxemu *e)
{
	return false;
}

void sgxemu_3d545_run(struct sgxemu *e)
{
}

bool sgxemu_3d545_emit(struct sgxemu *e, struct sgxemu_task *t, const struct usse1_emit *em)
{
	sgxemu_fail(e, "emit.t%u at 0x%08x: the 3D is not modeled", em->tgt, t->pc);
	return false;
}

void sgxemu_3d545_free(struct sgxemu *e)
{
}
