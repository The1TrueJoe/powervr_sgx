/* SPDX-License-Identifier: MIT */
/* Copyright © 2026 Joseph Telaak */

#ifndef PVRSGX_CMD_CHECKS_H
#define PVRSGX_CMD_CHECKS_H

#include "pvrsgx_cmd_defs.h"

int pvrsgx_check_render(const struct pvrsgx_cmd_core *core, const struct pvrsgx_cmd_render_all *r,
			u32 samples);
int pvrsgx_check_transfer(const struct pvrsgx_cmd_transfer_all *t);

/*
 * SGX530 ZLS: BIF_ZLS_REQ_BASE holds address bits 27:20, and the load and
 * store bases are 26-bit offsets from it. The checker refuses an address at
 * or above 256 MiB (the SGX530's VAs are 28-bit, so a bound buffer is below).
 */
#define PVRSGX_ZLS530_ADDR_LIMIT	BIT_ULL(28)
/* BIF_ZLS_REQ_BASE holds address bits 27:20 (pvrsgx_cmd_checks.h, above). */
#define PVRSGX_ZLS530_BASE_MASK		0x0ff00000U
#define PVRSGX_ZLS530_OFFSET_LIMIT	BIT_ULL(26)

/* The BIF_ZLS_REQ_BASE for a checked transfer's ZLS addresses (0: none). */
static inline u32 pvrsgx_zls530_base(const struct drm_powervr_sgx_ext_sgx530_zls *z)
{
	u64 base;

	if (z->depth_addr && z->stencil_addr)
		base = z->depth_addr < z->stencil_addr ? z->depth_addr : z->stencil_addr;
	else
		base = z->depth_addr ? z->depth_addr : z->stencil_addr;
	return base & PVRSGX_ZLS530_BASE_MASK;
}

#endif /* PVRSGX_CMD_CHECKS_H */
