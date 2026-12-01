// SPDX-License-Identifier: GPL-2.0-only
/* Copyright © 2026 Joseph Telaak */

#include <drm/drm_debugfs.h>
#include <drm/drm_drv.h>
#include <drm/drm_file.h>
#include <drm/drm_mm.h>
#include <drm/drm_print.h>

#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/module.h>
#include <linux/ktime.h>
#include <linux/pm_runtime.h>
#include <linux/seq_buf.h>
#include <linux/seq_file.h>
#include <linux/slab.h>

#include "pvrsgx_debugfs.h"
#include "pvrsgx_device.h"
#include "pvrsgx_dump.h"
#include "pvrsgx_fw.h"
#include "pvrsgx_kobj.h"
#include "pvrsgx_render.h"
#include "pvrsgx_regs.h"

/*
 * The registers only while the device is still bound and already awake:
 * reading never resumes the GPU, and a suspend can't start under the read.
 */
static int status_show(struct seq_file *m, void *unused)
{
	struct drm_debugfs_entry *entry = m->private;
	struct pvrsgx_device *sdev = to_pvrsgx_device(entry->dev);
	struct seq_buf sb;
	char *buf = kmalloc(SZ_4K, GFP_KERNEL);
	int idx, awake;

	if (!buf)
		return -ENOMEM;
	if (!drm_dev_enter(entry->dev, &idx)) {
		kfree(buf);
		return -ENODEV;
	}
	/* -EINVAL: runtime PM is off and the device always on. */
	awake = pm_runtime_get_if_active(sdev->base.dev);
	seq_buf_init(&sb, buf, SZ_4K);
	pvrsgx_dump_status(&sb, sdev, awake > 0 || awake == -EINVAL);
	if (awake > 0)
		pm_runtime_put(sdev->base.dev);
	drm_dev_exit(idx);
	seq_puts(m, seq_buf_str(&sb));
	kfree(buf);
	return 0;
}

/* The microkernel's control blocks, raw, with a timestamp: memory only, so safe to poll. */
static int ctlblk_show(struct seq_file *m, void *unused)
{
	struct drm_debugfs_entry *entry = m->private;
	struct pvrsgx_device *sdev = to_pvrsgx_device(entry->dev);
	struct seq_buf sb;
	char *buf = kmalloc(SZ_2K, GFP_KERNEL);

	if (!buf)
		return -ENOMEM;
	seq_buf_init(&sb, buf, SZ_2K);
	seq_buf_printf(&sb, "t %lld gen %u\n", ktime_get_ns(), READ_ONCE(sdev->fw_gen));
	pvrsgx_fw_dump(&sb, sdev, PVRSGX_FW_TA3DCTL, "ta3dctl");
	pvrsgx_fw_dump(&sb, sdev, PVRSGX_FW_HOSTCTL, "hostctl");
	seq_puts(m, seq_buf_str(&sb));
	kfree(buf);
	return 0;
}

/* The last render's dataset: region headers, tail pointers, RT data, syncs. */
static int render_show(struct seq_file *m, void *unused)
{
	struct drm_debugfs_entry *entry = m->private;
	struct pvrsgx_device *sdev = to_pvrsgx_device(entry->dev);
	struct seq_buf sb;
	char *buf = kvmalloc(SZ_64K, GFP_KERNEL);

	if (!buf)
		return -ENOMEM;
	seq_buf_init(&sb, buf, SZ_64K);
	pvrsgx_render_dump_last(&sb, sdev);
	seq_puts(m, seq_buf_str(&sb));
	if (seq_buf_has_overflowed(&sb))
		seq_puts(m, "(truncated)\n");
	kvfree(buf);
	return 0;
}

/*
 * Bring-up probe (off unless inval_probe=1): which event bits a cache
 * invalidate raises. With the GPU awake and idle, each named PDS invalidate
 * register in turn is written 1, then EVENT_STATUS and EVENT_STATUS2 are read
 * before, after up to 1 ms, and after clearing whatever rose. Named registers
 * only. Reading the file runs the probe.
 */
static bool pvrsgx_inval_probe;
module_param_named(inval_probe, pvrsgx_inval_probe, bool, 0444);
MODULE_PARM_DESC(inval_probe, "Bring-up: debugfs inval_probe writes the PDS invalidates (default off)");

