// SPDX-License-Identifier: GPL-2.0-only
/*
 * msvdx — the MSVDX (VXD) video decoder of Intel Clover Trail (Atom Z2760),
 * as a DRM render node for the psb_video VA-API driver.
 *
 * The decoder sits in the graphics PCI function 00:02.0 (BAR0 + 0x90000,
 * 16 KB), which powervr_sgx drives; this module only maps the decoder's own
 * window. What it does, all measured on an HP ElitePad 900:
 *
 *  - firmware: the SCU loads it. A signed image (Intel CSS header) is handed
 *    over once per boot by IPC command 0xDF (physically contiguous copy);
 *    afterwards 0xDE restarts the copy the SCU kept. The firmware writes
 *    0xA5A5A5A5 to COMMS_SIGNATURE when it runs.
 *  - MMU: two-level, 1024 x 1024 x 4 KB, PTE = pfn << 12 | 1. The directory
 *    goes in the four bank registers; a message's mmu_ptd field alone is not
 *    enough. Every client gets its own directory; the kernel range below
 *    16 MB (RENDEC buffers) is shared by all of them.
 *  - queues: host->MTX and MTX->host rings in the comms RAM, described by the
 *    firmware in 0x2FF0/0x2FE4.
 *  - interrupt: the MTX raises MTX_IRQ (0x4000) in INTERRUPT_STATUS, enabled in
 *    HOST_INTERRUPT_ENABLE; it reaches the CPU through the display's interrupt
 *    latch (bit 19; the SGX's is 18) on the graphics function's single MSI,
 *    which powervr_sgx also requests, shared. The source is cleared before the
 *    latch. A slow poll stays as a safety net and counts what it rescues.
 */

#include <linux/delay.h>
#include <linux/dma-fence.h>
#include <linux/dma-mapping.h>
#include <linux/dma-resv.h>
#include <linux/firmware.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/kthread.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/slab.h>
#include <linux/wait.h>
#include <asm/cacheflush.h>

#include <drm/drm_cache.h>
#include <drm/drm_drv.h>
#include <drm/drm_file.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_shmem_helper.h>
#include <drm/drm_ioctl.h>
#include <drm/drm_mm.h>
#include <drm/drm_prime.h>
#include <drm/drm_print.h>

#include "msvdx_drm.h"

#define DRIVER_NAME	"msvdx"
#define DRIVER_DESC	"Clover Trail MSVDX video decoder"

#define GFX_PCI_DEVICE	0x08cf		/* Atom Z2760 graphics */
#define MSVDX_OFF	0x90000
#define MSVDX_LEN	0x4000
#define SCU_IPC_BASE	0xFF11C000
#define SCU_IPC_LEN	0x1000
#define VDC_OFF		0x2000		/* display interrupt registers (gma500 psb_drv.h) */
#define VDC_LEN		0x100
#define VDC_INT_ENABLE	0xA0
#define VDC_INT_IDENTITY 0xA4
#define VDC_INT_MASK	0xA8
#define VDC_IRQ_MSVDX	BIT(19)

/* registers of the decoder window */
#define R_MTX_KICK		0x0080
#define R_MTX_SOFT_RESET	0x0200
#define R_MTX_TIMERDIV		0x0208
#define R_CONTROL		0x0600
#define R_INT_STATUS		0x0608
#define R_INT_CLEAR		0x060C
#define R_HOST_INT_ENAB		0x0610
#define R_MAN_CLK_ENABLE	0x0620
#define R_CORE_ID		0x0630
#define R_CORE_REV		0x0640
#define R_MMU_CONTROL0		0x0680
#define R_MMU_CONTROL1		0x0688
#define R_MMU_STATUS		0x068C
#define R_MMU_CONTROL2		0x0690
#define R_MMU_DIR_BASE0		0x0694
#define R_MMU_DIR_BASE1		0x06A4
#define R_MMU_DIR_BASE2		0x06B4
#define R_MMU_DIR_BASE3		0x06C4
#define R_MMU_MEM_REQ		0x06D0		/* bits 7:0: reads in flight */
#define R_COMMS_BASE		0x2000
#define R_FW_STATUS		0x2FD0
#define R_FW_ID			0x2FD4
#define R_COMMS_SIGNATURE	0x2FE0
#define R_TO_HOST_INFO		0x2FE4
#define R_TO_HOST_RD		0x2FE8
#define R_TO_HOST_WR		0x2FEC
#define R_TO_MTX_INFO		0x2FF0
#define R_TO_MTX_RD		0x2FF4
#define R_COMMS_FLAGS		0x2FF8
#define R_TO_MTX_WR		0x2FFC

#define CORE_ID_CTP		0x03038fff
#define FW_SIGNATURE		0xA5A5A5A5
#define MMU_PAUSE		0x2
#define MMU_FLUSH		0x4
#define MMU_INVALIDATE		0x8
#define FW_INVALIDATE_MMU	0x10
#define INT_MTX_IRQ		0x4000
#define INT_MMU_FAULT		0x0f00
#define MMU_STATUS_NO_PAGE	0x1

#define MSG_INIT		0x80
#define MSG_COMPLETED		0xC0
#define MSG_COMPLETED_BATCH	0xC1
#define MSG_FAILED		0xC5
#define MSG_HW_PANIC		0xC7

/* device address space */
#define KVA_RENDEC		0x00400000u	/* kernel range: PDEs 0-3, shared */
#define KVA_PDES		4
#define UVA_START		0x01000000u
#define UVA_END			0xF0000000u
#define PTE_VALID		0x1

#define JOB_TIMEOUT		(3 * HZ)
#define MAX_MSG_BYTES		4096
#define MAX_BOS			256

static char *fw_path = "msvdx/ved_ctp_signed.bin";
module_param(fw_path, charp, 0444);
MODULE_PARM_DESC(fw_path, "signed decoder firmware (Intel CSS image), for the SCU's first load");

static bool use_irq = true;
module_param(use_irq, bool, 0444);
MODULE_PARM_DESC(use_irq, "take the decoder's interrupt (else poll every 0.3-0.5 ms)");

static unsigned int rendec0_pages = 0x400, rendec1_pages = 0x100;
module_param(rendec0_pages, uint, 0444);
module_param(rendec1_pages, uint, 0444);

struct msvdx_mmu {
	struct page *pd_page;
	u32 *pd;
	struct page *pt_page[1024];
	u32 *pt[1024];
};

struct msvdx_dev;

struct msvdx_ctx {
	struct kref ref;
	struct msvdx_dev *mdev;
	struct msvdx_mmu mmu;
	struct mutex lock;		/* mm and page tables */
	struct drm_mm mm;
	bool mmu_dirty;			/* tables changed since the last decode */
};

struct msvdx_bo {
	struct drm_gem_shmem_object base;
	struct msvdx_ctx *ctx;
	struct drm_mm_node node;
	atomic_t failed;		/* a job using it failed; BO_WAIT reports it once */
};

struct msvdx_job {
	struct dma_fence base;
	struct list_head node;
	u16 fw_first, fw_last;
	unsigned long started;		/* when it was queued, or the job before it ended */
	struct msvdx_ctx *ctx;
	struct drm_gem_object **bos;
	unsigned int nbos;
};

