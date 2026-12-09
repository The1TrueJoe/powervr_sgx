// SPDX-License-Identifier: MIT
/* Copyright © 2026 Joseph Telaak */

/*
 * The cross-field rules of the client commands, run
 * after pvrsgx_cmd_check() has checked each field on its own.
 */

#include <linux/bits.h>
#include <linux/errno.h>

#include "pvrsgx_cmd_checks.h"

/* SGX545 ZLS control bits that use the stencil address. */
#define ZLS_STENCIL_BITS 0x3U
/* SGX545 3D flags bit that uses the stencil address. */
#define FLAGS_3D_STENCIL BIT(8)
/* ZLS addresses are offsets from a 1 MiB-aligned base; the 1 GiB limit is assumed. */
#define ZLS_BASE_MASK 0xfff00000U
#define ZLS_OFFSET_LIMIT_LOG2 30

int pvrsgx_check_render(const struct pvrsgx_cmd_core *core, const struct pvrsgx_cmd_render_all *r,
			u32 samples)
{
	/* The SGX545 extension; all zero when it wasn't sent or on another core. */
	u32 zls = r->sgx545_render.zls_control, flags = r->sgx545_render.flags_3d;
	u64 depth = r->base.depth_addr, stencil = r->base.stencil_addr, base, limit;

	/* Multisampled depth and stencil are per sample and always stored. */
	if (samples == 4 && !zls)
		return -EINVAL;
	if (zls && !depth)
		return -EINVAL;
	if (((zls & ZLS_STENCIL_BITS) || (flags & FLAGS_3D_STENCIL)) && !stencil)
		return -EINVAL;

	if (!depth && !stencil)
		return 0;
	if (!depth)
		base = stencil;
	else if (!stencil)
		base = depth;
	else
		base = depth < stencil ? depth : stencil;
	base &= ZLS_BASE_MASK;
	limit = BIT_ULL(core->va_bits < ZLS_OFFSET_LIMIT_LOG2 ? core->va_bits :
			ZLS_OFFSET_LIMIT_LOG2);

	if (depth && depth - base >= limit)
		return -EINVAL;
	if (stencil && stencil - base >= limit)
		return -EINVAL;
	return 0;
}

/*
 * SGX530 ZLS: host-tiled only, both buffers below 256 MiB and reachable from
 * one BIF_ZLS_REQ_BASE (pvrsgx_zls530_base, as the kernel programs it).
 */
static int check_transfer_zls(const struct pvrsgx_cmd_transfer_all *t)
{
	const struct drm_powervr_sgx_ext_sgx530_zls *z = &t->sgx530_zls;
	u64 base;

	if (!z->depth_addr && !z->stencil_addr)
		return z->flags ? -EINVAL : 0;
	if (!(t->sgx530_transfer.flags & DRM_POWERVR_SGX_EXT_SGX530_TRANSFER_HOST_TILED))
		return -EINVAL;
	if (z->depth_addr >= PVRSGX_ZLS530_ADDR_LIMIT ||
	    z->stencil_addr >= PVRSGX_ZLS530_ADDR_LIMIT)
		return -EINVAL;
	base = pvrsgx_zls530_base(z);
	if (z->depth_addr && z->depth_addr - base >= PVRSGX_ZLS530_OFFSET_LIMIT)
		return -EINVAL;
	if (z->stencil_addr && z->stencil_addr - base >= PVRSGX_ZLS530_OFFSET_LIMIT)
		return -EINVAL;
	return 0;
}

int pvrsgx_check_transfer(const struct pvrsgx_cmd_transfer_all *t)
{
	if (t->base.first_tile_x > t->base.last_tile_x ||
	    t->base.first_tile_y > t->base.last_tile_y)
		return -EINVAL;
	/* Host-tiled (SGX530): region headers exactly when the flag is set. */
	if (!(t->sgx530_transfer.flags & DRM_POWERVR_SGX_EXT_SGX530_TRANSFER_HOST_TILED) !=
	    !t->sgx530_transfer.region_headers_addr)
		return -EINVAL;
	return check_transfer_zls(t);
}
