// SPDX-License-Identifier: GPL-2.0-only
/* Copyright © 2026 Joseph Telaak */

#include <drm/drm_file.h>

#include <linux/module.h>
#include <linux/seq_buf.h>
#include <linux/slab.h>
#include <linux/string.h>

#include <uapi/drm/powervr_sgx_drm.h>

#include "pvrsgx_cmd.h"
#include "pvrsgx_cmd_checks.h"
#include "pvrsgx_device.h"
#include "pvrsgx_fw.h"
#include "pvrsgx_fwif.h"
#include "pvrsgx_job.h"
#include "pvrsgx_kobj.h"
#include "pvrsgx_mmu.h"
#include "pvrsgx_render.h"
#include "pvrsgx_transfer.h"
#include "pvrsgx_vm.h"

/*
 * A transfer is a 3D-only render: the background object covers the
 * destination, its pixel program samples the source and its end-of-tile
 * program writes the destination, all client memory. The
 * kernel owns the HW transfer context, its command ring and the completion
 * sync, and writes the command from the client's CMD_TRANSFER stream.
 */
#define XFER_CCB_BYTES		0x104c8	/* 0x10000 ring + slack for a command that wraps */
#define XFER_TILES_X_MAX	127	/* 4096 pixels; the real limit is not known */
#define XFER_TILES_Y_MAX	255

int pvrsgx_transfer_ctx_init(struct pvrsgx_device *sdev, struct pvrsgx_context *ctx)
{
	struct pvrsgx_transfer_ctx *x = kzalloc_obj(*x);
	struct pvrsgx_fw_hw_transfer_ctx *hw;
	int err;

	if (!x)
		return -ENOMEM;
	ctx->transfer = x;

	err = pvrsgx_kobj_new(sdev, &x->ccb, PVRSGX_KRANGE_KDATA, XFER_CCB_BYTES, 0, NULL);
	err = err ?: pvrsgx_kobj_new(sdev, &x->ccbctl, PVRSGX_KRANGE_KDATA, 8, 0, NULL);
	err = err ?: pvrsgx_kobj_new(sdev, &x->done, PVRSGX_KRANGE_SYNC, SYNC_DATA_BYTES, 0, NULL);
	err = err ?: pvrsgx_kobj_new(sdev, &x->hwctx, PVRSGX_KRANGE_KCODE,
				     sizeof(struct pvrsgx_fw_hw_transfer_ctx), 0, NULL);
	if (err)
		goto fail;
	/* Freed after a transfer, not a render, has finished. */
	x->ccb->transfer = true;
	x->ccbctl->transfer = true;
	x->done->transfer = true;
	x->hwctx->transfer = true;

	/* The words a transfer context needs; the rest stays zero. */
	hw = (void *)kobj_cpu(x->hwctx);
	hw->flags = 1;
	hw->page_dir = pvrsgx_vm_pd_word(ctx->vm);
	hw->ccb = kobj_va(x->ccb);
	hw->ccb_ctl = kobj_va(x->ccbctl);
	hw->pid = task_tgid_nr(current);
	return 0;

fail:
	pvrsgx_transfer_ctx_fini(sdev, ctx);
	return err;
}

void pvrsgx_transfer_ctx_fini(struct pvrsgx_device *sdev, struct pvrsgx_context *ctx)
{
	struct pvrsgx_transfer_ctx *x = ctx->transfer;
	bool sent;

	if (!x)
		return;
	sent = READ_ONCE(x->sent);
	pvrsgx_kobj_drop_sent(sdev, &x->hwctx, sent);
	pvrsgx_kobj_drop_sent(sdev, &x->done, sent);
	pvrsgx_kobj_drop_sent(sdev, &x->ccbctl, sent);
	pvrsgx_kobj_drop_sent(sdev, &x->ccb, sent);
	kfree(x);
	ctx->transfer = NULL;
}

