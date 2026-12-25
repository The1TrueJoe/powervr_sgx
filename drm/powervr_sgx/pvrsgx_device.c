// SPDX-License-Identifier: GPL-2.0-only
/* Copyright © 2026 Joseph Telaak */

#include <drm/drm_managed.h>
#include <drm/drm_print.h>
#if IS_ENABLED(CONFIG_DRM_POWERVR_SGX_GMA500)
#include <drm/gma500_sgx.h>
#endif

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/iopoll.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/seq_buf.h>
#include <linux/shrinker.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>

#include "pvrsgx_ccb.h"
#include "pvrsgx_core.h"
#include "pvrsgx_device.h"
#include "pvrsgx_drv.h"
#include "pvrsgx_fw.h"
#include "pvrsgx_job.h"
#include "pvrsgx_trace.h"
#include "pvrsgx_kobj.h"
#include "pvrsgx_mmu.h"
#include "pvrsgx_render.h"

int pvrsgx_poll(struct pvrsgx_device *sdev, const u32 *addr, u32 mask, u32 val,
		unsigned int timeout_us)
{
	ktime_t end = ktime_add_us(ktime_get(), timeout_us);

	for (;;) {
		if ((READ_ONCE(*addr) & mask) == val)
			return 0;
		if (ktime_after(ktime_get(), end))
			return (READ_ONCE(*addr) & mask) == val ? 0 : -ETIMEDOUT;
		usleep_range(20, 50);
	}
}

/*
 * Pages whose caching changed stay write-combined in a pool for the next kmem:
 * changing a page's caching on x86 purges every lazy vmap and flushes every
 * CPU's TLB, and a render target's dataset comes and goes with the target
 * (X's pixmaps, #36). A pooled page stays charged to the cgroup that first
 * allocated it.
 */
#define PVRSGX_POOL_MAX 2048 /* pages: 8 MiB */

/* Up to n pages from the pool into pages; how many. */
static unsigned int pool_take(struct pvrsgx_device *sdev, struct page **pages, unsigned int n)
{
	unsigned int i;

	spin_lock(&sdev->pool.lock);
	for (i = 0; i < n && sdev->pool.count; i++) {
		pages[i] = list_first_entry(&sdev->pool.pages, struct page, lru);
		list_del(&pages[i]->lru);
		sdev->pool.count--;
	}
	spin_unlock(&sdev->pool.lock);
	return i;
}

/* Write-combined pages back into the pool, the ones past its size to the system. */
static void pool_give(struct pvrsgx_device *sdev, struct page **pages, unsigned int n)
{
	unsigned int i;

	spin_lock(&sdev->pool.lock);
	for (i = 0; i < n && sdev->pool.count < PVRSGX_POOL_MAX; i++) {
		list_add(&pages[i]->lru, &sdev->pool.pages);
		sdev->pool.count++;
	}
	spin_unlock(&sdev->pool.lock);
	if (i == n)
		return;
	pvrsgx_pages_wb(pages + i, n - i);
	for (; i < n; i++)
		__free_page(pages[i]);
}

/* Up to n pooled pages back to the system, write-back again; how many. */
static unsigned long pool_drain(struct pvrsgx_device *sdev, unsigned long n)
{
	struct page *batch[64];
	unsigned long done = 0;

	while (done < n) {
		unsigned int k = pool_take(sdev, batch, min_t(unsigned long, n - done,
							      ARRAY_SIZE(batch)));

		if (!k)
			break;
		pvrsgx_pages_wb(batch, k);
		for (unsigned int i = 0; i < k; i++)
			__free_page(batch[i]);
		done += k;
	}
	return done;
}

static unsigned long pool_count(struct shrinker *s, struct shrink_control *sc)
{
	struct pvrsgx_device *sdev = s->private_data;

	return READ_ONCE(sdev->pool.count) ?: SHRINK_EMPTY;
}

static unsigned long pool_scan(struct shrinker *s, struct shrink_control *sc)
{
	unsigned long n = pool_drain(s->private_data, sc->nr_to_scan);

	return n ?: SHRINK_STOP;
}

int pvrsgx_kmem_pool_init(struct pvrsgx_device *sdev)
{
	spin_lock_init(&sdev->pool.lock);
	INIT_LIST_HEAD(&sdev->pool.pages);
	sdev->pool.shrinker = shrinker_alloc(0, "drm-powervr_sgx-pool");
	if (!sdev->pool.shrinker)
		return -ENOMEM;
	sdev->pool.shrinker->count_objects = pool_count;
	sdev->pool.shrinker->scan_objects = pool_scan;
	sdev->pool.shrinker->private_data = sdev;
	shrinker_register(sdev->pool.shrinker);
	return 0;
}

/* After the last kmem is released. */
void pvrsgx_kmem_pool_fini(struct pvrsgx_device *sdev)
{
	shrinker_free(sdev->pool.shrinker);
	pool_drain(sdev, ULONG_MAX);
}

/*
 * One page needs no mapping of its own: on x86 its linear map is already
 * write-combined. A render target's dataset is mostly one-page objects
 * (#36), and every vmap's vunmap adds to the lazy purges.
 */
static void *kmem_map(struct pvrsgx_kmem *km)
{
	if (km->npages == 1)
		return pvrsgx_table_map(km->pages[0]);
	return vmap(km->pages, km->npages, VM_MAP, pgprot_writecombine(PAGE_KERNEL));
}

static void kmem_unmap(struct pvrsgx_kmem *km)
{
	if (km->npages == 1)
		pvrsgx_table_unmap(km->cpu);
	else
		vunmap(km->cpu);
}

/*
 * Kernel-owned memory at a fixed device address, mapped in the firmware's
 * directory, zeroed. Pages below 4 GiB, write-combined in every CPU mapping,
 * from the pool first. gfp adds to GFP_KERNEL: __GFP_ACCOUNT for what a
 * client's ioctl allocates.
 */