static int inval_probe_show(struct seq_file *m, void *unused)
{
	struct drm_debugfs_entry *entry = m->private;
	struct pvrsgx_device *sdev = to_pvrsgx_device(entry->dev);
	const struct pvrsgx_core_regs *cr = sdev->cr;
	const struct {
		const char *name;
		u32 reg;
	} inv[] = {
		{ "PDS_INV0", SGX_CR_PDS_INV0 },
		{ "PDS_INV1", SGX_CR_PDS_INV1 },
		{ "PDS_INV2", cr->pds_inv2 },
		{ "PDS_INV3", cr->pds_inv3 },
		{ "PDS_INV_CSC", SGX_CR_PDS_INV_CSC },
	};
	int idx, ret;

	if (!pvrsgx_inval_probe)
		return -EPERM;
	if (!drm_dev_enter(entry->dev, &idx))
		return -ENODEV;
	ret = pm_runtime_resume_and_get(sdev->base.dev);
	if (ret < 0) {
		drm_dev_exit(idx);
		return ret;
	}
	seq_printf(m, "start: CLKGATESTATUS 0x%08x EVENT_STATUS 0x%08x EVENT_STATUS2 0x%08x\n",
		   sgx_rd(sdev, cr->clkgatestatus), sgx_rd(sdev, SGX_CR_EVENT_STATUS),
		   sgx_rd(sdev, SGX_CR_EVENT_STATUS2));
	for (int i = 0; i < ARRAY_SIZE(inv); i++) {
		u32 s0, s20, s1 = 0, s21 = 0, us;

		if (!inv[i].reg)
			continue;
		s0 = sgx_rd(sdev, SGX_CR_EVENT_STATUS);
		s20 = sgx_rd(sdev, SGX_CR_EVENT_STATUS2);
		sgx_wr(sdev, inv[i].reg, 1);
		for (us = 0; us < 1000; us += 10) {
			s1 = sgx_rd(sdev, SGX_CR_EVENT_STATUS);
			s21 = sgx_rd(sdev, SGX_CR_EVENT_STATUS2);
			if ((s1 & ~s0) || (s21 & ~s20))
				break;
			usleep_range(10, 20);
		}
		seq_printf(m, "%-11s 0x%04x: STATUS 0x%08x -> 0x%08x  STATUS2 0x%08x -> 0x%08x  after %u us",
			   inv[i].name, inv[i].reg, s0, s1, s20, s21, us);
		if (s1 & ~s0)
			sgx_wr(sdev, SGX_CR_EVENT_HOST_CLEAR, s1 & ~s0);
		if (s21 & ~s20)
			sgx_wr(sdev, SGX_CR_EVENT_HOST_CLEAR2, s21 & ~s20);
		seq_printf(m, "  cleared: 0x%08x 0x%08x", sgx_rd(sdev, SGX_CR_EVENT_STATUS),
			   sgx_rd(sdev, SGX_CR_EVENT_STATUS2));
		/* SGX530: its invalidate-done register (unnamed; read only, cumulative) */
		if (sdev->family->core == 530)
			seq_printf(m, "  0x138 0x%08x", sgx_rd(sdev, 0x138));
		seq_puts(m, "\n");
	}
	pm_runtime_put(sdev->base.dev);
	drm_dev_exit(idx);
	return 0;
}

/*
 * Bring-up (wip only): the kernel's own GPU memory, raw, for before/after diffs. Records of
 * "KOBJ" tag dev_addr bytes, then the bytes: the firmware's data, code and PD-table buffers
 * (tags 100-102), then every live kernel object by range (tag = range), each capped at 64 KiB.
 * Memory only, never the registers.
 */
static void kmem_rec(struct seq_file *m, u32 tag, u32 addr, const void *p, u32 n)
{
	u32 h[4] = { 0x4a424f4b, tag, addr, n };

	seq_write(m, h, sizeof(h));
	seq_write(m, p, n);
}