struct msvdx_dev {
	struct drm_device drm;
	struct pci_dev *gfx;
	void __iomem *regs;
	void __iomem *ipc;
	void __iomem *vdc;
	int irq;			/* 0 when polling */
	spinlock_t vdc_lock;
	atomic_t kick;			/* the interrupt saw MTX_IRQ */
	atomic_t irqs, rescues, irq_late;

	struct msvdx_mmu kmmu;		/* kernel range only */
	struct page *sink[3];		/* directory, table and page; see mmu_sink() */
	struct page **rendec;
	unsigned int rendec_n;
	u32 init_msg[4];

	struct mutex hw_lock;		/* host->MTX queue, PD switch, restart */
	struct msvdx_ctx *cur;		/* context whose PD is loaded (holds a ref) */
	bool fw_dead;
	int fw_error;			/* why, for the jobs that were queued */
	u16 fw_seq;
	u64 seqno;
	u64 fence_ctx;
	unsigned int resets;

	spinlock_t job_lock;		/* inflight, fences */
	struct list_head inflight;
	wait_queue_head_t idle_wq;
	struct task_struct *poller;
	wait_queue_head_t poll_wq;
};

#define to_mdev(d) container_of(d, struct msvdx_dev, drm)
#define to_bo(o) container_of(to_drm_gem_shmem_obj(o), struct msvdx_bo, base)

static inline u32 rd(struct msvdx_dev *m, u32 off) { return readl(m->regs + off); }
static inline void wr(struct msvdx_dev *m, u32 off, u32 v) { writel(v, m->regs + off); }

/* ------------------------------------------------------------------ MMU */

static void flush_range(void *p, size_t n)
{
	clflush_cache_range(p, n);
}

static int mmu_init(struct msvdx_mmu *mmu)
{
	memset(mmu, 0, sizeof(*mmu));
	mmu->pd_page = alloc_page(GFP_KERNEL | __GFP_ZERO);
	if (!mmu->pd_page)
		return -ENOMEM;
	mmu->pd = page_address(mmu->pd_page);
	flush_range(mmu->pd, PAGE_SIZE);
	return 0;
}

/* Free the tables this directory owns (not the kernel range it borrows). */
static void mmu_fini(struct msvdx_mmu *mmu, unsigned int first_owned)
{
	for (unsigned int i = first_owned; i < 1024; i++)
		if (mmu->pt_page[i])
			__free_page(mmu->pt_page[i]);
	if (mmu->pd_page)
		__free_page(mmu->pd_page);
	memset(mmu, 0, sizeof(*mmu));
}

static inline u32 mmu_pd_phys(struct msvdx_mmu *mmu)
{
	return (u32)page_to_phys(mmu->pd_page);
}

static int mmu_ensure_pt(struct msvdx_mmu *mmu, unsigned int pdi)
{
	if (mmu->pt[pdi])
		return 0;
	mmu->pt_page[pdi] = alloc_page(GFP_KERNEL | __GFP_ZERO);
	if (!mmu->pt_page[pdi])
		return -ENOMEM;
	mmu->pt[pdi] = page_address(mmu->pt_page[pdi]);
	flush_range(mmu->pt[pdi], PAGE_SIZE);
	mmu->pd[pdi] = (u32)page_to_phys(mmu->pt_page[pdi]) | PTE_VALID;
	flush_range(&mmu->pd[pdi], 4);
	return 0;
}

static void mmu_set(struct msvdx_mmu *mmu, u32 va, u32 pte)
{
	u32 *e = &mmu->pt[va >> 22][(va >> 12) & 0x3ff];

	*e = pte;
	flush_range(e, 4);
}

/* -------------------------------------------------------------- firmware */

static int scu_cmd(struct msvdx_dev *m, u32 cmd, u32 sptr, u32 wbuf)
{
	u32 s;
	int i;

	for (i = 0; i < 10000 && (readl(m->ipc + 0x04) & 1); i++)
		usleep_range(10, 20);
	if (readl(m->ipc + 0x04) & 1)
		return -EBUSY;
	writel(wbuf, m->ipc + 0x80);
	writel(sptr, m->ipc + 0x08);
	writel(0, m->ipc + 0x0C);
	writel(cmd, m->ipc + 0x00);
	for (i = 0; i < 100000 && (readl(m->ipc + 0x04) & 1); i++)
		usleep_range(10, 20);
	s = readl(m->ipc + 0x04);
	if (s & 1)
		return -ETIMEDOUT;
	return (s & 2) ? (int)((s >> 16) & 0xff) : 0;
}

/*
 * After a page fault the access that missed stays pending, and the core can't
 * go idle for its reset. Give it a directory where every address leads to one
 * spare page, so that it ends there.
 */
static void mmu_sink(struct msvdx_dev *m)
{
	u32 pd = (u32)page_to_phys(m->sink[0]);

	wr(m, R_MMU_DIR_BASE0, pd);
	wr(m, R_MMU_DIR_BASE1, pd);
	wr(m, R_MMU_DIR_BASE2, pd);
	wr(m, R_MMU_DIR_BASE3, pd);
	wr(m, R_MMU_CONTROL0, MMU_PAUSE | MMU_FLUSH);
	wr(m, R_INT_CLEAR, INT_MMU_FAULT);
}

static int mmu_sink_init(struct msvdx_dev *m)
{
	for (int i = 2; i >= 0; i--) {
		u32 *e;

		m->sink[i] = alloc_page(GFP_KERNEL | __GFP_ZERO);
		if (!m->sink[i])
			return -ENOMEM;
		e = page_address(m->sink[i]);
		for (int k = 0; i < 2 && k < 1024; k++)
			e[k] = (u32)page_to_phys(m->sink[i + 1]) | PTE_VALID;
		flush_range(e, PAGE_SIZE);
	}
	return 0;
}

static void mmu_sink_fini(struct msvdx_dev *m)
{
	for (int i = 0; i < 3; i++)
		if (m->sink[i])
			__free_page(m->sink[i]);
}

/* One read of zero is not enough: more reads may start right after it. */
static int wait_mem_idle(struct msvdx_dev *m)
{
	for (int i = 0, idle = 0; i < 10000; i++) {
		idle = (rd(m, R_MMU_MEM_REQ) & 0xff) ? 0 : idle + 1;
		if (idle == 10)
			return 0;
		usleep_range(10, 20);
	}
	return -ETIMEDOUT;
}