int pvrsgx_kmem_alloc(struct pvrsgx_device *sdev, struct pvrsgx_kmem *km,
		      u32 dev_addr, u32 size, u32 pte_flags, gfp_t gfp)
{
	unsigned int i, pooled;
	int err = -ENOMEM;

	km->dev_addr = dev_addr;
	km->size = PAGE_ALIGN(size);
	km->npages = km->size >> PAGE_SHIFT;
	km->pages = kvcalloc(km->npages, sizeof(*km->pages), GFP_KERNEL | gfp);
	if (!km->pages)
		return -ENOMEM;
	pooled = pool_take(sdev, km->pages, km->npages);
	for (i = pooled; i < km->npages; i++) {
		km->pages[i] = alloc_page(GFP_KERNEL | __GFP_ZERO | __GFP_DMA32 | gfp);
		if (!km->pages[i])
			goto err_free;
	}
	if (pvrsgx_pages_wc(sdev->base.dev, km->pages + pooled, km->npages - pooled))
		goto err_free;
	km->cpu = kmem_map(km);
	if (!km->cpu)
		goto err_give;
	/* (the new pages came zeroed) */
	memset(km->cpu, 0, (size_t)pooled << PAGE_SHIFT);
	if (!km->mmu)
		km->mmu = sdev->kernel_mmu;
	err = pvrsgx_mmu_map_pages(km->mmu, dev_addr, km->pages, km->npages, pte_flags);
	if (err)
		goto err_unmap;
	return 0;

err_unmap:
	kmem_unmap(km);
err_give:
	pool_give(sdev, km->pages, km->npages);
	goto err_out;
err_free:
	/* Only the pooled pages are surely write-combined: the new ones go back write-back. */
	if (i > pooled)
		pvrsgx_pages_wb(km->pages + pooled, i - pooled);
	while (i-- > pooled)
		__free_page(km->pages[i]);
	pool_give(sdev, km->pages, pooled);
err_out:
	kvfree(km->pages);
	km->pages = NULL;
	return err;
}

void pvrsgx_kmem_free(struct pvrsgx_device *sdev, struct pvrsgx_kmem *km)
{
	if (!km->pages)
		return;
	pvrsgx_mmu_unmap(km->mmu, km->dev_addr, km->size);
	pvrsgx_kmem_release(sdev, km);
}

/* The memory of kmem the caller has already unmapped from the GPU, to the pool. */
void pvrsgx_kmem_release(struct pvrsgx_device *sdev, struct pvrsgx_kmem *km)
{
	if (!km->pages)
		return;
	kmem_unmap(km);
	pool_give(sdev, km->pages, km->npages);
	kvfree(km->pages);
	km->pages = NULL;
}

/* A few core clocks for a register write to take effect. */
static void reset_sleep(struct pvrsgx_device *sdev)
{
	sgx_rd(sdev, SGX_CR_SOFT_RESET);
	udelay(1);
}

static void soft_reset(struct pvrsgx_device *sdev, bool bif)
{
	sgx_wr(sdev, SGX_CR_SOFT_RESET,
	       sdev->cr->soft_reset_cores | (bif ? sdev->cr->soft_reset_bif : 0));
}

/* BIF_CTRL is 0 whenever the microkernel runs: its invalidates pulse a bit, then write 0. */
static void inval_dc(struct pvrsgx_device *sdev)
{
	sgx_wr(sdev, SGX_CR_BIF_CTRL, SGX_CR_BIF_CTRL_INVALDC);
	sgx_wr(sdev, SGX_CR_BIF_CTRL, 0);
	reset_sleep(sdev);
}

/* BRN_23944: the BIF paused, and a pending fault cleared, before a soft reset. */
static void bif_pause(struct pvrsgx_device *sdev)
{
	sgx_wr(sdev, SGX_CR_BIF_CTRL, SGX_CR_BIF_CTRL_PAUSE);
	reset_sleep(sdev);
	if (!(sgx_rd(sdev, SGX_CR_BIF_INT_STAT) & sdev->cr->bif_int_stat_fault_req))
		return;
	sgx_wr(sdev, SGX_CR_BIF_CTRL, SGX_CR_BIF_CTRL_PAUSE | SGX_CR_BIF_CTRL_CLEAR_FAULT);
	reset_sleep(sdev);
	sgx_wr(sdev, SGX_CR_BIF_CTRL, SGX_CR_BIF_CTRL_PAUSE);
	reset_sleep(sdev);
}

/*
 * The reset sequence for a single-core SGX5xx: reset everything, clear the directory
 * lists, take the cores out of reset with list 0 on a scratch directory that
 * absorbs faults left over from before, then give the microkernel its own
 * directory on the last list (list 15 on the SGX545).
 */
void pvrsgx_reset(struct pvrsgx_device *sdev, bool recovery)
{
	if (IS_ENABLED(CONFIG_DRM_POWERVR_SGX_SGX535) &&
	    (sdev->family->quirks & PVRSGX_QUIRK_BRN_23944))
		bif_pause(sdev);
	soft_reset(sdev, true);
	reset_sleep(sdev);

	sgx_wr(sdev, SGX_CR_BIF_CTRL, 0);
	sgx_wr_opt(sdev, sdev->cr->bif_bank_set, 0);
	sgx_wr_opt(sdev, sdev->cr->bif_bank0, 0);
	for (unsigned int i = 0; i < sdev->family->num_dir_lists; i++)
		sgx_wr(sdev, sgx_cr_bif_dir_list_base(i), 0);

	if (recovery) {
		sgx_wr(sdev, sgx_cr_bif_dir_list_base(0), pvrsgx_mmu_pd_addr(sdev->reset_mmu));
		reset_sleep(sdev);
		soft_reset(sdev, false);
		reset_sleep(sdev);
		inval_dc(sdev);

		/* Each faulting request completes on the scratch page every address maps. */
		for (int n = 0; n < 32; n++) {
			u32 stat = sgx_rd(sdev, SGX_CR_BIF_INT_STAT), addr;

			if (!(stat & sdev->cr->bif_int_stat_fault_req))
				break;
			addr = sgx_rd(sdev, SGX_CR_BIF_FAULT) & sdev->cr->bif_fault_addr;
			drm_warn(&sdev->base, "reset: page fault 0x%x at 0x%08x\n", stat, addr);
			soft_reset(sdev, true);
			sgx_wr(sdev, SGX_CR_EVENT_HOST_CLEAR, sgx_rd(sdev, SGX_CR_EVENT_STATUS));
			sgx_wr(sdev, SGX_CR_EVENT_HOST_CLEAR2, sgx_rd(sdev, SGX_CR_EVENT_STATUS2));
			reset_sleep(sdev);
			soft_reset(sdev, false);
			reset_sleep(sdev);
			inval_dc(sdev);
		}
	} else {
		soft_reset(sdev, false);
		reset_sleep(sdev);
	}

	sgx_wr_opt(sdev, sdev->cr->bif_bank0,
		   FIELD_PREP(SGX_CR_BIF_BANK0_INDEX_EDM, pvrsgx_dirlist_edm(sdev)));
	/* With one directory list the EDM's is list 0, set below. */
	if (pvrsgx_dirlist_edm(sdev))
		sgx_wr(sdev, sgx_cr_bif_dir_list_base(pvrsgx_dirlist_edm(sdev)),
		       pvrsgx_mmu_pd_addr(sdev->kernel_mmu));
	sgx_wr(sdev, sgx_cr_bif_dir_list_base(0),
	       pvrsgx_mmu_pd_addr(pvrsgx_idle_mmu(sdev)));
	inval_dc(sdev);

	sgx_wr(sdev, SGX_CR_SOFT_RESET, 0);
	reset_sleep(sdev);
}