int pvrsgx_transfer_job_init(struct drm_file *file, struct pvrsgx_job *job,
			     const struct drm_powervr_sgx_job *in)
{
	struct pvrsgx_device *sdev = job->ctx->sdev;
	const struct pvrsgx_cmd_def *def = pvrsgx_cmd_def(sdev, PVRSGX_CMD_TRANSFER);
	struct pvrsgx_transfer_job *tj = &job->transfer;
	struct pvrsgx_vm *vm = job->ctx->vm;
	struct pvrsgx_cmd_ctx cctx = {};
	u64 present;
	int err;

	if (in->flags & ~DRM_POWERVR_SGX_SUBMIT_JOB_TRANSFER_FLAGS_MASK)
		return -EINVAL;
	if (!job->ctx->transfer || in->ta_kicks.count || in->rt_dataset_handle)
		return -EINVAL;
	tj->dst_twiddled = in->flags & DRM_POWERVR_SGX_SUBMIT_JOB_TRANSFER_DST_TWIDDLED;

	if (!def)
		return -EOPNOTSUPP;
	cctx.heaps[PVRSGX_CMD_HEAP_PDS_PIXEL].base = pvrsgx_heaps(sdev)->pds_pixel.base;
	cctx.heaps[PVRSGX_CMD_HEAP_PDS_PIXEL].size =
		pvrsgx_heaps(sdev)->pds_pixel.end - pvrsgx_heaps(sdev)->pds_pixel.base;
	cctx.limits[PVRSGX_CMD_LIMIT_TILES_X] = XFER_TILES_X_MAX;
	cctx.limits[PVRSGX_CMD_LIMIT_TILES_Y] = XFER_TILES_Y_MAX;
	cctx.mapped = pvrsgx_cmd_mapped;
	cctx.priv = vm;

	err = pvrsgx_cmd_copy(def, in->cmd, &tj->xfer, &present);
	/* Host tiling: bring-up only while SGX530 client isolation is open. */
	if (!err && (present & BIT_ULL(DRM_POWERVR_SGX_EXT_SGX530_TRANSFER)) &&
	    !pvrsgx_allow_unisolated)
		err = -EOPNOTSUPP;
	/* ZLS needs a microkernel that programs it. */
	if (!err && (present & BIT_ULL(DRM_POWERVR_SGX_EXT_SGX530_ZLS)) &&
	    !(sdev->fw.features & PVRSGX_UKFW_SGX530_ZLS))
		err = -EOPNOTSUPP;
	err = err ?: pvrsgx_cmd_take(sdev, def, &cctx, vm, &tj->xfer, present);
	return err ?: pvrsgx_check_transfer(&tj->xfer);
}

/*
 * Bring-up (SGX530, default off): idx,value pairs that replace words 0-16 of
 * every transfer command, the ones the microkernel programs into the 3D.
 */
static unsigned int probe_xfer[16];
static int probe_xfer_n;
module_param_array(probe_xfer, uint, &probe_xfer_n, 0444);
MODULE_PARM_DESC(probe_xfer, "Bring-up (SGX530, SGX535): idx,value pairs for transfer command words 0-16 and 101 (0x194) (default none)");

static bool probe_xfer_core(struct pvrsgx_device *sdev)
{
	return sdev->family->core == 530 ||
	       (IS_ENABLED(CONFIG_DRM_POWERVR_SGX_SGX535) && sdev->family->core == 535);
}

static void probe_xfer_words(struct pvrsgx_device *sdev, struct pvrsgx_fw_transfer_cmd *cmd)
{
	for (int i = 0; probe_xfer_core(sdev) && i + 1 < probe_xfer_n; i += 2)
		if (probe_xfer[i] < 17 || probe_xfer[i] == offsetof(typeof(*cmd), unk_194) / 4)
			((u32 *)cmd)[probe_xfer[i]] = probe_xfer[i + 1];
}