static int core_reset_and_prep(struct msvdx_dev *m)
{
	int i, err;

	wr(m, R_MAN_CLK_ENABLE, 1); rd(m, R_MAN_CLK_ENABLE);
	wr(m, R_MAN_CLK_ENABLE, 0x7f); rd(m, R_MAN_CLK_ENABLE);
	/* no memory traffic while the core resets */
	wr(m, R_MMU_CONTROL0, MMU_PAUSE); rd(m, R_MMU_CONTROL0);
	if ((rd(m, R_INT_STATUS) & INT_MMU_FAULT) && (rd(m, R_MMU_STATUS) & MMU_STATUS_NO_PAGE))
		mmu_sink(m);
	err = wait_mem_idle(m);
	wr(m, R_CONTROL, 0xfffffeff); rd(m, R_CONTROL);
	wr(m, R_CONTROL, 0);
	if (wait_mem_idle(m))
		err = -ETIMEDOUT;
	wr(m, R_CONTROL, 0x100);
	for (i = 0; i < 10000 && (rd(m, R_CONTROL) & 0x100); i++)
		usleep_range(100, 150);
	if (rd(m, R_CONTROL) & 0x100)
		err = -ETIMEDOUT;
	wr(m, R_MMU_CONTROL0, 0);
	wr(m, R_HOST_INT_ENAB, 0);		/* until the firmware runs again */
	wr(m, R_INT_CLEAR, 0xffffffff);
	wr(m, R_MAN_CLK_ENABLE, 1); rd(m, R_MAN_CLK_ENABLE);
	wr(m, R_MAN_CLK_ENABLE, 0x7f); rd(m, R_MAN_CLK_ENABLE);
	wr(m, R_INT_CLEAR, 0x4000);
	wr(m, R_MTX_SOFT_RESET, 1);
	wr(m, R_COMMS_SIGNATURE, 0);
	wr(m, 0x2FDC, 0); wr(m, R_FW_ID, 0); wr(m, 0x2FD8, 0);
	wr(m, R_TO_HOST_RD, 0); wr(m, R_TO_HOST_WR, 0);
	wr(m, R_TO_MTX_RD, 0); wr(m, R_TO_MTX_WR, 0);
	wr(m, R_COMMS_FLAGS, 0);
	wr(m, R_MTX_TIMERDIV, 199);
	return err;
}

static int wait_signature(struct msvdx_dev *m)
{
	for (int i = 0; i < 1000; i++) {
		if (rd(m, R_COMMS_SIGNATURE) == FW_SIGNATURE)
			return 0;
		usleep_range(1000, 1500);
	}
	return -ETIMEDOUT;
}

/* First load of the boot: the SCU copies a physically contiguous signed image. */
static int load_signed_fw(struct msvdx_dev *m)
{
	const struct firmware *fw;
	struct page *pages;
	unsigned int order;
	void *buf;
	int err;

	err = request_firmware(&fw, fw_path, m->drm.dev);
	if (err) {
		drm_err(&m->drm, "no firmware %s (%d)\n", fw_path, err);
		return err;
	}
	order = get_order(fw->size);
	pages = alloc_pages(GFP_KERNEL, order);
	if (!pages) {
		release_firmware(fw);
		return -ENOMEM;
	}
	buf = page_address(pages);
	memcpy(buf, fw->data, fw->size);
	flush_range(buf, fw->size);
	err = scu_cmd(m, 0xDF, (u32)page_to_phys(pages), (u32)fw->size);
	drm_info(&m->drm, "SCU load (0xDF) of %s, %zu bytes: %d\n", fw_path, fw->size, err);
	msleep(100);
	__free_pages(pages, order);
	release_firmware(fw);
	return err ? -EIO : 0;
}

static void load_pd(struct msvdx_dev *m, u32 pd)
{
	wr(m, R_MMU_CONTROL1, 0);
	wr(m, R_MMU_DIR_BASE0, pd);
	wr(m, R_MMU_DIR_BASE1, pd);
	wr(m, R_MMU_DIR_BASE2, pd);
	wr(m, R_MMU_DIR_BASE3, pd);
	wr(m, R_MMU_CONTROL2, 0);
	wr(m, R_MMU_CONTROL0, MMU_INVALIDATE);
	usleep_range(1000, 1500);
	wr(m, R_MMU_CONTROL0, 0);
}

static int queue_write(struct msvdx_dev *m, const u32 *w, u32 nwords)
{
	u32 info = rd(m, R_TO_MTX_INFO), off = info >> 16, sz = info & 0xffff;
	unsigned long end = jiffies + HZ;

	if (!sz || nwords >= sz)
		return -EINVAL;
	while (time_before(jiffies, end)) {
		u32 r = rd(m, R_TO_MTX_RD), wp = rd(m, R_TO_MTX_WR);
		u32 free_words = (r > wp) ? r - wp - 1 : sz - wp + r - 1;
		u32 tail = sz - wp;

		if (nwords > tail) {
			/* does not fit before the end: a padding message (id 0) up to it */
			if (free_words < tail + nwords) {
				usleep_range(500, 1000);
				continue;
			}
			wr(m, R_COMMS_BASE + off + wp * 4, (tail * 4) & 0xff);
			wr(m, R_TO_MTX_WR, 0);
			continue;
		}
		if (free_words < nwords) {
			usleep_range(500, 1000);
			continue;
		}
		for (u32 i = 0; i < nwords; i++) {
			wr(m, R_COMMS_BASE + off + wp * 4, w[i]);
			wp = (wp + 1 == sz) ? 0 : wp + 1;
		}
		wr(m, R_TO_MTX_WR, wp);
		wr(m, R_MTX_KICK, 1);
		return 0;
	}
	return -ETIMEDOUT;
}

/* Reset, start the firmware (0xDE, or 0xDF the first time), load a PD and INIT. */
static int fw_start(struct msvdx_dev *m)
{
	int err;

	core_reset_and_prep(m);
	err = scu_cmd(m, 0xDE, 0, 0);
	if (err || wait_signature(m)) {
		core_reset_and_prep(m);
		err = load_signed_fw(m);
		if (err)
			return err;
		if (wait_signature(m)) {
			drm_err(&m->drm, "firmware did not sign in (FW_STATUS=%u)\n",
				rd(m, R_FW_STATUS));
			return -EIO;
		}
	}
	load_pd(m, m->cur ? mmu_pd_phys(&m->cur->mmu) : mmu_pd_phys(&m->kmmu));
	if (m->cur)
		m->cur->mmu_dirty = true;
	err = queue_write(m, m->init_msg, 4);
	if (err)
		return err;
	for (int i = 0; i < 100 && rd(m, R_TO_MTX_RD) != rd(m, R_TO_MTX_WR); i++)
		usleep_range(1000, 1500);
	msleep(20);			/* INIT and the first DECODE can't share a kick */
	if (m->irq)
		wr(m, R_HOST_INT_ENAB, INT_MTX_IRQ);
	m->fw_dead = false;
	return 0;
}

/*
 * Reset the core and the MTX and take the clients' memory out of their reach:
 * the kernel's own directory only maps RENDEC. fw_start() brings it back.
 * Caller holds hw_lock.
 */
static void fw_halt(struct msvdx_dev *m)
{
	if (core_reset_and_prep(m))
		drm_err(&m->drm, "the core did not go idle for its reset\n");
	load_pd(m, mmu_pd_phys(&m->kmmu));
}

static void fw_stop(struct msvdx_dev *m)
{
	fw_halt(m);
	load_pd(m, 0);
}

/* ------------------------------------------------------------------ jobs */

static const char *job_driver_name(struct dma_fence *f) { return DRIVER_NAME; }
static const char *job_timeline_name(struct dma_fence *f) { return "msvdx-vxd"; }

static void job_release(struct dma_fence *f)
{
	struct msvdx_job *job = container_of(f, struct msvdx_job, base);

	kvfree(job->bos);
	dma_fence_free(f);
}

static const struct dma_fence_ops job_fence_ops = {
	.get_driver_name = job_driver_name,
	.get_timeline_name = job_timeline_name,
	.release = job_release,
};

