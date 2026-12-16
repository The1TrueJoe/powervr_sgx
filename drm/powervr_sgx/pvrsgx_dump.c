// SPDX-License-Identifier: GPL-2.0-only
/* Copyright © 2026 Joseph Telaak */

/*
 * Device state as text: debugfs "status", and the devcoredump taken when a
 * job hangs (/sys/class/devcoredump/devcd<N>/data; write to it to free it).
 */

#include <drm/drm_print.h>

#include <linux/bitfield.h>
#include <linux/devcoredump.h>
#include <linux/module.h>
#include <linux/seq_buf.h>
#include <linux/vmalloc.h>

#include <uapi/drm/powervr_sgx_drm.h>

#include "pvrsgx_ccb.h"
#include "pvrsgx_device.h"
#include "pvrsgx_dump.h"
#include "pvrsgx_fw.h"
#include "pvrsgx_fwif.h"
#include "pvrsgx_kobj.h"
#include "pvrsgx_job.h"
#include "pvrsgx_mmu.h"
#include "pvrsgx_render.h"
#include "pvrsgx_vm.h"

/*
 * Bring-up, read only (off unless read_ukregs=1, SGX530 only): the registers the
 * SGX530 microkernel itself reads that the core's GPL header doesn't name. The
 * host only reads them, never writes.
 */
static bool pvrsgx_read_ukregs;
module_param_named(read_ukregs, pvrsgx_read_ukregs, bool, 0444);
MODULE_PARM_DESC(read_ukregs, "Bring-up: dump the SGX530 registers its microkernel reads (read only; default off)");

/* Bring-up, read only (with read_ukregs, SGX530): more registers for the dump */
static unsigned int pvrsgx_probe_read[32];
static int pvrsgx_probe_read_n;
module_param_array_named(probe_read, pvrsgx_probe_read, uint, &pvrsgx_probe_read_n, 0444);
MODULE_PARM_DESC(probe_read, "Bring-up (SGX530, with read_ukregs): register offsets to add to the hang dump, read only (default none)");

static void dump_ukregs(struct seq_buf *sb, struct pvrsgx_device *sdev)
{
	static const u16 regs[] = {
		0x138, 0x218, 0x274, 0x408, 0x624, 0x628, 0x630, 0x700,
		0x710, 0x724, 0x72c, 0x734, 0x804, 0xa74,
		/* the EDM-task progress pair the vendor's host XORs (sgx530-vendor-setup.md §7) */
		0xb10, 0xb1c,
	};

	if (!pvrsgx_read_ukregs || sdev->family->core != 530)
		return;
	for (int i = 0; i < ARRAY_SIZE(regs); i++)
		seq_buf_printf(sb, "UK_READ              0x%04x 0x%08x\n", regs[i],
			       sgx_rd(sdev, regs[i]));
	for (int i = 0; i < pvrsgx_probe_read_n; i++)
		if (pvrsgx_probe_read[i] < 0x4000 && !(pvrsgx_probe_read[i] & 3))
			seq_buf_printf(sb, "PROBE_READ           0x%04x 0x%08x\n",
				       pvrsgx_probe_read[i], sgx_rd(sdev, pvrsgx_probe_read[i]));
	if (sdev->fw.probe_kpage.pages) {
		const u32 *w = sdev->fw.probe_kpage.cpu;
		int n = 0;

		for (u32 i = 0; i < SGX_MMU_PAGE_SIZE / 4; i++)
			if (w[i] != (sdev->fw.probe_kpage_fill ? sdev->fw.probe_kpage_val :
				     PROBE_KPAGE_WORD(i)) && n++ < 64)
				seq_buf_printf(sb, "PROBE_KPAGE          0x%08x 0x%08x\n",
					       sdev->fw.probe_kpage.dev_addr + i * 4, w[i]);
		seq_buf_printf(sb, "PROBE_KPAGE          %d words changed\n", n);
	}
}