/*
 * Behind the display engine (Clover Trail) the SGX's request is latched in the
 * display's IDENTITY register, and the MSI is sent on that latch's edge: a bit
 * left set blocks every later MSI.
 */
static void vdc_ack(struct pvrsgx_device *sdev)
{
	if (sdev->vdc)
		writel(PVRSGX_VDC_IRQ_SGX, sdev->vdc + PVRSGX_VDC_INT_IDENTITY);
}

/* Lets the SGX's bit through the display's mask and enable, or stops it. */
static void vdc_irq_enable(struct pvrsgx_device *sdev, bool on)
{
	void __iomem *vdc = sdev->vdc;
	u32 mask = readl(vdc + PVRSGX_VDC_INT_MASK);
	u32 enable = readl(vdc + PVRSGX_VDC_INT_ENABLE);

	if (on) {
		vdc_ack(sdev);
		writel(mask & ~PVRSGX_VDC_IRQ_SGX, vdc + PVRSGX_VDC_INT_MASK);
		writel(enable | PVRSGX_VDC_IRQ_SGX, vdc + PVRSGX_VDC_INT_ENABLE);
	} else {
		writel(enable & ~PVRSGX_VDC_IRQ_SGX, vdc + PVRSGX_VDC_INT_ENABLE);
		writel(mask | PVRSGX_VDC_IRQ_SGX, vdc + PVRSGX_VDC_INT_MASK);
		vdc_ack(sdev);
	}
}

/* The microkernel raises SW_EVENT when it wants the host. */
static irqreturn_t pvrsgx_irq(int irq, void *arg)
{
	struct pvrsgx_device *sdev = arg;
	unsigned int events = 0;
	u32 status;

	if (!READ_ONCE(sdev->powered)) {
		vdc_ack(sdev);
		return IRQ_NONE;
	}
	for (;;) {
		status = sgx_rd(sdev, SGX_CR_EVENT_STATUS) &
			 sgx_rd(sdev, SGX_CR_EVENT_HOST_ENABLE);
		if (!(status & SGX_CR_EVENT_STATUS_SW_EVENT)) {
			vdc_ack(sdev);
			break;
		}
		trace_pvrsgx_irq(status);
		sgx_wr(sdev, SGX_CR_EVENT_HOST_CLEAR,
		       SGX_CR_EVENT_HOST_CLEAR_SW_EVENT | SGX_CR_EVENT_HOST_CLEAR_MASTER_INTERRUPT);
		/* The display latches the SGX's line: clear it after the source. */
		vdc_ack(sdev);
		atomic_inc(&sdev->irq_count);
		/* Counted before the test below, which ends the loop without a latch. */
		if (events++)
			atomic_inc(&sdev->irq_late);
		/*
		 * An event between the two clears found the latch still set and
		 * sent no MSI of its own: look again behind the display, a few
		 * times at most.
		 */
		if (!sdev->vdc || events == 4)
			break;
	}
	if (!events)
		return IRQ_NONE;
	if (!READ_ONCE(sdev->fw_running))
		return IRQ_HANDLED;
	/*
	 * The microkernel may interrupt at TA and 3D completion too: wake the
	 * thread only for a finished job, an idle notice not yet acknowledged, or
	 * a lockup not yet reported.
	 */
	if (pvrsgx_job_oldest_done(sdev) ||
	    (pvrsgx_fw_hostctl(sdev, HOSTCTL_INTERRUPT_FLAGS) &
	     ~pvrsgx_fw_hostctl(sdev, HOSTCTL_INTERRUPT_CLEAR) & HOSTCTL_INTERRUPT_ACTIVE_POWER) ||
	    pvrsgx_fw_hostctl(sdev, HOSTCTL_UK_LOCKUPS) != READ_ONCE(sdev->uk_lockups))
		return IRQ_WAKE_THREAD;
	return IRQ_HANDLED;
}

static irqreturn_t pvrsgx_irq_thread(int irq, void *arg)
{
	struct pvrsgx_device *sdev = arg;
	u32 flags, clear, lockups;

	if (!READ_ONCE(sdev->fw_running))
		return IRQ_HANDLED;

	flags = pvrsgx_fw_hostctl(sdev, HOSTCTL_INTERRUPT_FLAGS);
	clear = pvrsgx_fw_hostctl(sdev, HOSTCTL_INTERRUPT_CLEAR);
	/* Reported once per count; the job's timeout does the recovery. */
	lockups = pvrsgx_fw_hostctl(sdev, HOSTCTL_UK_LOCKUPS);
	if (lockups != READ_ONCE(sdev->uk_lockups)) {
		WRITE_ONCE(sdev->uk_lockups, lockups);
		drm_err_ratelimited(&sdev->base, "microkernel reports a lockup (%u)\n", lockups);
	}
	/*
	 * The microkernel's idle notice: acknowledge it in the interrupt clear word.
	 * Powering down is runtime PM's business, so nothing else happens here.
	 */
	if ((flags & ~clear) & HOSTCTL_INTERRUPT_ACTIVE_POWER)
		pvrsgx_fw_hostctl_set(sdev, HOSTCTL_INTERRUPT_CLEAR,
				      clear | HOSTCTL_INTERRUPT_ACTIVE_POWER);

	pvrsgx_job_process_done(sdev);
	return IRQ_HANDLED;
}

#if IS_ENABLED(CONFIG_DRM_POWERVR_SGX_SGX535)
static uint pvrsgx_bringup_gate = 1;
module_param_named(bringup_gate, pvrsgx_bringup_gate, uint, 0444);
MODULE_PARM_DESC(bringup_gate,
		 "SGX535 bring-up: 1 reads registers only, 2 also runs the reset and BIF set-up, then puts the core back in reset, 3 also drives the 2D core through the MMU, 4 starts the microkernel instead, then stops it, 5 also sends it one empty command (default 1)");

static uint pvrsgx_bringup_kicks[8];
static int pvrsgx_bringup_kicks_n;
module_param_array_named(bringup_kicks, pvrsgx_bringup_kicks, uint, &pvrsgx_bringup_kicks_n,
			 0444);
MODULE_PARM_DESC(bringup_kicks,
		 "SGX535 bring-up: gate 3's follow-up kicks, each the kicker count b0-7, b29 invalidates the data cache first, b30 writes EVENT_KICKER again first, b31 skips EVENT_KICK (default one kick, the count +1)");

static int pvrsgx_bringup_2d_alpha = -1;
module_param_named(bringup_2d_alpha, pvrsgx_bringup_2d_alpha, int, 0444);
MODULE_PARM_DESC(bringup_2d_alpha,
		 "SGX535 bring-up: a value written to 2D_ALPHA before each 2D job at gate 3; -1 leaves it (default -1)");