static void ctx_put(struct msvdx_ctx *ctx);

/* Drop what a finished job held; process context. */
static void job_cleanup(struct msvdx_job *job)
{
	for (unsigned int i = 0; i < job->nbos; i++)
		drm_gem_object_put(job->bos[i]);
	job->nbos = 0;
	ctx_put(job->ctx);
	dma_fence_put(&job->base);
}

/* fw fence a is at or past b (16-bit, wrapping) */
static inline bool fw_after(u16 a, u16 b)
{
	s16 diff = a - b;

	return diff >= 0;
}

/*
 * Fail a job, but keep that in its BOs: a later submit can replace the fence
 * before anyone looks at it. Caller holds job_lock.
 */
static void job_fail_locked(struct msvdx_job *job, int error)
{
	for (unsigned int i = 0; i < job->nbos; i++)
		atomic_set(&to_bo(job->bos[i])->failed, 1);
	dma_fence_set_error(&job->base, error);
}

/* Signal the jobs a firmware message closes; caller holds job_lock. */
static void complete_locked(struct msvdx_dev *m, u16 fence, int error, struct list_head *done)
{
	struct msvdx_job *job, *tmp;
	bool ended = false;

	list_for_each_entry_safe(job, tmp, &m->inflight, node) {
		bool in_job = fw_after(fence, job->fw_first) && fw_after(job->fw_last, fence);

		if (!fw_after(fence, job->fw_first))
			break;
		if (error && in_job)
			job_fail_locked(job, error);
		if (fw_after(fence, job->fw_last) || (error && in_job)) {
			ended = true;
			dma_fence_signal_locked(&job->base);
			list_move_tail(&job->node, done);
		}
	}
	/* the next one's turn */
	job = list_first_entry_or_null(&m->inflight, struct msvdx_job, node);
	if (ended && job)
		job->started = jiffies;
}

/*
 * Halt the decoder, then fail every queued job. The jobs go to the caller,
 * which drops them with cleanup_jobs() once it holds no lock: that can free
 * BOs. Caller holds hw_lock.
 */
static void halt_and_fail(struct msvdx_dev *m, int error, struct list_head *failed)
{
	struct msvdx_job *job;
	unsigned long flags;

	fw_halt(m);
	spin_lock_irqsave(&m->job_lock, flags);
	list_for_each_entry(job, &m->inflight, node) {
		job_fail_locked(job, error);
		dma_fence_signal_locked(&job->base);
	}
	list_splice_tail_init(&m->inflight, failed);
	wake_up_all(&m->idle_wq);
	spin_unlock_irqrestore(&m->job_lock, flags);
}

static void cleanup_jobs(struct list_head *jobs)
{
	struct msvdx_job *job, *tmp;

	list_for_each_entry_safe(job, tmp, jobs, node) {
		list_del(&job->node);
		job_cleanup(job);
	}
}

/* Drain the MTX->host ring. Only the poller calls it. */
static unsigned int poll_once(struct msvdx_dev *m)
{
	unsigned int msgs = 0;
	u32 hi = rd(m, R_TO_HOST_INFO), hoff = hi >> 16, hsz = hi & 0xffff;
	struct msvdx_job *job;
	unsigned long flags;
	LIST_HEAD(done);
	bool dead;
	u32 r, w;

	spin_lock_irqsave(&m->job_lock, flags);
	if (hsz && !m->fw_dead) {
		r = rd(m, R_TO_HOST_RD);
		w = rd(m, R_TO_HOST_WR);
		while (r != w && r < hsz && !m->fw_dead) {
			u32 h = rd(m, R_COMMS_BASE + hoff + r * 4);
			u32 nw = ((h & 0xff) + 3) / 4, id = (h >> 8) & 0xff;
			u16 fence = h >> 16;
			u32 body[4] = { 0 };

			for (u32 k = 0; k < nw; k++) {
				if (k < 4)
					body[k] = rd(m, R_COMMS_BASE + hoff + r * 4);
				r = (r + 1 == hsz) ? 0 : r + 1;
			}
			if (!nw)
				r = (r + 1 == hsz) ? 0 : r + 1;
			msgs++;
			if (id == MSG_COMPLETED || id == MSG_COMPLETED_BATCH) {
				complete_locked(m, fence, 0, &done);
			} else if (id == MSG_FAILED || id == MSG_HW_PANIC) {
				dev_warn_ratelimited(m->drm.dev, "firmware %s, fence %04x, status %08x, mb %08x\n",
						     id == MSG_HW_PANIC ? "HW_PANIC" : "FAILED",
						     fence, body[2], body[3]);
				if (id == MSG_FAILED)
					complete_locked(m, fence, -EIO, &done);
				/* it stops answering: everything queued is lost */
				if (id == MSG_HW_PANIC) {
					m->fw_dead = true;
					m->fw_error = -EIO;
				}
			}
		}
		wr(m, R_TO_HOST_RD, r);
		if (rd(m, R_FW_STATUS) == 3) {
			wr(m, R_INT_CLEAR, 0x4000);
			wr(m, R_FW_STATUS, 4);
		}
	}
	/* a job the firmware never answered */
	job = list_first_entry_or_null(&m->inflight, struct msvdx_job, node);
	if (job && !m->fw_dead && time_after(jiffies, job->started + JOB_TIMEOUT)) {
		drm_err_ratelimited(&m->drm, "decode timed out (fence %04x); restarting the firmware\n",
				    job->fw_last);
		m->fw_dead = true;
		m->fw_error = -ETIMEDOUT;
	}
	dead = m->fw_dead && !list_empty(&m->inflight);
	if (dead || list_empty(&m->inflight))
		wake_up_all(&m->idle_wq);
	spin_unlock_irqrestore(&m->job_lock, flags);

	cleanup_jobs(&done);
	if (dead) {
		LIST_HEAD(failed);

		/* unless a submit got here first and restarted the firmware */
		mutex_lock(&m->hw_lock);
		if (m->fw_dead)
			halt_and_fail(m, m->fw_error, &failed);
		mutex_unlock(&m->hw_lock);
		cleanup_jobs(&failed);
	}
	return msgs;
}

static bool inflight_empty(struct msvdx_dev *m)
{
	unsigned long flags;
	bool e;

	spin_lock_irqsave(&m->job_lock, flags);
	e = list_empty(&m->inflight);
	spin_unlock_irqrestore(&m->job_lock, flags);
	return e;
}

static int poller_main(void *arg)
{
	struct msvdx_dev *m = arg;

	while (!kthread_should_stop()) {
		wait_event_interruptible(m->poll_wq,
					 !inflight_empty(m) || kthread_should_stop());
		if (kthread_should_stop())
			break;
		if (!m->irq) {
			poll_once(m);
			usleep_range(300, 500);
			continue;
		}
		/* the interrupt wakes us; the timeout is the safety net */
		wait_event_interruptible_timeout(m->poll_wq,
						 atomic_read(&m->kick) || kthread_should_stop(),
						 msecs_to_jiffies(10));
		if (!atomic_xchg(&m->kick, 0)) {
			if (poll_once(m))
				atomic_inc(&m->rescues);
		} else {
			poll_once(m);
		}
	}
	return 0;
}