/* ISP_ZLSCTL on the SGX530, as the stock driver's renders set it (O, 2026-12-08). */
#define ZLSCTL_LOADTILED	BIT(0)
#define ZLSCTL_SLOADEN		BIT(1)
#define ZLSCTL_ZLOADEN		BIT(2)
#define ZLSCTL_STORETILED	BIT(3)
#define ZLSCTL_ZSTOREEN		BIT(4)
#define ZLSCTL_FORCEZLOAD	BIT(5)
#define ZLSCTL_FORCEZSTORE	BIT(6)
#define ZLSCTL_SSTOREEN		BIT(7)
#define ZLSCTL_EXTENT_SHIFT	8	/* the last tile column, 16-pixel tiles */
#define ZLS_STENCIL_ON		BIT(31)
#define ZLS_ADDR_MASK		0x03fffff0

/*
 * SGX530 host tiling: depth and stencil loaded and stored, from the checked
 * addresses (pvrsgx_check_transfer). Userspace never sets the registers.
 */
static void transfer_zls(struct pvrsgx_fw_transfer_cmd *cmd,
			 const struct pvrsgx_cmd_transfer_all *t)
{
	const struct drm_powervr_sgx_ext_sgx530_zls *z = &t->sgx530_zls;
	bool load = z->flags & DRM_POWERVR_SGX_EXT_SGX530_ZLS_LOAD;
	u32 base, ctl;

	if (!z->depth_addr && !z->stencil_addr)
		return;
	base = pvrsgx_zls530_base(z);
	ctl = ZLSCTL_LOADTILED | ZLSCTL_STORETILED | t->base.last_tile_x << ZLSCTL_EXTENT_SHIFT;
	if (z->depth_addr) {
		ctl |= ZLSCTL_ZSTOREEN | ZLSCTL_FORCEZSTORE;
		if (load)
			ctl |= ZLSCTL_ZLOADEN | ZLSCTL_FORCEZLOAD;
		cmd->zload_base = (z->depth_addr - base) & ZLS_ADDR_MASK;
		cmd->zstore_base = cmd->zload_base;
	}
	if (z->stencil_addr) {
		ctl |= ZLSCTL_SSTOREEN;
		if (load)
			ctl |= ZLSCTL_SLOADEN;
		cmd->sload_base = ZLS_STENCIL_ON | ((z->stencil_addr - base) & ZLS_ADDR_MASK);
		cmd->sstore_base = cmd->sload_base;
	}
	cmd->zls_ctl = ctl;
	cmd->zls_req_base = base;
}