/* Registers safe to read while the clocks are on. */
static void dump_regs(struct seq_buf *sb, struct pvrsgx_device *sdev)
{
	const struct pvrsgx_core_regs *cr = sdev->cr;
	u32 edm = pvrsgx_dirlist_edm(sdev), lists = sdev->family->num_dir_lists;
	const struct {
		const char *name;
		u32 reg;
	} regs[] = {
		{ "CLKGATECTL", SGX_CR_CLKGATECTL },
		{ "CLKGATECTL2", cr->clkgatectl2 },
		{ "CLKGATESTATUS", cr->clkgatestatus },
		{ "CLKGATECTLOVR", cr->clkgatectlovr },
		{ "CORE_ID", cr->core_id },
		{ "CORE_REVISION", cr->core_revision },
		{ "SOFT_RESET", SGX_CR_SOFT_RESET },
		{ "EVENT_STATUS", SGX_CR_EVENT_STATUS },
		{ "EVENT_STATUS2", SGX_CR_EVENT_STATUS2 },
		{ "EVENT_HOST_ENABLE", SGX_CR_EVENT_HOST_ENABLE },
		{ "EVENT_HOST_ENABLE2", SGX_CR_EVENT_HOST_ENABLE2 },
		{ "BIF_CTRL", SGX_CR_BIF_CTRL },
		{ "BIF_INT_STAT", SGX_CR_BIF_INT_STAT },
		{ "BIF_FAULT", SGX_CR_BIF_FAULT },
		{ "BIF_BANK0", cr->bif_bank0 },
		{ "BIF_DIR_LIST_BASE0", SGX_CR_BIF_DIR_LIST_BASE0 },
		{ "BIF_DIR_LIST_BASE1", lists > 1 ? SGX_CR_BIF_DIR_LIST_BASE1 : 0 },
		{ "BIF_DIR_LIST_BASE2", lists > 2 ? SGX_CR_BIF_DIR_LIST_BASE1 + 4 : 0 },
		{ NULL, edm ? sgx_cr_bif_dir_list_base(edm) : 0 },
		{ "BIF_TA_REQ_BASE", SGX_CR_BIF_TA_REQ_BASE },
		{ "BIF_3D_REQ_BASE", SGX_CR_BIF_3D_REQ_BASE },
		{ "BIF_ZLS_REQ_BASE", SGX_CR_BIF_ZLS_REQ_BASE },
		{ "BIF_MEM_REQ_STAT", SGX_CR_BIF_MEM_REQ_STAT },
		{ "PDS_EXEC_BASE", cr->pds_exec_base },
		{ "PDS_PC_BASE", cr->pds_pc_base },
		{ "EVENT_KICKER", SGX_CR_EVENT_KICKER },
		{ "EVENT_TIMER", SGX_CR_EVENT_TIMER },
		{ "EDM_TASK_REG0", cr->edm_task_reg0 },
		{ "EDM_TASK_REG1", cr->edm_task_reg1 },
	};

	for (int i = 0; i < ARRAY_SIZE(regs); i++) {
		char name[24];

		/* 0 is a register this core lacks; only CLKGATECTL, the first, sits there. */
		if (i && !regs[i].reg)
			continue;
		if (regs[i].name)
			strscpy(name, regs[i].name);
		else
			snprintf(name, sizeof(name), "BIF_DIR_LIST_BASE%u", edm);
		seq_buf_printf(sb, "%-20s 0x%04x 0x%08x\n", name, regs[i].reg,
			       sgx_rd(sdev, regs[i].reg));
	}
	dump_ukregs(sb, sdev);
}

