// SPDX-License-Identifier: MIT
/* Copyright © 2026 Andrew Haines */

/*
 * The SGX544's own work, behind the profile's core operations (sgxemu_int.h): its TA
 * (sgx544_ta.c) and its 3D (sgx544_3d.c, pds_sgx544.c), started by their kick registers.
 * Another core of the family gets a file like this one and its own operations table;
 * core.c calls only the table.
 */
#include "pixel.h"

static bool sgx544_write(struct sgxemu *e, unsigned int core, uint32_t off, uint32_t v)
{
	struct sgxemu_bank *b = &e->core[core];

	switch (off) {
	case SGX544_CR_TA_KICK:
		b->w[off / 4] = v;
		if (v & SGX544_TA_KICK_RUN_FLAG)
			sgxemu_ta_kick(e, core);
		return true;
	case SGX544_CR_3D_KICK:
		b->w[off / 4] = v;
		if (v & SGX544_CR_3D_KICK_START_FLAG)
			sgxemu_3d_kick(e, core);
		return true;
	case SGX544_CR_TA_RGN_CLEAR:
		/* each core clears its own array; a bank-0 write reaches both */
		b->w[off / 4] = 0;
		if (v & SGX544_TA_RGN_CLEAR_RUN_FLAG) {
			sgxemu_ta_region_clear(e, core);
			sgxemu_raise(e, core, SGX_CR_EVENT_STATUS2, SGX544_EVENT_STATUS2_RGN_CLEARED_FLAG);
		}
		return true;
	}
	return false;
}

static bool sgx544_pending(const struct sgxemu *e)
{
	return sgxemu_ta_pending(e) || sgxemu_3d_pending(e);
}

/* model: a kick runs to its end at once, between EDM instructions; the TA before the 3D */
static void sgx544_run(struct sgxemu *e)
{
	if (sgxemu_ta_pending(e))
		sgxemu_ta_run(e);
	else if (sgxemu_3d_pending(e))
		sgxemu_3d_run(e);
}

const struct sgxemu_core_ops sgxemu_sgx544_ops = {
	.write = sgx544_write,
	.pending = sgx544_pending,
	.run = sgx544_run,
	.destroy = sgxemu_ta_free,
};