static irqreturn_t msvdx_irq(int irq, void *arg)
{
	struct msvdx_dev *m = arg;
	unsigned int events = 0;

	for (;;) {
		u32 st = rd(m, R_INT_STATUS);
		u32 id = readl(m->vdc + VDC_INT_IDENTITY);

		if (!(st & INT_MTX_IRQ) && !(id & VDC_IRQ_MSVDX))
			break;
		/* the source first, then the display's latch */
		if (st & INT_MTX_IRQ)
			wr(m, R_INT_CLEAR, INT_MTX_IRQ);
		writel(VDC_IRQ_MSVDX, m->vdc + VDC_INT_IDENTITY);
		readl(m->vdc + VDC_INT_IDENTITY);
		/*
		 * An event between the two clears found the latch still set and
		 * sent no MSI of its own: look again, a few times at most.
		 */
		if (++events == 4)
			break;
	}
	if (!events)
		return IRQ_NONE;
	if (events > 1)
		atomic_inc(&m->irq_late);
	atomic_inc(&m->irqs);
	atomic_set(&m->kick, 1);
	wake_up(&m->poll_wq);
	return IRQ_HANDLED;
}

/* Let bit 19 through the display's mask and enable, or stop it. */
static void vdc_irq_enable(struct msvdx_dev *m, bool on)
{
	unsigned long flags;
	u32 mask, enable;

	spin_lock_irqsave(&m->vdc_lock, flags);
	mask = readl(m->vdc + VDC_INT_MASK);
	enable = readl(m->vdc + VDC_INT_ENABLE);
	if (on) {
		writel(VDC_IRQ_MSVDX, m->vdc + VDC_INT_IDENTITY);
		writel(mask & ~VDC_IRQ_MSVDX, m->vdc + VDC_INT_MASK);
		writel(enable | VDC_IRQ_MSVDX, m->vdc + VDC_INT_ENABLE);
	} else {
		writel(enable & ~VDC_IRQ_MSVDX, m->vdc + VDC_INT_ENABLE);
		writel(mask | VDC_IRQ_MSVDX, m->vdc + VDC_INT_MASK);
		writel(VDC_IRQ_MSVDX, m->vdc + VDC_INT_IDENTITY);
	}
	spin_unlock_irqrestore(&m->vdc_lock, flags);
}

static int irq_setup(struct msvdx_dev *m)
{
	int err;

	if (!use_irq || !m->gfx->irq)
		return 0;
	err = request_irq(m->gfx->irq, msvdx_irq, IRQF_SHARED, DRIVER_NAME, m);
	if (err) {
		drm_warn(&m->drm, "no shared interrupt %d (%d); polling\n", m->gfx->irq, err);
		return 0;
	}
	m->irq = m->gfx->irq;
	vdc_irq_enable(m, true);
	return 0;
}

static void irq_teardown(struct msvdx_dev *m)
{
	if (!m->irq)
		return;
	wr(m, R_HOST_INT_ENAB, 0);
	vdc_irq_enable(m, false);
	free_irq(m->irq, m);
	m->irq = 0;
}

/* ------------------------------------------------------------- contexts */

static struct msvdx_ctx *ctx_create(struct msvdx_dev *m)
{
	struct msvdx_ctx *ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);

	if (!ctx)
		return ERR_PTR(-ENOMEM);
	if (mmu_init(&ctx->mmu)) {
		kfree(ctx);
		return ERR_PTR(-ENOMEM);
	}
	/* the kernel range: the same page tables in every directory */
	for (unsigned int i = 0; i < KVA_PDES; i++) {
		ctx->mmu.pd[i] = m->kmmu.pd[i];
		ctx->mmu.pt[i] = m->kmmu.pt[i];
	}
	flush_range(ctx->mmu.pd, KVA_PDES * 4);
	kref_init(&ctx->ref);
	ctx->mdev = m;
	mutex_init(&ctx->lock);
	drm_mm_init(&ctx->mm, UVA_START, UVA_END - UVA_START);
	ctx->mmu_dirty = true;
	return ctx;
}

static void ctx_release(struct kref *ref)
{
	struct msvdx_ctx *ctx = container_of(ref, struct msvdx_ctx, ref);

	drm_mm_takedown(&ctx->mm);
	for (unsigned int i = 0; i < KVA_PDES; i++)
		ctx->mmu.pt[i] = NULL;
	mmu_fini(&ctx->mmu, KVA_PDES);
	mutex_destroy(&ctx->lock);
	kfree(ctx);
}

static void ctx_put(struct msvdx_ctx *ctx)
{
	if (ctx)
		kref_put(&ctx->ref, ctx_release);
}

/* ------------------------------------------------------------------ GEM */

static void msvdx_bo_free(struct drm_gem_object *obj)
{
	struct msvdx_bo *bo = to_bo(obj);
	struct msvdx_ctx *ctx = bo->ctx;

	if (ctx) {
		mutex_lock(&ctx->lock);
		if (drm_mm_node_allocated(&bo->node)) {
			for (u32 va = bo->node.start;
			     va < bo->node.start + obj->size; va += PAGE_SIZE)
				mmu_set(&ctx->mmu, va, 0);
			drm_mm_remove_node(&bo->node);
			ctx->mmu_dirty = true;
		}
		mutex_unlock(&ctx->lock);
		drm_gem_shmem_unpin(&bo->base);
		ctx_put(ctx);
	}
	drm_gem_shmem_free(&bo->base);
}

static const struct drm_gem_object_funcs msvdx_gem_funcs = {
	.free = msvdx_bo_free,
	.print_info = drm_gem_shmem_object_print_info,
	.pin = drm_gem_shmem_object_pin,
	.unpin = drm_gem_shmem_object_unpin,
	.get_sg_table = drm_gem_shmem_object_get_sg_table,
	.vmap = drm_gem_shmem_object_vmap,
	.vunmap = drm_gem_shmem_object_vunmap,
	.mmap = drm_gem_shmem_object_mmap,
	.vm_ops = &drm_gem_shmem_vm_ops,
};

static struct drm_gem_object *msvdx_create_object(struct drm_device *dev, size_t size)
{
	struct msvdx_bo *bo = kzalloc(sizeof(*bo), GFP_KERNEL);

	if (!bo)
		return ERR_PTR(-ENOMEM);
	bo->base.base.funcs = &msvdx_gem_funcs;
	return &bo->base.base;
}