void pvrsgx_dump_status(struct seq_buf *sb, struct pvrsgx_device *sdev, bool regs)
{
	u32 *ctl = sdev->fw.cpu[PVRSGX_FW_CCBCTL];
	struct pvrsgx_kobj_counts kc;

	seq_buf_printf(sb, "firmware running: %d lost: %d resets: %u irqs: %d\n", sdev->fw_running,
		       sdev->lost, sdev->reset_count, atomic_read(&sdev->irq_count));
	if (sdev->vdc)
		seq_buf_printf(sb, "irqs found behind the display's latch: %d\n",
			       atomic_read(&sdev->irq_late));
	seq_buf_printf(sb, "kernel PD 0x%08x idle PD 0x%08x\n",
		       pvrsgx_mmu_pd_addr(sdev->kernel_mmu),
		       pvrsgx_mmu_pd_addr(pvrsgx_idle_mmu(sdev)));
	seq_buf_printf(sb, "ccb wo %u ro %u issued %llu consumed %llu\n", READ_ONCE(ctl[0]),
		       READ_ONCE(ctl[1]), sdev->ccb_issued, pvrsgx_ccb_consumed(sdev));
	seq_buf_printf(sb, "hostctl init 0x%x power 0x%x uk-lockups %u ",
		       pvrsgx_fw_hostctl(sdev, HOSTCTL_INIT_STATUS),
		       pvrsgx_fw_hostctl(sdev, HOSTCTL_POWER_STATUS),
		       pvrsgx_fw_hostctl(sdev, HOSTCTL_UK_LOCKUPS));
	seq_buf_printf(sb, "int 0x%x/0x%x assert 0x%x\n",
		       pvrsgx_fw_hostctl(sdev, HOSTCTL_INTERRUPT_FLAGS),
		       pvrsgx_fw_hostctl(sdev, HOSTCTL_INTERRUPT_CLEAR),
		       pvrsgx_fw_hostctl(sdev, HOSTCTL_ASSERT_FAIL));
	seq_buf_printf(sb, "powered: %d\n", READ_ONCE(sdev->powered));
	if (pvrsgx_kobj_pending(sdev, &kc))
		seq_buf_printf(sb, "kobjs graveyard %u (%llu pages) unmapped %u (%llu pages)\n",
			       kc.graveyard, kc.graveyard_pages, kc.unmapped, kc.unmapped_pages);
	seq_buf_printf(sb, "client unmaps waiting for the invalidate %u\n",
		       pvrsgx_ccb_inval_pending(sdev));
	/* After a failed start the clocks are still on; after a stop they are not. */
	if (!regs || !READ_ONCE(sdev->powered))
		return;
	dump_regs(sb, sdev);
}

#define COREDUMP_BYTES	SZ_512K

static void dump_lookup(struct seq_buf *sb, const char *name, struct pvrsgx_mmu *mmu, u32 addr)
{
	u32 pde, pte;

	if (!mmu)
		return;
	if (pvrsgx_mmu_lookup(mmu, addr, &pde, &pte))
		seq_buf_printf(sb, "  %s directory 0x%08x: pde 0x%08x pte 0x%08x\n", name,
			       pvrsgx_mmu_pd_addr(mmu), pde, pte);
	else
		seq_buf_printf(sb, "  %s directory 0x%08x: busy\n", name, pvrsgx_mmu_pd_addr(mmu));
}

/*
 * What the BIF was set to, and how each directory the job could have used
 * translates the faulting address. After a start, so every register is safe
 * to read.
 */