/* Write the 0x1c0-byte transfer command into the context's ring. */
void pvrsgx_transfer_job_build(struct pvrsgx_job *job, u32 data[6])
{
	struct pvrsgx_transfer_ctx *x = job->ctx->transfer;
	const struct drm_powervr_sgx_cmd_transfer *in = &job->transfer.xfer.base;
	const struct drm_powervr_sgx_ext_sgx530_transfer *ht = &job->transfer.xfer.sgx530_transfer;
	u32 woff = x->ccb_woff, base = (u32)in->bg_block_addr & 0xfff00000;
	struct pvrsgx_fw_transfer_cmd *cmd = (void *)((u8 *)kobj_cpu(x->ccb) + woff);
	u32 *done = kobj_cpu(x->done);

	WRITE_ONCE(x->sent, true);
	job->transfer.cmd_off = woff;
	memset(cmd, 0, sizeof(*cmd));
	cmd->bg_object = 0x2000000 | ((u32)in->bg_block_addr - base) >> 4;
	cmd->unk_04 = 0x200;
	cmd->bg_depth = in->bg_depth_f32;
	cmd->unk_0c = 3;
	cmd->ipfmisc = 0x100;
	cmd->req_base_3d = base;
	cmd->rt_ctl = BIT(31);
	cmd->rt_flags = 0x88;
	cmd->pixel_event_pds = pvrsgx_pds_event_addr(job->ctx->sdev, in->pixel_event_pds_addr);
	cmd->pixel_event_rows = in->pixel_event_pds_rows;
	cmd->unk_2c = job->ctx->sdev->family->pixel_event_cfg;
	cmd->first_tile = in->first_tile_x << 16 | in->first_tile_y;
	cmd->last_tile = in->last_tile_x << 16 | in->last_tile_y;
	cmd->unk_38 = 0x80;
	/* Never the client's. */
	cmd->pds_exec_base = pvrsgx_heaps(job->ctx->sdev)->pds_pixel.base;
	/* SGX530 host tiling: the CPU's region headers and streams, not the tile range. */
	if (ht->flags & DRM_POWERVR_SGX_EXT_SGX530_TRANSFER_HOST_TILED) {
		cmd->unk_04 = 0x300;
		cmd->unk_0c = 0;
		cmd->rgn_base = ht->region_headers_addr;
		/* Pass start 15, as stock renders; at 0, partly hidden objects stall. */
		cmd->ipfmisc = 0x000f0100;
		transfer_zls(cmd, &job->transfer.xfer);
	}
	cmd->size = sizeof(*cmd);
	cmd->flags = job->transfer.dst_twiddled ? PVRSGX_TRANSFER_DST_TWIDDLED : 0;
	/*
	 * The microkernel ORs this into DMS_CTRL's partition fields (b22-26). On the SGX530,
	 * 7 pixel partitions stall a transfer after a few tiles; 3 vertex and 3 pixel don't.
	 * The SGX535's first transfer stalled after its first tile: its value, to confirm.
	 */
	cmd->unk_194 = job->ctx->sdev->family->core == 530 ||
		       (IS_ENABLED(CONFIG_DRM_POWERVR_SGX_SGX535) &&
			job->ctx->sdev->family->core == 535) ? 0x06c00000 : 0x07c00000;
	probe_xfer_words(job->ctx->sdev, cmd);

	/* No source syncs; one destination, the kernel's completion sync. */
	cmd->num_dst = 1;
	cmd->dst_read_pending = done[SYNC_READ_PENDING];
	cmd->dst_read_complete = kobj_va(x->done) + SYNC_READ_COMPLETE * 4;
	cmd->dst_write_pending = done[SYNC_WRITE_PENDING]++;
	cmd->dst_write_complete = kobj_va(x->done) + SYNC_WRITE_COMPLETE * 4;
	/* The microkernel sets write-complete to the pending value plus one. */
	job->done_cpu = &done[SYNC_WRITE_COMPLETE];
	job->done_val = cmd->dst_write_pending + 1;

	x->ccb_woff = (woff + sizeof(*cmd)) & (CCB_RING - 1);
	/* The command is in memory before the write offset that hands it over. */
	wmb();
	kobj_cpu(x->ccbctl)[0] = x->ccb_woff;

	memset(data, 0, 6 * sizeof(u32));
	data[1] = kobj_va(x->hwctx);
}

/* The transfer command and the structures it names, for a devcoredump. */
void pvrsgx_transfer_dump(struct seq_buf *sb, struct pvrsgx_job *job)
{
	struct pvrsgx_transfer_ctx *x = job->ctx->transfer;

	if (!x)
		return;
	pvrsgx_kobj_dump(sb, "xfer_hwctx", x->hwctx, 0, sizeof(struct pvrsgx_fw_hw_transfer_ctx));
	pvrsgx_kobj_dump(sb, "xfer_ccbctl", x->ccbctl, 0, 8);
	pvrsgx_kobj_dump(sb, "xfer_cmd", x->ccb, job->transfer.cmd_off,
			 sizeof(struct pvrsgx_fw_transfer_cmd));
	pvrsgx_kobj_dump(sb, "xfer_done", x->done, 0, SYNC_DATA_BYTES);
}