/*
 * A core in bring-up that the driver identifies but can't run (SGX535): the
 * registers that are safe to read before a reset, for its fact sheet.
 */
static void log_reset_state(struct pvrsgx_device *sdev)
{
	u32 clkgatectl = sgx_rd(sdev, SGX_CR_CLKGATECTL);
	u32 clkgatestatus = sgx_rd(sdev, sdev->cr->clkgatestatus);
	u32 soft_reset = sgx_rd(sdev, SGX_CR_SOFT_RESET);
	u32 event_status = sgx_rd(sdev, SGX_CR_EVENT_STATUS);
	u32 host_enable = sgx_rd(sdev, SGX_CR_EVENT_HOST_ENABLE);
	u32 bif_ctrl = sgx_rd(sdev, SGX_CR_BIF_CTRL);

	drm_info(&sdev->base,
		 "%s before reset: CLKGATECTL 0x%08x CLKGATESTATUS 0x%08x SOFT_RESET 0x%08x EVENT_STATUS 0x%08x EVENT_HOST_ENABLE 0x%08x BIF_CTRL 0x%08x\n",
		 sdev->family->name, clkgatectl, clkgatestatus, soft_reset, event_status,
		 host_enable, bif_ctrl);
}

/* Gate 2b's device addresses: one 2D request window each, 256 MiB apart. */
#define TWOD_WIN_FAULT		0x30000000	/* never mapped */
#define TWOD_WIN_FW		0x40000000	/* the test page, in the firmware's directory */
#define TWOD_WIN_CLIENT		0x50000000	/* the test page, EDM-protected, in a client's */
#define TWOD_FILL_W		32		/* 32 by 32 ARGB8888: one 4 KiB page */
#define TWOD_FILL_STRIDE	(TWOD_FILL_W * 4)
#define TWOD_WORDS		((unsigned int)(SGX_MMU_PAGE_SIZE / 4))
#define TWOD_TIMEOUT_US		100000

struct twod_test {
	struct page *page;
	u32 *cpu;
	struct pvrsgx_mmu *client;
	bool fw_mapped;
};

static bool twod_idle(struct pvrsgx_device *sdev)
{
	return sgx_rd(sdev, SGX_CR_2D_SOCIF) == SGX_CR_2D_SOCIF_EMPTY &&
	       !(sgx_rd(sdev, SGX_CR_2D_BLIT_STATUS) & SGX_CR_2D_BLIT_STATUS_BUSY);
}

/* 1: a fault; 0: the 2D idle with its completion event; -EBUSY: neither yet. */
static int twod_state(struct pvrsgx_device *sdev)
{
	if (sgx_rd(sdev, SGX_CR_BIF_INT_STAT) & sdev->cr->bif_int_stat_fault_req)
		return 1;
	if (twod_idle(sdev) &&
	    (sgx_rd(sdev, SGX_CR_EVENT_STATUS) & SGX_CR_EVENT_STATUS_TWOD_COMPLETE))
		return 0;
	return -EBUSY;
}

/* One fill of the window's first page, fed through the slave port in one burst. */
static int twod_fill(struct pvrsgx_device *sdev, u32 color)
{
	const u32 w[] = {
		SGX_2D_DST_SURF_BH | SGX_2D_SURF_8888ARGB |
			FIELD_PREP(SGX_2D_SURF_STRIDE, TWOD_FILL_STRIDE),
		0,
		SGX_2D_BLIT_BH | SGX_2D_BLIT_USE_FILL | SGX_2D_BLIT_ROP3_PATCOPY,
		color,
		FIELD_PREP(SGX_2D_BLIT_X, 0) | FIELD_PREP(SGX_2D_BLIT_Y, 0),
		FIELD_PREP(SGX_2D_BLIT_X, TWOD_FILL_W) | FIELD_PREP(SGX_2D_BLIT_Y, TWOD_FILL_W),
		SGX_2D_FLUSH_BH,
	};
	u32 socif;
	int ret, st;

	BUILD_BUG_ON(ARRAY_SIZE(w) > SGX_2D_BURST_WORDS);
	ret = read_poll_timeout(sgx_rd, socif,
				FIELD_GET(SGX_CR_2D_SOCIF_FREE, socif) >= ARRAY_SIZE(w),
				10, TWOD_TIMEOUT_US, false, sdev, SGX_CR_2D_SOCIF);
	if (ret)
		return ret;
	if (pvrsgx_bringup_2d_alpha >= 0)
		sgx_wr(sdev, SGX_CR_2D_ALPHA, pvrsgx_bringup_2d_alpha);
	sgx_wr(sdev, SGX_CR_EVENT_HOST_CLEAR, SGX_CR_EVENT_STATUS_TWOD_COMPLETE);
	for (unsigned int i = 0; i < ARRAY_SIZE(w); i++)
		sgx_wr(sdev, SGX_2D_SLAVE_PORT + i * 4, w[i]);
	sgx_rd(sdev, SGX_2D_SLAVE_PORT + (ARRAY_SIZE(w) - 1) * 4);

	ret = read_poll_timeout(twod_state, st, st != -EBUSY, 10, TWOD_TIMEOUT_US, false, sdev);
	return ret ?: st;
}

static void twod_log(struct pvrsgx_device *sdev, const char *what, int ret)
{
	drm_info(&sdev->base,
		 "%s 2D %s: ret %d BIF_INT_STAT 0x%08x BIF_FAULT 0x%08x 2D_SOCIF 0x%08x 2D_BLIT_STATUS 0x%08x EVENT_STATUS 0x%08x\n",
		 sdev->family->name, what, ret, sgx_rd(sdev, SGX_CR_BIF_INT_STAT),
		 sgx_rd(sdev, SGX_CR_BIF_FAULT), sgx_rd(sdev, SGX_CR_2D_SOCIF),
		 sgx_rd(sdev, SGX_CR_2D_BLIT_STATUS), sgx_rd(sdev, SGX_CR_EVENT_STATUS));
}

static unsigned int twod_count(const u32 *cpu, u32 v)
{
	unsigned int n = 0;

	rmb();	/* the 2D's writes, seen idle, before the page */
	for (unsigned int i = 0; i < TWOD_WORDS; i++)
		n += READ_ONCE(cpu[i]) == v;
	return n;
}

/* After a fault: BRN_23944's clear-fault, the reset and its fault loop. */
static bool twod_recover(struct pvrsgx_device *sdev, const char *what)
{
	pvrsgx_reset(sdev, true);
	twod_log(sdev, what, 0);
	if ((sgx_rd(sdev, SGX_CR_BIF_INT_STAT) & sdev->cr->bif_int_stat_fault_req) ||
	    !twod_idle(sdev)) {
		drm_warn(&sdev->base, "%s: the 2D or the BIF didn't recover\n", sdev->family->name);
		return false;
	}
	return true;
}