static void dump_bif(struct seq_buf *sb, struct pvrsgx_device *sdev, struct pvrsgx_job *bad)
{
	const struct pvrsgx_core_regs *cr = sdev->cr;
	u32 stat = sgx_rd(sdev, SGX_CR_BIF_INT_STAT);
	u32 addr = sgx_rd(sdev, SGX_CR_BIF_FAULT) & cr->bif_fault_addr;

	if (cr->bif_bank0)
		seq_buf_printf(sb, "BIF: bank set 0x%08x bank0 0x%08x mem req 0x%08x\n",
			       sgx_rd(sdev, cr->bif_bank_set), sgx_rd(sdev, cr->bif_bank0),
			       sgx_rd(sdev, SGX_CR_BIF_MEM_REQ_STAT));
	else
		seq_buf_printf(sb, "BIF: mem req 0x%08x\n", sgx_rd(sdev, SGX_CR_BIF_MEM_REQ_STAT));
	for (unsigned int i = 0; i < sdev->family->num_dir_lists; i++)
		seq_buf_printf(sb, "  dir list %2u: 0x%08x\n", i,
			       sgx_rd(sdev, sgx_cr_bif_dir_list_base(i)));
	for (unsigned int i = 0; i < 16; i++)
		seq_buf_printf(sb, "  use code base %2u: 0x%08x\n", i,
			       sgx_rd(sdev, cr->use_code_base0 + 4 * i));
	seq_buf_printf(sb, "  pds exec base: 0x%08x\n", sgx_rd(sdev, cr->pds_exec_base));
	if (!(stat & cr->bif_int_stat_fault_req))
		return;
	seq_buf_printf(sb, "fault at 0x%08x: requestor 0x%04x type %u\n", addr,
		       field_get(cr->bif_int_stat_fault_req, stat),
		       field_get(cr->bif_int_stat_fault_type, stat));
	dump_lookup(sb, "job's", bad->ctx->vm->mmu, addr);
	dump_lookup(sb, "firmware's", sdev->kernel_mmu, addr);
	if (!pvrsgx_core_single_context(sdev->family))
		dump_lookup(sb, "idle", sdev->idle_mmu, addr);
}

/*
 * PROBE (#388): the DPM's free-list state at a fault in the 3D-params heap, read
 * only. The named DPM registers, the PB descriptor, and the free-list words at the
 * faulting page index, at that index without b14-15, and at the head and tail;
 * then every free-list link in the PB with b14 or b15 set.
 */
static void dump_dpm(struct seq_buf *sb, struct pvrsgx_device *sdev, u32 addr)
{
	static const u16 regs[] = {
		0x600, 0x604, 0x61c, 0x620, 0x624, 0x628, 0x62c, 0x630, 0x634, 0x638,
		0x63c, 0x648, 0x64c, 0x658, 0x65c, 0x660, 0x668, 0x674, 0x694, 0x698,
		0x69c, 0x700, 0x70c, 0x710, 0x724, 0x72c, 0x734, 0x740, 0xa74,
	};
	struct pvrsgx_pb *pb = READ_ONCE(sdev->pb);
	u32 base = pvrsgx_heaps(sdev)->params_3d.base, first, last, idx, words, n = 0;
	const u32 *fl, *pd;

	if (sdev->family->core != 545)
		return;
	for (int i = 0; i < ARRAY_SIZE(regs); i++)
		seq_buf_printf(sb, "DPM                  0x%04x 0x%08x\n", regs[i],
			       sgx_rd(sdev, regs[i]));
	if (!pb || !pb->freelist || !pb->desc)
		return;
	fl = kobj_cpu(pb->freelist);
	words = pb->freelist->km.size / 4;
	pd = kobj_cpu(pb->desc);
	for (unsigned int i = 0; i < sizeof(struct pvrsgx_fw_pb_desc) / 4; i++)
		seq_buf_printf(sb, "PB desc +0x%02x       0x%08x\n", i * 4, pd[i]);
	first = (kobj_va(pb->buf) - base) >> PAGE_SHIFT;
	last = first + pb->pages - 1;
	seq_buf_printf(sb, "PB pages 0x%x first 0x%x last 0x%x\n", pb->pages, first, last);
	idx = (addr - base) >> PAGE_SHIFT;
	if (addr >= base && idx < words) {
		u32 at[] = { idx, idx & 0x3fff, sgx_rd(sdev, 0x700) & 0xffff,
			     sgx_rd(sdev, 0x61c) & 0xffff, sgx_rd(sdev, 0x710) & 0xffff };

		for (int i = 0; i < ARRAY_SIZE(at); i++)
			for (u32 j = at[i] >= 2 ? at[i] - 2 : 0; j <= at[i] + 2 && j < words; j++)
				seq_buf_printf(sb, "FL[0x%04x]           0x%08x\n", j, fl[j]);
	}
	for (u32 i = first; i <= last && i < words; i++)
		if (fl[i] & 0xc000c000 && (fl[i] & 0xffff) != 0xffff &&
		    (fl[i] >> 16) != 0xffff && n++ < 32)
			seq_buf_printf(sb, "FL flagged 0x%04x    0x%08x\n", i, fl[i]);
	seq_buf_printf(sb, "FL flagged links: %u\n", n);
}