static int kmem_show(struct seq_file *m, void *unused)
{
	struct drm_debugfs_entry *entry = m->private;
	struct pvrsgx_device *sdev = to_pvrsgx_device(entry->dev);
	const struct pvrsgx_kmem *fw[] = { &sdev->fw.data, &sdev->fw.code, &sdev->fw.pdtable };
	struct drm_mm_node *node;
	int idx;

	if (!drm_dev_enter(entry->dev, &idx))
		return -ENODEV;
	for (int i = 0; i < ARRAY_SIZE(fw); i++)
		if (fw[i]->cpu)
			kmem_rec(m, 100 + i, fw[i]->dev_addr, fw[i]->cpu, fw[i]->size);
	mutex_lock(&sdev->kobj_lock);
	for (int r = 0; r < PVRSGX_KRANGE_COUNT; r++) {
		drm_mm_for_each_node(node, &sdev->krange[r]) {
			struct pvrsgx_kobj *o = container_of(node, struct pvrsgx_kobj, node);

			if (o->km.cpu)
				kmem_rec(m, r, o->km.dev_addr, o->km.cpu,
					 min_t(u32, o->km.size, SZ_64K));
		}
	}
	mutex_unlock(&sdev->kobj_lock);
	drm_dev_exit(idx);
	return 0;
}


/*
 * Bring-up (wip only): reading this restarts the microkernel as a hang's recovery does (the
 * full start, with its reset), without a hang. Only while idle: for testing whether a reset
 * between two jobs changes the second.
 */
static int restart_show(struct seq_file *m, void *unused)
{
	struct drm_debugfs_entry *entry = m->private;
	struct pvrsgx_device *sdev = to_pvrsgx_device(entry->dev);
	int idx, err;

	if (!drm_dev_enter(entry->dev, &idx))
		return -ENODEV;
	mutex_lock(&sdev->reset_lock);
	drm_sched_stop(&sdev->sched, NULL);
	WRITE_ONCE(sdev->fw_running, false);
	WRITE_ONCE(sdev->faulted, false);
	err = pvrsgx_fw_start(sdev);
	drm_sched_start(&sdev->sched, 0);
	mutex_unlock(&sdev->reset_lock);
	drm_dev_exit(idx);
	seq_printf(m, "restart %d\n", err);
	return 0;
}


/* Bring-up (wip only): the SOFT_RESET bits debugfs softreset pulses, while idle. */
static unsigned int probe_softreset_mask;
module_param(probe_softreset_mask, uint, 0644);

static int softreset_show(struct seq_file *m, void *unused)
{
	struct drm_debugfs_entry *entry = m->private;
	struct pvrsgx_device *sdev = to_pvrsgx_device(entry->dev);
	u32 mask = probe_softreset_mask;
	int idx;

	if (!drm_dev_enter(entry->dev, &idx))
		return -ENODEV;
	mutex_lock(&sdev->reset_lock);
	sgx_wr(sdev, SGX_CR_SOFT_RESET, mask);
	sgx_rd(sdev, SGX_CR_SOFT_RESET);
	udelay(10);
	sgx_wr(sdev, SGX_CR_SOFT_RESET, 0);
	sgx_rd(sdev, SGX_CR_SOFT_RESET);
	udelay(10);
	mutex_unlock(&sdev->reset_lock);
	drm_dev_exit(idx);
	seq_printf(m, "softreset 0x%x\n", mask);
	return 0;
}

/*
 * Bring-up (wip only): debugfs regpoll samples probe_regpoll_regs every
 * 20-40 us for probe_regpoll_ms and prints each change ("t_us reg value").
 * Read only; a register is read only while the GPU is powered.
 */
static unsigned int probe_regpoll_regs[8] = { 0x004, 0x12c, 0xb08, 0xb14, 0xb10, 0x138 };
static int probe_regpoll_n = 6;
module_param_array(probe_regpoll_regs, uint, &probe_regpoll_n, 0644);
static unsigned int probe_regpoll_ms = 500;
module_param(probe_regpoll_ms, uint, 0644);

#define REGPOLL_MAX 4096