/*
 * Gate 2b (docs/porting/cores/sgx535-gate2.md), with the core as gate 2a leaves
 * it: a fill that faults on list 0's empty directory, a fill through a page on
 * the firmware's list, then the same page EDM-protected in a client's
 * directory, which must fault. The 2D writes through BANK0's TA index.
 */
static void twod_bringup(struct pvrsgx_device *sdev, struct twod_test *t)
{
	const struct pvrsgx_core_regs *cr = sdev->cr;
	unsigned int edm = pvrsgx_dirlist_edm(sdev);
	unsigned int n;
	int ret;

	if (pci_resource_len(sdev->pdev, 0) < sdev->part->regs_off + 2 * SGX_2D_SLAVE_PORT) {
		drm_info(&sdev->base, "%s: no 2D slave port in the window\n", sdev->family->name);
		return;
	}
	t->page = alloc_page(GFP_KERNEL | __GFP_ZERO | __GFP_DMA32);
	if (!t->page)
		return;
	if (pvrsgx_pages_wc(sdev->base.dev, &t->page, 1)) {
		__free_page(t->page);
		t->page = NULL;
		return;
	}
	t->cpu = pvrsgx_table_map(t->page);
	if (!t->cpu)
		return;

	/* 1. A deliberate fault at the window's base. */
	sgx_wr(sdev, SGX_CR_BIF_TWOD_REQ_BASE, TWOD_WIN_FAULT);
	ret = twod_fill(sdev, 0xff00ff00);
	twod_log(sdev, "unmapped fill", ret);
	if (ret != 1)
		drm_warn(&sdev->base, "%s: the unmapped fill didn't fault\n", sdev->family->name);
	if (!twod_recover(sdev, "after the unmapped fill's reset") || ret != 1)
		return;

	/* 2. A fill through a page on the firmware's list. */
	memset32(t->cpu, 0xdeadbeef, TWOD_WORDS);
	wmb();	/* the page's old contents before the 2D can write it */
	if (!pvrsgx_mmu_range_empty(sdev->kernel_mmu, TWOD_WIN_FW, SGX_MMU_PAGE_SIZE) ||
	    pvrsgx_mmu_map_pages(sdev->kernel_mmu, TWOD_WIN_FW, &t->page, 1, 0))
		return;
	t->fw_mapped = true;
	wmb();	/* the page table before the directory cache is invalidated */
	sgx_wr(sdev, cr->bif_bank0, FIELD_PREP(SGX_CR_BIF_BANK0_INDEX_EDM, edm) |
	       FIELD_PREP(SGX_CR_BIF_BANK0_INDEX_TA, edm) |
	       FIELD_PREP(SGX_CR_BIF_BANK0_INDEX_2D, edm));
	inval_dc(sdev);
	sgx_wr(sdev, SGX_CR_BIF_TWOD_REQ_BASE, TWOD_WIN_FW);
	ret = twod_fill(sdev, 0x12345678);
	twod_log(sdev, "mapped fill", ret);
	n = twod_count(t->cpu, 0x12345678);
	drm_info(&sdev->base, "%s 2D mapped fill: %u of %u words hold 0x12345678, word 0 0x%08x\n",
		 sdev->family->name, n, TWOD_WORDS, READ_ONCE(t->cpu[0]));
	if (ret == 1)
		twod_recover(sdev, "after the mapped fill's reset");
	if (ret || n != TWOD_WORDS)
		return;

	/* 3. EDM-protect: the same page, on list 0, must fault and stay as it is. */
	t->client = pvrsgx_mmu_create(sdev);
	if (IS_ERR(t->client)) {
		t->client = NULL;
		return;
	}
	if (pvrsgx_mmu_map_pages(t->client, TWOD_WIN_CLIENT, &t->page, 1, SGX_MMU_PTE_EDMPROTECT))
		return;
	memset32(t->cpu, 0xdeadbeef, TWOD_WORDS);
	wmb();	/* the client's tables, then the page */
	sgx_wr(sdev, sgx_cr_bif_dir_list_base(0), pvrsgx_mmu_pd_addr(t->client));
	sgx_wr(sdev, cr->bif_bank0, FIELD_PREP(SGX_CR_BIF_BANK0_INDEX_EDM, edm));
	inval_dc(sdev);
	sgx_wr(sdev, SGX_CR_BIF_TWOD_REQ_BASE, TWOD_WIN_CLIENT);
	ret = twod_fill(sdev, 0x0badf00d);
	twod_log(sdev, "EDM-protected fill", ret);
	n = twod_count(t->cpu, 0xdeadbeef);
	drm_info(&sdev->base, "%s 2D EDM-protected fill: %s, %u of %u words unchanged\n",
		 sdev->family->name, ret == 1 ? "faulted" : "didn't fault", n, TWOD_WORDS);
	twod_recover(sdev, "after the EDM-protected fill's reset");
}

/* With the core back in reset: no list or request base points at these any more. */
static void twod_free(struct pvrsgx_device *sdev, struct twod_test *t)
{
	if (t->fw_mapped)
		pvrsgx_mmu_unmap(sdev->kernel_mmu, TWOD_WIN_FW, SGX_MMU_PAGE_SIZE);
	if (t->client) {
		pvrsgx_mmu_unmap(t->client, TWOD_WIN_CLIENT, SGX_MMU_PAGE_SIZE);
		pvrsgx_mmu_destroy(t->client);
	}
	if (t->cpu)
		pvrsgx_table_unmap(t->cpu);
	if (t->page) {
		pvrsgx_pages_wb(&t->page, 1);
		__free_page(t->page);
	}
}

/*
 * Gate 2 (docs/porting/cores/sgx535-gate2.md): every unit's clock forced on,
 * the reset the microkernel's start runs, its directory lists read back, then
 * the core put back in reset with every list cleared, since the driver frees
 * their directories on its way out.
 */