/*
 * Called from the timeout handler with the scheduler stopped, before the
 * restart: what the microkernel and the hung job left behind.
 */
void pvrsgx_coredump(struct pvrsgx_device *sdev, struct pvrsgx_job *bad)
{
	static const char *const types[] = {
		[DRM_POWERVR_SGX_JOB_TYPE_RENDER] = "render",
		[DRM_POWERVR_SGX_JOB_TYPE_TRANSFER] = "transfer",
		[DRM_POWERVR_SGX_JOB_TYPE_NULL] = "null",
	};
	unsigned long flags;
	struct seq_buf sb;
	char *buf;

	/* The timeout handler signals fences: no reclaim, so a dump can be lost but never waits. */
	buf = __vmalloc(COREDUMP_BYTES, GFP_NOWAIT | __GFP_NOWARN);
	if (!buf)
		return;
	seq_buf_init(&sb, buf, COREDUMP_BYTES);
	seq_buf_printf(&sb, "powervr_sgx hang: %s job, ccb %llu, reset %u\n",
		       bad->type < ARRAY_SIZE(types) ? types[bad->type] : "?", bad->ccb_seq,
		       sdev->reset_count);
	pvrsgx_dump_status(&sb, sdev, true);
	if (sdev->fw_running) {
		dump_bif(&sb, sdev, bad);
		dump_dpm(&sb, sdev, sgx_rd(sdev, SGX_CR_BIF_FAULT) & sdev->cr->bif_fault_addr);
	}
	pvrsgx_fw_dump(&sb, sdev, PVRSGX_FW_HOSTCTL, "hostctl");
	pvrsgx_fw_dump(&sb, sdev, PVRSGX_FW_TA3DCTL, "ta3dctl");
	pvrsgx_fw_dump(&sb, sdev, PVRSGX_FW_CCBCTL, "ccbctl");
	pvrsgx_fw_dump(&sb, sdev, PVRSGX_FW_CCB, "ccb");
	pvrsgx_job_dump(&sb, bad);
	if (seq_buf_has_overflowed(&sb))
		drm_warn(&sdev->base, "coredump truncated\n");
	/* devcoredump registers a device, which allocates: from a worker. */
	spin_lock_irqsave(&sdev->fence_lock, flags);
	if (!sdev->coredump) {
		sdev->coredump = buf;
		sdev->coredump_len = seq_buf_used(&sb);
		buf = NULL;
	}
	spin_unlock_irqrestore(&sdev->fence_lock, flags);
	vfree(buf);
	queue_work(system_dfl_wq, &sdev->coredump_work);
}

static void coredump_work_fn(struct work_struct *work)
{
	struct pvrsgx_device *sdev = container_of(work, struct pvrsgx_device, coredump_work);
	unsigned long flags;
	size_t len;
	void *buf;

	spin_lock_irqsave(&sdev->fence_lock, flags);
	buf = sdev->coredump;
	len = sdev->coredump_len;
	sdev->coredump = NULL;
	spin_unlock_irqrestore(&sdev->fence_lock, flags);
	if (buf)
		dev_coredumpv(sdev->base.dev, buf, len, GFP_KERNEL);
}

void pvrsgx_coredump_init(struct pvrsgx_device *sdev)
{
	INIT_WORK(&sdev->coredump_work, coredump_work_fn);
}

void pvrsgx_coredump_fini(struct pvrsgx_device *sdev)
{
	cancel_work_sync(&sdev->coredump_work);
	vfree(sdev->coredump);
	sdev->coredump = NULL;
}