/* Pin, clean the CPU cache over it and map it in the client's context. */
static int bo_map(struct msvdx_ctx *ctx, struct msvdx_bo *bo)
{
	struct sg_dma_page_iter it;
	struct sg_table *sgt;
	u32 va;
	int err;

	err = drm_gem_shmem_pin(&bo->base);
	if (err)
		return err;
	sgt = drm_gem_shmem_get_pages_sgt(&bo->base);
	if (IS_ERR(sgt)) {
		drm_gem_shmem_unpin(&bo->base);
		return PTR_ERR(sgt);
	}
	/*
	 * The pages were zeroed through the cache: nothing dirty may land on the
	 * decoder's output later.
	 */
	drm_clflush_sg(sgt);

	mutex_lock(&ctx->lock);
	/* one guard page after every object */
	err = drm_mm_insert_node_generic(&ctx->mm, &bo->node, bo->base.base.size + PAGE_SIZE,
					 PAGE_SIZE, 0, DRM_MM_INSERT_BEST);
	if (err)
		goto out;
	va = bo->node.start;
	for (unsigned int i = va >> 22; i <= (va + bo->base.base.size - 1) >> 22; i++) {
		err = mmu_ensure_pt(&ctx->mmu, i);
		if (err)
			goto out_remove;
	}
	for_each_sgtable_dma_page(sgt, &it, 0) {
		dma_addr_t a = sg_page_iter_dma_address(&it);

		if (upper_32_bits(a)) {
			err = -EFAULT;
			goto out_unmap;
		}
		mmu_set(&ctx->mmu, va, (u32)a | PTE_VALID);
		va += PAGE_SIZE;
	}
	ctx->mmu_dirty = true;
	kref_get(&ctx->ref);
	bo->ctx = ctx;
	mutex_unlock(&ctx->lock);
	return 0;

out_unmap:
	for (u32 v = bo->node.start; v < va; v += PAGE_SIZE)
		mmu_set(&ctx->mmu, v, 0);
out_remove:
	drm_mm_remove_node(&bo->node);
out:
	mutex_unlock(&ctx->lock);
	drm_gem_shmem_unpin(&bo->base);
	return err;
}

/* --------------------------------------------------------------- ioctls */

static int msvdx_ioctl_get_param(struct drm_device *dev, void *data, struct drm_file *file)
{
	struct msvdx_dev *m = to_mdev(dev);
	struct drm_msvdx_get_param *a = data;

	if (a->pad)
		return -EINVAL;
	switch (a->param) {
	case DRM_MSVDX_PARAM_FW_ID:
		a->value = rd(m, R_FW_ID);
		return 0;
	case DRM_MSVDX_PARAM_CORE_REV:
		a->value = rd(m, R_CORE_REV);
		return 0;
	case DRM_MSVDX_PARAM_VA_START:
		a->value = UVA_START;
		return 0;
	case DRM_MSVDX_PARAM_RESETS:
		a->value = m->resets;
		return 0;
	case DRM_MSVDX_PARAM_IRQS:
		a->value = atomic_read(&m->irqs);
		return 0;
	case DRM_MSVDX_PARAM_RESCUES:
		a->value = atomic_read(&m->rescues);
		return 0;
	case DRM_MSVDX_PARAM_IRQ_LATE:
		a->value = atomic_read(&m->irq_late);
		return 0;
	}
	return -EINVAL;
}

static int msvdx_ioctl_bo_create(struct drm_device *dev, void *data, struct drm_file *file)
{
	struct drm_msvdx_bo_create *a = data;
	struct msvdx_ctx *ctx = file->driver_priv;
	struct drm_gem_shmem_object *shmem;
	struct msvdx_bo *bo;
	int err;

	if (a->flags || !a->size || a->size > SZ_256M)
		return -EINVAL;
	shmem = drm_gem_shmem_create(dev, PAGE_ALIGN(a->size));
	if (IS_ERR(shmem))
		return PTR_ERR(shmem);
	bo = container_of(shmem, struct msvdx_bo, base);
	err = bo_map(ctx, bo);
	if (!err)
		err = drm_gem_handle_create(file, &shmem->base, &a->handle);
	if (!err)
		a->dev_addr = bo->node.start;
	drm_gem_object_put(&shmem->base);
	return err;
}

static int msvdx_ioctl_bo_mmap_offset(struct drm_device *dev, void *data, struct drm_file *file)
{
	struct drm_msvdx_bo_mmap_offset *a = data;
	struct drm_gem_object *obj;
	int err;

	if (a->pad)
		return -EINVAL;
	obj = drm_gem_object_lookup(file, a->handle);
	if (!obj)
		return -ENOENT;
	err = drm_gem_create_mmap_offset(obj);
	if (!err)
		a->offset = drm_vma_node_offset_addr(&obj->vma_node);
	drm_gem_object_put(obj);
	return err;
}

static bool is_decode_family(u32 id)
{
	return id >= 0x81 && id <= 0x85;
}

static int msvdx_ioctl_submit(struct drm_device *dev, void *data, struct drm_file *file)
{
	struct msvdx_dev *m = to_mdev(dev);
	struct msvdx_ctx *ctx = file->driver_priv;
	struct drm_msvdx_submit *a = data;
	struct ww_acquire_ctx ww;
	struct msvdx_job *job;
	unsigned long flags;
	u32 *msgs, pos;
	bool first = true;
	LIST_HEAD(failed);
	int err;

	if (a->flags || a->pad || !a->msg_size || a->msg_size > MAX_MSG_BYTES ||
	    (a->msg_size & 3) || a->bo_count > MAX_BOS)
		return -EINVAL;

	msgs = memdup_user(u64_to_user_ptr(a->msgs), a->msg_size);
	if (IS_ERR(msgs))
		return PTR_ERR(msgs);
	for (pos = 0; pos < a->msg_size;) {
		u32 size = msgs[pos / 4] & 0xff, id = (msgs[pos / 4] >> 8) & 0xff;

		if (size < 16 || (size & 3) || pos + size > a->msg_size || !is_decode_family(id)) {
			err = -EINVAL;
			goto out_msgs;
		}
		pos += size;
	}

	job = kzalloc(sizeof(*job), GFP_KERNEL);
	if (!job) {
		err = -ENOMEM;
		goto out_msgs;
	}
	if (a->bo_count) {
		err = drm_gem_objects_lookup(file, u64_to_user_ptr(a->bo_handles), a->bo_count,
					     &job->bos);
		if (err) {
			kfree(job);
			goto out_msgs;
		}
		job->nbos = a->bo_count;
	}
	kref_get(&ctx->ref);
	job->ctx = ctx;

	/* before hw_lock: signaling the fences of a dead decoder takes that lock */
	err = drm_gem_lock_reservations(job->bos, job->nbos, &ww);
	if (err)
		goto out_job;
	for (unsigned int i = 0; i < job->nbos; i++) {
		err = dma_resv_reserve_fences(job->bos[i]->resv, 1);
		if (err)
			goto out_resv;
	}

	mutex_lock(&m->hw_lock);
	/* another client's directory goes in once the decoder is idle, or halted */
	if (m->cur != ctx &&
	    !wait_event_timeout(m->idle_wq, READ_ONCE(m->fw_dead) || inflight_empty(m), 2 * HZ)) {
		err = -EBUSY;
		goto out_unlock;
	}
	if (m->fw_dead) {
		halt_and_fail(m, m->fw_error, &failed);
		m->resets++;
		dev_info_ratelimited(m->drm.dev, "restarting the decoder firmware\n");
		err = fw_start(m);
		if (err)
			goto out_unlock;
	}
	if (m->cur != ctx) {
		load_pd(m, mmu_pd_phys(&ctx->mmu));
		kref_get(&ctx->ref);
		ctx_put(m->cur);
		m->cur = ctx;
		ctx->mmu_dirty = true;
	}

	mutex_lock(&ctx->lock);
	for (pos = 0; pos < a->msg_size;) {
		u32 *w = msgs + pos / 4, size = w[0] & 0xff, id = (w[0] >> 8) & 0xff;
		u16 f = m->fw_seq++;

		if (m->fw_seq == 0xffff)
			m->fw_seq = 0x100;
		if (first)
			job->fw_first = f;
		job->fw_last = f;
		first = false;
		w[0] = (w[0] & 0xffff) | ((u32)f << 16);
		/* +0x0C: context:8 | mmu_ptd:24 */
		w[3] = (w[3] & 0xff) | (mmu_pd_phys(&ctx->mmu) & ~0xffu);
		if ((id == 0x81 || id == 0x84) && ctx->mmu_dirty)
			w[1] |= FW_INVALIDATE_MMU;
		pos += size;
	}
	if (ctx->mmu_dirty) {
		wr(m, R_MMU_CONTROL0, MMU_INVALIDATE);
		wr(m, R_MMU_CONTROL0, 0);
		ctx->mmu_dirty = false;
	}
	mutex_unlock(&ctx->lock);

	dma_fence_init(&job->base, &job_fence_ops, &m->job_lock, m->fence_ctx, ++m->seqno);
	/*
	 * Before the job is on the list: the poller may finish it from then on,
	 * and job_cleanup() drops the BOs and zeroes nbos.
	 */
	for (unsigned int i = 0; i < job->nbos; i++)
		dma_resv_add_fence(job->bos[i]->resv, &job->base, DMA_RESV_USAGE_WRITE);
	drm_gem_unlock_reservations(job->bos, job->nbos, &ww);

	job->started = jiffies;
	spin_lock_irqsave(&m->job_lock, flags);
	dma_fence_get(&job->base);		/* the inflight list's reference */
	list_add_tail(&job->node, &m->inflight);
	spin_unlock_irqrestore(&m->job_lock, flags);

	for (pos = 0; pos < a->msg_size && !err;) {
		u32 *w = msgs + pos / 4, size = w[0] & 0xff;

		err = queue_write(m, w, size / 4);
		pos += size;
	}
	if (err) {
		/* part of it may be queued: treat it as a hang */
		spin_lock_irqsave(&m->job_lock, flags);
		m->fw_dead = true;
		m->fw_error = err;
		spin_unlock_irqrestore(&m->job_lock, flags);
		drm_err(&m->drm, "message queue stuck (%d); the firmware will be restarted\n", err);
	}
	a->seqno = job->base.seqno;
	mutex_unlock(&m->hw_lock);
	wake_up(&m->poll_wq);
	cleanup_jobs(&failed);
	dma_fence_put(&job->base);		/* ours; the list keeps one until cleanup */
	kfree(msgs);
	return err;

out_unlock:
	mutex_unlock(&m->hw_lock);
out_resv:
	drm_gem_unlock_reservations(job->bos, job->nbos, &ww);
	cleanup_jobs(&failed);
out_job:
	for (unsigned int i = 0; i < job->nbos; i++)
		drm_gem_object_put(job->bos[i]);
	kvfree(job->bos);
	ctx_put(job->ctx);
	kfree(job);
out_msgs:
	kfree(msgs);
	return err;
}