static void bif_bringup(struct pvrsgx_device *sdev)
{
	const struct pvrsgx_core_regs *cr = sdev->cr;
	unsigned int edm = pvrsgx_dirlist_edm(sdev);
	u32 clkgatectl = sgx_rd(sdev, SGX_CR_CLKGATECTL);
	u32 list0, list_edm, bank0, stat, fault, reads;
	struct twod_test t = {};
	bool ok = true;

	sgx_wr(sdev, SGX_CR_CLKGATECTL, SGX_CLKG_ALL(cr->clkgatectl_units, SGX_CLKG_ON));
	pvrsgx_reset(sdev, true);

	list0 = sgx_rd(sdev, sgx_cr_bif_dir_list_base(0));
	list_edm = sgx_rd(sdev, sgx_cr_bif_dir_list_base(edm));
	bank0 = sgx_rd(sdev, cr->bif_bank0);
	stat = sgx_rd(sdev, SGX_CR_BIF_INT_STAT);
	fault = sgx_rd(sdev, SGX_CR_BIF_FAULT);
	reads = sgx_rd(sdev, cr->bif_mem_req_stat);
	drm_info(&sdev->base,
		 "%s after reset: CLKGATESTATUS 0x%08x SOFT_RESET 0x%08x BIF_CTRL 0x%08x BANK0 0x%08x list 0 0x%08x list %u 0x%08x BIF_INT_STAT 0x%08x BIF_FAULT 0x%08x MEM_REQ_STAT 0x%08x\n",
		 sdev->family->name, sgx_rd(sdev, cr->clkgatestatus),
		 sgx_rd(sdev, SGX_CR_SOFT_RESET), sgx_rd(sdev, SGX_CR_BIF_CTRL), bank0,
		 list0, edm, list_edm, stat, fault, reads);
	if (list0 != pvrsgx_mmu_pd_addr(pvrsgx_idle_mmu(sdev)) ||
	    list_edm != pvrsgx_mmu_pd_addr(sdev->kernel_mmu) ||
	    FIELD_GET(SGX_CR_BIF_BANK0_INDEX_EDM, bank0) != edm) {
		drm_warn(&sdev->base, "%s: a directory list didn't read back as written\n",
			 sdev->family->name);
		ok = false;
	}
	if (stat & cr->bif_int_stat_fault_req) {
		drm_warn(&sdev->base, "%s: a page fault after the reset\n", sdev->family->name);
		ok = false;
	}
	if (ok && pvrsgx_bringup_gate >= 3)
		twod_bringup(sdev, &t);

	bif_pause(sdev);
	soft_reset(sdev, true);
	reset_sleep(sdev);
	sgx_wr(sdev, SGX_CR_BIF_CTRL, 0);
	sgx_wr(sdev, cr->bif_bank0, 0);
	for (unsigned int i = 0; i < sdev->family->num_dir_lists; i++)
		sgx_wr(sdev, sgx_cr_bif_dir_list_base(i), 0);
	if (pvrsgx_bringup_gate >= 3)
		sgx_wr(sdev, SGX_CR_BIF_TWOD_REQ_BASE, 0);
	sgx_wr(sdev, SGX_CR_CLKGATECTL, clkgatectl);
	twod_free(sdev, &t);
}

static void bringup(struct pvrsgx_device *sdev)
{
	log_reset_state(sdev);
	if (pvrsgx_bringup_gate >= 2)
		bif_bringup(sdev);
}

/* Below gate 4 an SGX535 is only identified, and bringup() runs. */
static bool bringup_identify_only(struct pvrsgx_device *sdev)
{
	return sdev->family->core == 535 && pvrsgx_bringup_gate < 4;
}

static void bringup_fw_state(struct pvrsgx_device *sdev, const char *when, char *buf)
{
	const struct pvrsgx_core_regs *cr = sdev->cr;
	struct seq_buf sb;
	char *line;

	drm_info(&sdev->base,
		 "%s microkernel %s: EVENT_STATUS 0x%08x CLKGATESTATUS 0x%08x BIF_INT_STAT 0x%08x BIF_FAULT 0x%08x\n",
		 sdev->family->name, when, sgx_rd(sdev, SGX_CR_EVENT_STATUS),
		 sgx_rd(sdev, cr->clkgatestatus), sgx_rd(sdev, SGX_CR_BIF_INT_STAT),
		 sgx_rd(sdev, SGX_CR_BIF_FAULT));
	if (!buf)
		return;
	seq_buf_init(&sb, buf, SZ_4K);
	pvrsgx_fw_dump(&sb, sdev, PVRSGX_FW_TA3DCTL, "ta3dctl");
	pvrsgx_fw_dump(&sb, sdev, PVRSGX_FW_HOSTCTL, "hostctl");
	while ((line = strsep(&buf, "\n")))
		if (*line)
			drm_info(&sdev->base, "  %s\n", line);
}

/*
 * One of bringup_kicks: the kicker count, then EVENT_KICK, and 20 ms later
 * whether a task ran (the heartbeat) and what the core reads.
 */
static void bringup_fw_kick(struct pvrsgx_device *sdev, u32 k)
{
	const u32 *t = sdev->fw.cpu[PVRSGX_FW_TA3DCTL];
	u32 *kicker = sdev->fw.cpu[PVRSGX_FW_KICKER];
	u32 hb = READ_ONCE(t[0x2a]);
	u32 inv = 0;

	*kicker = k & 0xff;
	/* The count reaches memory before the kick. */
	wmb();
	if (k & BIT(29)) {
		/*
		 * The init script's 0x804 again: its b28 invalidates the data
		 * cache, and EVENT_STATUS b26 says it finished.
		 */
		sgx_wr(sdev, 0x804, 0x1000ffff);
		read_poll_timeout_atomic(sgx_rd, inv, inv & BIT(26), 1, 1000, false, sdev,
					 SGX_CR_EVENT_STATUS);
		sgx_wr(sdev, SGX_CR_EVENT_HOST_CLEAR, BIT(26));
	}
	if (k & BIT(30))
		sgx_wr(sdev, SGX_CR_EVENT_KICKER, sdev->fw.addr[PVRSGX_FW_KICKER]);
	if (!(k & BIT(31)))
		sgx_wr(sdev, SGX_CR_EVENT_KICK, SGX_CR_EVENT_KICK_NOW);
	msleep(20);
	drm_info(&sdev->base,
		 "SGX535 kick 0x%08x: heartbeat %u -> %u, kicker %u, invalidate 0x%08x, EVENT_STATUS 0x%08x MEM_REQ_STAT 0x%08x\n",
		 k, hb, READ_ONCE(t[0x2a]), READ_ONCE(*kicker), inv,
		 sgx_rd(sdev, SGX_CR_EVENT_STATUS), sgx_rd(sdev, sdev->cr->bif_mem_req_stat));
}

/*
 * Gate 4 (bringup_gate=5): one command through the CCB, a PROCESS_QUEUES with no
 * cache control and nothing queued. The microkernel takes it off the ring and
 * counts it (done_seq).
 */
