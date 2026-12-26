// SPDX-License-Identifier: MIT
/* Copyright © 2026 Joseph Telaak */

/* The SGX545's TA: not modeled yet. A kick (0x0200) is logged and starts nothing. */
#include "sgx545.h"

#define SGX545_CR_TA_KICK		0x0200

bool sgxemu_ta545_write(struct sgxemu *e, unsigned int core, uint32_t off, uint32_t v)
{
	if (off != SGX545_CR_TA_KICK)
		return false;
	e->core[core].w[off / 4] = v;
	sgxemu_logf(e, SGXEMU_TRACE_TASKS_FLAG, "TA kick 0x%08x: the TA is not modeled", v);
	return true;
}

bool sgxemu_ta545_pending(const struct sgxemu *e)
{
	return false;
}

void sgxemu_ta545_run(struct sgxemu *e)
{
}

const struct sgxemu_ta_scene *sgxemu_ta545_scene(const struct sgxemu *e)
{
	return NULL;
}

void sgxemu_ta545_drawn(struct sgxemu *e)
{
}

bool sgxemu_ta545_emit(struct sgxemu *e, struct sgxemu_task *t, const struct usse1_emit *em)
{
	sgxemu_fail(e, "emit.t%u at 0x%08x: the TA is not modeled", em->tgt, t->pc);
	return false;
}

void sgxemu_ta545_free(struct sgxemu *e)
{
}