static int msvdx_ioctl_bo_wait(struct drm_device *dev, void *data, struct drm_file *file)
{
	struct drm_msvdx_bo_wait *a = data;
	struct drm_gem_object *obj;
	unsigned long timeout;
	long ret;
	int err = 0;

	if (a->pad || a->timeout_ns < 0)
		return -EINVAL;
	obj = drm_gem_object_lookup(file, a->handle);
	if (!obj)
		return -ENOENT;
	timeout = nsecs_to_jiffies(a->timeout_ns);
	if (a->timeout_ns && !timeout)
		timeout = 1;
	if (!timeout)
		ret = dma_resv_test_signaled(obj->resv, DMA_RESV_USAGE_READ) ? 1 : 0;
	else
		ret = dma_resv_wait_timeout(obj->resv, DMA_RESV_USAGE_READ, true, timeout);
	if (ret == 0)
		err = -ETIME;
	else if (ret < 0)
		err = ret;
	if (!err && atomic_xchg(&to_bo(obj)->failed, 0))
		err = -EIO;
	drm_gem_object_put(obj);
	return err;
}

static const struct drm_ioctl_desc msvdx_ioctls[] = {
	DRM_IOCTL_DEF_DRV(MSVDX_GET_PARAM, msvdx_ioctl_get_param, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(MSVDX_BO_CREATE, msvdx_ioctl_bo_create, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(MSVDX_BO_MMAP_OFFSET, msvdx_ioctl_bo_mmap_offset, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(MSVDX_SUBMIT, msvdx_ioctl_submit, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(MSVDX_BO_WAIT, msvdx_ioctl_bo_wait, DRM_RENDER_ALLOW),
};

static int msvdx_open(struct drm_device *dev, struct drm_file *file)
{
	struct msvdx_ctx *ctx = ctx_create(to_mdev(dev));

	if (IS_ERR(ctx))
		return PTR_ERR(ctx);
	file->driver_priv = ctx;
	return 0;
}

static void msvdx_postclose(struct drm_device *dev, struct drm_file *file)
{
	/* objects and jobs keep their own references */
	ctx_put(file->driver_priv);
	file->driver_priv = NULL;
}

DEFINE_DRM_GEM_FOPS(msvdx_fops);

static const struct drm_driver msvdx_drm_driver = {
	.driver_features = DRIVER_GEM | DRIVER_RENDER,
	.open = msvdx_open,
	.postclose = msvdx_postclose,
	.gem_create_object = msvdx_create_object,
	.gem_prime_import = drm_gem_shmem_prime_import_no_map,
	.ioctls = msvdx_ioctls,
	.num_ioctls = ARRAY_SIZE(msvdx_ioctls),
	.fops = &msvdx_fops,
	.name = DRIVER_NAME,
	.desc = DRIVER_DESC,
	.major = 0,
	.minor = 1,
};

/* ---------------------------------------------------------------- probe */

static int rendec_init(struct msvdx_dev *m)
{
	unsigned int n = rendec0_pages + rendec1_pages, i;
	u32 va = KVA_RENDEC, r1;

	if (!rendec0_pages || !rendec1_pages || KVA_RENDEC + (n + 1) * PAGE_SIZE > UVA_START)
		return -EINVAL;
	for (i = 0; i < KVA_PDES; i++)
		if (mmu_ensure_pt(&m->kmmu, i))
			return -ENOMEM;
	m->rendec = kcalloc(n, sizeof(*m->rendec), GFP_KERNEL);
	if (!m->rendec)
		return -ENOMEM;
	for (i = 0; i < n; i++) {
		/* RENDEC1 starts one guard page after RENDEC0 */
		if (i == rendec0_pages)
			va += PAGE_SIZE;
		m->rendec[i] = alloc_page(GFP_KERNEL | __GFP_ZERO | __GFP_HIGHMEM);
		if (!m->rendec[i])
			return -ENOMEM;
		m->rendec_n = i + 1;
		drm_clflush_pages(&m->rendec[i], 1);
		mmu_set(&m->kmmu, va, (u32)page_to_phys(m->rendec[i]) | PTE_VALID);
		va += PAGE_SIZE;
	}
	r1 = KVA_RENDEC + (rendec0_pages + 1) * PAGE_SIZE;
	m->init_msg[0] = (MSG_INIT << 8) | 0x10;
	m->init_msg[1] = KVA_RENDEC;
	m->init_msg[2] = r1;
	m->init_msg[3] = (rendec1_pages << 16) | rendec0_pages;
	return 0;
}

static void rendec_fini(struct msvdx_dev *m)
{
	for (unsigned int i = 0; i < m->rendec_n; i++)
		__free_page(m->rendec[i]);
	kfree(m->rendec);
	m->rendec = NULL;
	m->rendec_n = 0;
}

static int msvdx_probe(struct platform_device *pdev)
{
	struct pci_dev *gfx = *(struct pci_dev **)dev_get_platdata(&pdev->dev);
	struct msvdx_dev *m;
	u32 id;
	int err;

	err = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
	if (err)
		return err;
	m = devm_drm_dev_alloc(&pdev->dev, &msvdx_drm_driver, struct msvdx_dev, drm);
	if (IS_ERR(m))
		return PTR_ERR(m);
	platform_set_drvdata(pdev, m);
	m->gfx = gfx;
	mutex_init(&m->hw_lock);
	spin_lock_init(&m->job_lock);
	spin_lock_init(&m->vdc_lock);
	INIT_LIST_HEAD(&m->inflight);
	init_waitqueue_head(&m->idle_wq);
	init_waitqueue_head(&m->poll_wq);
	m->fence_ctx = dma_fence_context_alloc(1);
	m->fw_seq = 0x100;

	if (!gfx->is_busmaster) {
		dev_err(&pdev->dev, "00:02.0 is not a bus master: load powervr_sgx first\n");
		return -ENODEV;
	}
	m->regs = devm_ioremap(&pdev->dev, pci_resource_start(gfx, 0) + MSVDX_OFF, MSVDX_LEN);
	m->ipc = devm_ioremap(&pdev->dev, SCU_IPC_BASE, SCU_IPC_LEN);
	m->vdc = devm_ioremap(&pdev->dev, pci_resource_start(gfx, 0) + VDC_OFF, VDC_LEN);
	if (!m->regs || !m->ipc || !m->vdc)
		return -ENOMEM;
	id = rd(m, R_CORE_ID);
	if (id != CORE_ID_CTP) {
		dev_err(&pdev->dev,
			"CORE_ID %08x is not the Clover Trail MSVDX; not touching it\n", id);
		return -ENODEV;
	}

	err = mmu_init(&m->kmmu);
	if (!err)
		err = rendec_init(m);
	if (!err)
		err = mmu_sink_init(m);
	if (err)
		goto err_mem;

	irq_setup(m);
	mutex_lock(&m->hw_lock);
	err = fw_start(m);
	mutex_unlock(&m->hw_lock);
	if (err)
		goto err_fw;

	m->poller = kthread_run(poller_main, m, "msvdx-poll");
	if (IS_ERR(m->poller)) {
		err = PTR_ERR(m->poller);
		goto err_fw;
	}
	err = drm_dev_register(&m->drm, 0);
	if (err)
		goto err_thread;
	drm_info(&m->drm, "MSVDX core rev %08x, firmware id %08x, RENDEC %u+%u KB, %s\n",
		 rd(m, R_CORE_REV), rd(m, R_FW_ID), rendec0_pages * 4, rendec1_pages * 4,
		 m->irq ? "interrupt" : "polling");
	return 0;

err_thread:
	kthread_stop(m->poller);
err_fw:
	mutex_lock(&m->hw_lock);
	fw_stop(m);
	mutex_unlock(&m->hw_lock);
	irq_teardown(m);
err_mem:
	mmu_sink_fini(m);
	rendec_fini(m);
	mmu_fini(&m->kmmu, 0);
	return err;
}

static void msvdx_remove(struct platform_device *pdev)
{
	struct msvdx_dev *m = platform_get_drvdata(pdev);
	LIST_HEAD(failed);

	drm_dev_unregister(&m->drm);
	/* no files are open (the fops hold the module), but be safe */
	wait_event_timeout(m->idle_wq, inflight_empty(m), 2 * HZ);
	kthread_stop(m->poller);
	irq_teardown(m);
	drm_info(&m->drm, "%d interrupts (%d with a second event behind the latch), %d completions found by the safety poll\n",
		 atomic_read(&m->irqs), atomic_read(&m->irq_late), atomic_read(&m->rescues));
	/* never leave the decoder pointing at memory about to be freed */
	mutex_lock(&m->hw_lock);
	halt_and_fail(m, -ENODEV, &failed);
	fw_stop(m);
	mutex_unlock(&m->hw_lock);
	cleanup_jobs(&failed);
	ctx_put(m->cur);
	m->cur = NULL;
	mmu_sink_fini(m);
	rendec_fini(m);
	mmu_fini(&m->kmmu, 0);
}

static struct platform_driver msvdx_platform_driver = {
	.probe = msvdx_probe,
	.remove = msvdx_remove,
	.driver = { .name = DRIVER_NAME },
};

static struct platform_device *msvdx_pdev;
static struct pci_dev *msvdx_gfx;

static int __init msvdx_init(void)
{
	struct platform_device_info info = {
		.name = DRIVER_NAME,
		.id = PLATFORM_DEVID_NONE,
		.dma_mask = DMA_BIT_MASK(32),
	};
	int err;

	msvdx_gfx = pci_get_device(PCI_VENDOR_ID_INTEL, GFX_PCI_DEVICE, NULL);
	if (!msvdx_gfx)
		return -ENODEV;
	/* the decoder lives in the graphics function: keep it in D0 */
	pm_runtime_get_sync(&msvdx_gfx->dev);

	err = platform_driver_register(&msvdx_platform_driver);
	if (err)
		goto err_pci;
	info.parent = &msvdx_gfx->dev;
	info.data = &msvdx_gfx;
	info.size_data = sizeof(msvdx_gfx);
	msvdx_pdev = platform_device_register_full(&info);
	if (IS_ERR(msvdx_pdev)) {
		err = PTR_ERR(msvdx_pdev);
		goto err_drv;
	}
	if (!platform_get_drvdata(msvdx_pdev)) {
		/* probe failed: don't stay loaded doing nothing */
		platform_device_unregister(msvdx_pdev);
		err = -ENODEV;
		goto err_drv;
	}
	return 0;

err_drv:
	platform_driver_unregister(&msvdx_platform_driver);
err_pci:
	pm_runtime_put(&msvdx_gfx->dev);
	pci_dev_put(msvdx_gfx);
	return err;
}

static void __exit msvdx_exit(void)
{
	platform_device_unregister(msvdx_pdev);
	platform_driver_unregister(&msvdx_platform_driver);
	pm_runtime_put(&msvdx_gfx->dev);
	pci_dev_put(msvdx_gfx);
}

module_init(msvdx_init);
module_exit(msvdx_exit);

MODULE_DESCRIPTION(DRIVER_DESC);
MODULE_LICENSE("GPL");
MODULE_FIRMWARE("msvdx/ved_ctp_signed.bin");
MODULE_IMPORT_NS("DMA_BUF");
MODULE_SOFTDEP("pre: powervr_sgx");