static void bringup_fw_command(struct pvrsgx_device *sdev, char *buf)
{
	const struct pvrsgx_fw_ta3d_ctl *t = sdev->fw.cpu[PVRSGX_FW_TA3DCTL];
	static const u32 none[6];
	u64 seq = 0, c;
	int err;

	err = pvrsgx_ccb_send(sdev, PVRSGX_KCMD_PROCESS_QUEUES, none, &seq);
	if (!err)
		err = read_poll_timeout(pvrsgx_ccb_consumed, c, c >= seq, 100,
					500 * USEC_PER_MSEC, false, sdev);
	if (err)
		drm_err(&sdev->base, "SGX535 command %llu not taken (%d)\n", seq, err);
	else
		drm_info(&sdev->base, "SGX535 command %llu taken\n", seq);
	/* The heartbeat: control block +0xa8 (ukernel/cores/sgx535.py). */
	drm_info(&sdev->base, "SGX535 done_seq %u heartbeat %u\n", READ_ONCE(t->done_seq),
		 READ_ONCE(((const u32 *)t)[0x2a]));
	bringup_fw_state(sdev, "after a command", buf);
}

/*
 * Gate 3 (bringup_gate=4, docs/porting/cores/sgx535.md): the microkernel has
 * started. Its control blocks, then again after a kick with no command,
 * which only advances its heartbeat. Then it stops, host-side: its own
 * power-off gates the clocks before deinit_script() writes a USE register, and
 * a USE register read while gated hung a CE4100. The probe then fails.
 */
static int bringup_fw(struct pvrsgx_device *sdev)
{
	char *buf = kmalloc(SZ_4K, GFP_KERNEL);
	u32 *kicker = sdev->fw.cpu[PVRSGX_FW_KICKER];

	bringup_fw_state(sdev, "started", buf);
	for (int i = 0; i < pvrsgx_bringup_kicks_n; i++)
		bringup_fw_kick(sdev, pvrsgx_bringup_kicks[i]);
	if (!pvrsgx_bringup_kicks_n) {
		/* A kick with no command: the count moves (never to 0), the CCB doesn't. */
		*kicker = ((*kicker + 1) & 0xff) ?: 1;
		/* The count reaches memory before the kick. */
		wmb();
		sgx_wr(sdev, SGX_CR_EVENT_KICK, SGX_CR_EVENT_KICK_NOW);
	}
	msleep(20);
	bringup_fw_state(sdev, "after an event", buf);
	if (pvrsgx_bringup_gate >= 5)
		bringup_fw_command(sdev, buf);
	kfree(buf);

	sgx_wr(sdev, SGX_CR_CLKGATECTL, SGX_CLKG_ALL(sdev->cr->clkgatectl_units, SGX_CLKG_ON));
	sgx_rd(sdev, SGX_CR_CLKGATECTL);
	WRITE_ONCE(sdev->fw_running, false);
	return -ENODEV;
}
#else
static inline void bringup(struct pvrsgx_device *sdev) { }
static inline bool bringup_identify_only(struct pvrsgx_device *sdev) { return false; }
#endif

/*
 * Which core this is (pvrsgx_core.c). Anything else is refused before the
 * driver writes a register: its errata, clocks and microkernel are unknown.
 */
static int identify(struct pvrsgx_device *sdev)
{
	if (!sdev->family) {
		drm_err(&sdev->base, "not an SGX core this driver knows; not touching it\n");
		return -ENODEV;
	}
	sdev->cr = sdev->family->regs;

	/* Safe on a core in any state. */
	sdev->core_id = sgx_rd(sdev, sdev->cr->core_id);
	sdev->core_rev = sgx_rd(sdev, sdev->cr->core_revision);

	if (!pvrsgx_core_family_usable(sdev->family) || bringup_identify_only(sdev)) {
		drm_info(&sdev->base,
			 "%s core id 0x%08x revision 0x%08x: this driver can't run an %s yet; not touching it further\n",
			 sdev->family->name, sdev->core_id, sdev->core_rev, sdev->family->name);
		if (IS_ENABLED(CONFIG_DRM_POWERVR_SGX_SGX535) && sdev->family->core == 535)
			bringup(sdev);
		return -ENODEV;
	}
	if (pvrsgx_core_single_context(sdev->family)) {
		if (!pvrsgx_allow_unisolated) {
			drm_err(&sdev->base,
				"%s has one memory context: every client could reach the firmware and the other clients' commands. Not running it; powervr_sgx.allow_unisolated=1 runs it anyway.\n",
				sdev->family->name);
			return -ENODEV;
		}
		drm_warn(&sdev->base,
			 "%s has one memory context: clients are not isolated from the firmware or from each other (allow_unisolated=1)\n",
			 sdev->family->name);
	}

	sdev->core = pvrsgx_core_lookup(sdev->family, sdev->core_id, sdev->core_rev);
	if (!sdev->core) {
		drm_err(&sdev->base,
			"%s core id 0x%08x revision 0x%08x is not one this driver knows; not touching it. Please report these two values.\n",
			sdev->family->name, sdev->core_id, sdev->core_rev);
		return -ENODEV;
	}
	if (sdev->part)
		drm_info(&sdev->base, "SGX core id 0x%08x revision 0x%08x: %s (%s, %u MHz)\n",
			 sdev->core_id, sdev->core_rev, sdev->part->name, sdev->core->name,
			 pvrsgx_clock_hz(sdev) / 1000000);
	else
		drm_info(&sdev->base, "SGX core id 0x%08x revision 0x%08x: %s\n",
			 sdev->core_id, sdev->core_rev, sdev->core->name);
	return 0;
}

/*
 * On a single-context core the microkernel runs on the job's directory, so
 * every VM maps the firmware heaps. They get their page tables now, so the
 * directory entries every VM copies never change.
 */
static int share_fw_heaps_init(struct pvrsgx_device *sdev)
{
	const struct pvrsgx_heap_layout *h = pvrsgx_heaps(sdev);
	const struct pvrsgx_va_range *r[] = { &h->kernel_code, &h->kernel_data, &h->sync };
	int err = 0;

	if (!pvrsgx_core_single_context(sdev->family))
		return 0;
	for (unsigned int i = 0; i < ARRAY_SIZE(r) && !err; i++)
		err = pvrsgx_mmu_prealloc(sdev->kernel_mmu, r[i]->base, r[i]->end);
	return err;
}

/* Point a VM's directory at the firmware heaps' page tables, on a single-context core. */
void pvrsgx_share_fw_heaps(struct pvrsgx_device *sdev, struct pvrsgx_mmu *mmu)
{
	const struct pvrsgx_heap_layout *h = pvrsgx_heaps(sdev);

	if (!pvrsgx_core_single_context(sdev->family))
		return;
	pvrsgx_mmu_share(mmu, sdev->kernel_mmu, h->kernel_code.base, h->kernel_code.end);
	pvrsgx_mmu_share(mmu, sdev->kernel_mmu, h->kernel_data.base, h->kernel_data.end);
	pvrsgx_mmu_share(mmu, sdev->kernel_mmu, h->sync.base, h->sync.end);
}