static int regpoll_show(struct seq_file *m, void *unused)
{
	struct drm_debugfs_entry *entry = m->private;
	struct pvrsgx_device *sdev = to_pvrsgx_device(entry->dev);
	u32 last[8], (*rec)[3];
	int n = min(probe_regpoll_n, 8), nrec = 0, idx;
	ktime_t t0, end;
	bool powered = false;

	rec = kvmalloc_array(REGPOLL_MAX, sizeof(*rec), GFP_KERNEL);
	if (!rec)
		return -ENOMEM;
	if (!drm_dev_enter(entry->dev, &idx)) {
		kvfree(rec);
		return -ENODEV;
	}
	for (int i = 0; i < n; i++)
		last[i] = ~0u;
	t0 = ktime_get();
	end = ktime_add_ms(t0, probe_regpoll_ms);
	while (ktime_before(ktime_get(), end) && nrec < REGPOLL_MAX - 8) {
		u32 t = ktime_us_delta(ktime_get(), t0);

		if (!READ_ONCE(sdev->powered)) {
			if (powered && nrec < REGPOLL_MAX)
				rec[nrec][0] = t, rec[nrec][1] = 0xffff, rec[nrec++][2] = 0;
			powered = false;
			for (int i = 0; i < n; i++)
				last[i] = ~0u;
			usleep_range(100, 200);
			continue;
		}
		powered = true;
		for (int i = 0; i < n; i++) {
			u32 reg = probe_regpoll_regs[i], v;

			if (reg >= 0x4000 || (reg & 3))
				continue;
			v = sgx_rd(sdev, reg);
			if (v != last[i]) {
				last[i] = v;
				rec[nrec][0] = t, rec[nrec][1] = reg, rec[nrec++][2] = v;
			}
		}
		usleep_range(20, 40);
	}
	drm_dev_exit(idx);
	for (int i = 0; i < nrec; i++) {
		if (rec[i][1] == 0xffff)
			seq_printf(m, "%8u off\n", rec[i][0]);
		else
			seq_printf(m, "%8u 0x%03x 0x%08x\n", rec[i][0], rec[i][1], rec[i][2]);
	}
	kvfree(rec);
	return 0;
}

/* Bring-up (wip only): debugfs hostkick bumps the kicker count and writes EVENT_KICK, no CCB command. */
static int hostkick_show(struct seq_file *m, void *unused)
{
	struct drm_debugfs_entry *entry = m->private;
	struct pvrsgx_device *sdev = to_pvrsgx_device(entry->dev);
	int idx;

	if (!drm_dev_enter(entry->dev, &idx))
		return -ENODEV;
	if (READ_ONCE(sdev->powered)) {
		/* the kicker count must change, as pvrsgx_ccb_send() does */
		*(u32 *)sdev->fw.cpu[PVRSGX_FW_KICKER] =
			(*(u32 *)sdev->fw.cpu[PVRSGX_FW_KICKER] + 1) & 0xff;
		wmb();
		sgx_wr(sdev, SGX_CR_EVENT_KICK, SGX_CR_EVENT_KICK_NOW);
	}
	drm_dev_exit(idx);
	seq_printf(m, "hostkick %d\n", READ_ONCE(sdev->powered));
	return 0;
}

/* Bring-up (wip only): debugfs regwrite writes probe_regwrite reg,value pairs (SGX530). */
static unsigned int probe_regwrite[16];
static int probe_regwrite_n;
module_param_array(probe_regwrite, uint, &probe_regwrite_n, 0644);

static int regwrite_show(struct seq_file *m, void *unused)
{
	struct drm_debugfs_entry *entry = m->private;
	struct pvrsgx_device *sdev = to_pvrsgx_device(entry->dev);
	int idx;

	if (!drm_dev_enter(entry->dev, &idx))
		return -ENODEV;
	for (int i = 0; READ_ONCE(sdev->powered) && sdev->family->core == 530 &&
	     i + 1 < probe_regwrite_n; i += 2) {
		if (probe_regwrite[i] >= 0x4000 || (probe_regwrite[i] & 3))
			continue;
		sgx_wr(sdev, probe_regwrite[i], probe_regwrite[i + 1]);
		seq_printf(m, "0x%03x = 0x%08x -> 0x%08x\n", probe_regwrite[i], probe_regwrite[i + 1],
			   sgx_rd(sdev, probe_regwrite[i]));
	}
	drm_dev_exit(idx);
	return 0;
}

static const struct drm_debugfs_info pvrsgx_debugfs_list[] = {
	{ "status", status_show, 0 },
	{ "ctlblk", ctlblk_show, 0 },
	{ "render", render_show, 0 },
	{ "inval_probe", inval_probe_show, 0 },
	{ "kmem", kmem_show, 0 },
	{ "restart", restart_show, 0 },
	{ "softreset", softreset_show, 0 },
	{ "regpoll", regpoll_show, 0 },
	{ "hostkick", hostkick_show, 0 },
	{ "regwrite", regwrite_show, 0 },
};

void pvrsgx_debugfs_init(struct drm_minor *minor)
{
	drm_debugfs_add_files(minor->dev, pvrsgx_debugfs_list, ARRAY_SIZE(pvrsgx_debugfs_list));
}
