// SPDX-License-Identifier: MIT
/* Copyright © 2026 Joseph Telaak */

/* smp on USSE1: not modeled yet. */
#include "usse1.h"

int sgxemu_usse1_smp_exec(struct sgxemu *e, struct sgxemu_task *t, uint64_t w)
{
	sgxemu_fail(e, "smp at 0x%08x: not modeled yet", t->pc);
	return SGXEMU_FLOAT_FAILED;
}