#if IS_ENABLED(CONFIG_DRM_POWERVR_SGX_GMA500)
/* Behind gma500 the hard handler runs from gma500's; its thread is a work item. */
static irqreturn_t pvrsgx_gma_irq(void *data)
{
	struct pvrsgx_device *sdev = data;
	irqreturn_t ret = pvrsgx_irq(sdev->irq, sdev);

	if (ret == IRQ_WAKE_THREAD) {
		/* Reclaim-safe: it signals fences. */
		queue_work(sdev->wq, &sdev->irq_work);
		return IRQ_HANDLED;
	}
	return ret;
}

static void pvrsgx_gma_irq_work(struct work_struct *work)
{
	struct pvrsgx_device *sdev = container_of(work, struct pvrsgx_device, irq_work);

	pvrsgx_irq_thread(sdev->irq, sdev);
}
#endif

/* No interrupt handler still running once this returns, bottom half included. */
void pvrsgx_irq_sync(struct pvrsgx_device *sdev)
{
	synchronize_irq(sdev->irq);
#if IS_ENABLED(CONFIG_DRM_POWERVR_SGX_GMA500)
	if (sdev->gma_sgx)
		flush_work(&sdev->irq_work);
#endif
}

static int irq_setup(struct pvrsgx_device *sdev)
{
	int err;

#if IS_ENABLED(CONFIG_DRM_POWERVR_SGX_GMA500)
	if (sdev->gma_sgx) {
		INIT_WORK(&sdev->irq_work, pvrsgx_gma_irq_work);
		return sdev->gma_sgx->set_irq_handler(sdev->gma_sgx, pvrsgx_gma_irq, sdev);
	}
#endif
	err = request_threaded_irq(sdev->irq, pvrsgx_irq, pvrsgx_irq_thread, IRQF_SHARED,
				   "powervr_sgx", sdev);
	/* Only with the handler in place. */
	if (!err && sdev->vdc)
		vdc_irq_enable(sdev, true);
	return err;
}

static void irq_teardown(struct pvrsgx_device *sdev)
{
#if IS_ENABLED(CONFIG_DRM_POWERVR_SGX_GMA500)
	if (sdev->gma_sgx) {
		sdev->gma_sgx->set_irq_handler(sdev->gma_sgx, NULL, NULL);
		cancel_work_sync(&sdev->irq_work);
		return;
	}
#endif
	if (sdev->vdc)
		vdc_irq_enable(sdev, false);
	free_irq(sdev->irq, sdev);
}

/*
 * The software state, at the DRM device's release: after unbind, and after the
 * last file is closed, so nothing a file can reach goes before the file does.
 */
static void pvrsgx_device_release(struct drm_device *drm, void *arg)
{
	struct pvrsgx_device *sdev = arg;

	/* Unbind dropped it already; a device that never bound may still hold one. */
	pvrsgx_render_dbg_fini(sdev);
	pvrsgx_job_fini(sdev);
	pvrsgx_ccb_inval_reap(sdev, true);
	pvrsgx_pb_put(sdev->pb);
	mutex_destroy(&sdev->pb_lock);
	pvrsgx_kobj_fini(sdev);
	pvrsgx_fw_fini(sdev);
	__free_page(sdev->reset_page);
	/* The reset directory still names the scratch page's tables, never the page. */
	pvrsgx_mmu_destroy(sdev->reset_mmu);
	pvrsgx_mmu_destroy(sdev->idle_mmu);
	pvrsgx_mmu_destroy(sdev->kernel_mmu);
	pvrsgx_kmem_pool_fini(sdev);
	pvrsgx_live_put();
}

int pvrsgx_device_init(struct pvrsgx_device *sdev)
{
	int err;

	mutex_init(&sdev->ccb_lock);
	mutex_init(&sdev->done_lock);
#if IS_ENABLED(CONFIG_DEBUG_FS)
	spin_lock_init(&sdev->dbg_render.lock);
#endif
	spin_lock_init(&sdev->ccb_spin);
	spin_lock_init(&sdev->inval_lock);
	INIT_LIST_HEAD(&sdev->inval_waits);
	err = pvrsgx_kmem_pool_init(sdev);
	if (err)
		return err;

	sdev->kernel_mmu = pvrsgx_mmu_create(sdev);
	sdev->idle_mmu = pvrsgx_mmu_create(sdev);
	sdev->reset_mmu = pvrsgx_mmu_create(sdev);
	sdev->reset_page = alloc_page(GFP_KERNEL | __GFP_ZERO | __GFP_DMA32);
	if (IS_ERR(sdev->kernel_mmu) || IS_ERR(sdev->idle_mmu) ||
	    IS_ERR(sdev->reset_mmu) || !sdev->reset_page) {
		err = -ENOMEM;
		goto err_mmu;
	}
	/* A reset, in the fence-signalling path, then maps nothing. */
	err = pvrsgx_mmu_fill(sdev->reset_mmu, sdev->reset_page, 0);
	if (err)
		goto err_mmu;

	err = identify(sdev);
	if (err)
		goto err_mmu;
	err = share_fw_heaps_init(sdev);
	if (err)
		goto err_mmu;

	pvrsgx_kobj_init(sdev);
	mutex_init(&sdev->pb_lock);
	err = pvrsgx_fw_init(sdev);
	if (err)
		goto err_fw;

	err = pvrsgx_job_init(sdev);
	if (err)
		goto err_fw;

	/* From here the release frees the software state, on success or failure. */
	pvrsgx_live_get();
	err = drmm_add_action_or_reset(&sdev->base, pvrsgx_device_release, sdev);
	if (err)
		return err;

	err = irq_setup(sdev);
	if (err)
		return err;

	err = pvrsgx_fw_start(sdev);
#if IS_ENABLED(CONFIG_DRM_POWERVR_SGX_SGX535)
	if (!err && sdev->family->core == 535 && pvrsgx_bringup_gate >= 4)
		err = bringup_fw(sdev);
#endif
	if (err) {
		pvrsgx_fw_stop(sdev);
		irq_teardown(sdev);
	}
	return err;

err_fw:
	pvrsgx_fw_fini(sdev);
	pvrsgx_kobj_fini(sdev);
err_mmu:
	if (sdev->reset_page)
		__free_page(sdev->reset_page);
	pvrsgx_mmu_destroy(sdev->reset_mmu);
	pvrsgx_mmu_destroy(sdev->idle_mmu);
	pvrsgx_mmu_destroy(sdev->kernel_mmu);
	pvrsgx_kmem_pool_fini(sdev);
	return err;
}

/*
 * The hardware, at unbind or when registration fails: no job reaches the GPU
 * again, the firmware stops, the interrupt goes. Open files keep working
 * against the software state until they close.
 */
void pvrsgx_device_unplug(struct pvrsgx_device *sdev)
{
	pvrsgx_job_unplug(sdev);
	irq_teardown(sdev);
}
