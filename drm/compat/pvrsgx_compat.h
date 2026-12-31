/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright © 2026 Joseph Telaak
 *
 * The driver's newer kernel APIs on older kernels (Linux 6.8 or newer).
 * Out-of-tree builds only: drm/ci/compat.sh copies this next to the driver,
 * with pvrsgx_compat_probe.h from probing the kernel's headers, and the
 * Makefile force-includes it. The driver itself always uses the newest form.
 * docs/KERNELS.md lists each change.
 *
 * Every test is on a probe, not on LINUX_VERSION_CODE: stable kernels
 * backport these changes (6.12.y has the 6.15 and 6.17 scheduler calls).
 */
#ifndef PVRSGX_COMPAT_H
#define PVRSGX_COMPAT_H

#include <linux/bitfield.h>
#include <linux/device.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/pm_runtime.h>
#include <linux/refcount.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/workqueue.h>

#include <drm/drm_drv.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_shmem_helper.h>
#include <drm/drm_gpuvm.h>
#include <drm/drm_print.h>
#include <drm/gpu_scheduler.h>

#include "pvrsgx_compat_probe.h"

/* 6.13: the namespace is a string */
#ifndef PVRSGX_HAVE_IMPORT_NS_STRING
#undef MODULE_IMPORT_NS
#define MODULE_IMPORT_NS(ns) MODULE_INFO(import_ns, ns)
#endif

/* 7.0 (6.12.y and 6.18.y have it too) */
#ifndef PVRSGX_HAVE_KZALLOC_OBJ
#define pvrsgx_compat_kzalloc_obj(p, gfp, ...) ({ \
	typeof(p) *__obj = kzalloc(sizeof(p), gfp); \
	__obj; \
})
#define kzalloc_obj(p, ...) pvrsgx_compat_kzalloc_obj(p, ##__VA_ARGS__, GFP_KERNEL)
#endif

/* 6.18 (6.12.y has it too): the unbound system workqueue's new name */
#ifndef PVRSGX_HAVE_SYSTEM_DFL_WQ
#define system_dfl_wq system_unbound_wq
#endif

/* 6.9: strscpy() into an array, sized by the compiler */
#ifndef PVRSGX_HAVE_STRSCPY_2ARG
#define pvrsgx_compat_strscpy(dst, src, size, ...) ((strscpy)(dst, src, size))
#define strscpy(dst, src, ...) (pvrsgx_compat_strscpy(dst, src, ##__VA_ARGS__, sizeof(dst)))
#endif

/* 6.12 */
#if !defined(PVRSGX_HAVE_PCIM_IOMAP_REGION) && IS_ENABLED(CONFIG_PCI)
static inline void __iomem *pvrsgx_compat_iomap_region(struct pci_dev *pdev, int bar,
						       const char *name)
{
	int err = pcim_iomap_regions(pdev, BIT(bar), name);

	return err ? IOMEM_ERR_PTR(err) : pcim_iomap_table(pdev)[bar];
}

#define pcim_iomap_region pvrsgx_compat_iomap_region
#endif

/*
 * 6.12: exported to modules. A probe holds the device's lock, and one that
 * fails clears the driver, so under the lock a driver is a bound one.
 */
#ifndef PVRSGX_HAVE_DEVICE_IS_BOUND
static inline bool pvrsgx_compat_device_is_bound(struct device *dev)
{
	bool bound;

	device_lock(dev);
	bound = dev->driver;
	device_unlock(dev);
	return bound;
}

#define device_is_bound pvrsgx_compat_device_is_bound
#endif

/* 7.0: FIELD_GET() and FIELD_PREP() for masks known only at run time */
#ifndef PVRSGX_HAVE_FIELD_GET
static inline unsigned int pvrsgx_compat_field_shift(u64 mask)
{
	return __ffs64(mask);
}

#define field_prep(mask, val) ({ \
	typeof(mask) __mask = (mask); \
	typeof(__mask) __val = (val); \
	(__val << pvrsgx_compat_field_shift(__mask)) & __mask; \
})
#define field_get(mask, reg) ({ \
	typeof(mask) __mask = (mask); \
	typeof(__mask) __reg = (reg); \
	(__reg & __mask) >> pvrsgx_compat_field_shift(__mask); \
})
#endif

/* 6.9: pm_runtime_get_if_active(dev, true) became pm_runtime_get_if_active(dev) */
#ifndef PVRSGX_HAVE_PM_GET_IF_ACTIVE_DEV
#define pm_runtime_get_if_active(dev) pm_runtime_get_if_active(dev, true)
#endif

/* 6.9 */
#ifndef PVRSGX_HAVE_DBG_RATELIMITED
#define drm_dbg_ratelimited(drm, fmt, ...) \
	__DRM_DEFINE_DBG_RATELIMITED(DRIVER, drm, fmt, ##__VA_ARGS__)
#endif

/* 6.15 */
#ifndef PVRSGX_HAVE_GEM_IS_IMPORTED
static inline bool pvrsgx_compat_gem_is_imported(const struct drm_gem_object *obj)
{
	return !!obj->import_attach;
}

#define drm_gem_is_imported pvrsgx_compat_gem_is_imported
#endif

/* 6.16: the vmap that takes the reservation lost its _unlocked suffix */
#ifndef PVRSGX_HAVE_GEM_VMAP
#define drm_gem_vmap drm_gem_vmap_unlocked
#define drm_gem_vunmap drm_gem_vunmap_unlocked
#endif

/* 6.16: the one that expects it held gained a _locked suffix */
#ifndef PVRSGX_HAVE_SHMEM_VMAP_LOCKED
#define drm_gem_shmem_vmap_locked drm_gem_shmem_vmap
#define drm_gem_shmem_vunmap_locked drm_gem_shmem_vunmap
#endif

/*
 * 6.16: shmem's use counts became refcount_t. The driver sets and reads
 * pages_use_count around the pages it hands the helper: keep refcount_t's
 * calls and route an unsigned int to plain accesses.
 */
#ifndef PVRSGX_HAVE_SHMEM_REFCOUNT
static inline void pvrsgx_compat_uint_set(unsigned int *r, int n)
{
	WRITE_ONCE(*r, n);
}

static inline unsigned int pvrsgx_compat_uint_read(const unsigned int *r)
{
	return READ_ONCE(*r);
}

#define pvrsgx_compat_is_uint(p) __builtin_types_compatible_p(typeof(p), unsigned int *)
#define refcount_set(r, n) ({ \
	typeof(r) __r = (r); \
	int __n = (n); \
	__builtin_choose_expr(pvrsgx_compat_is_uint(__r), \
			      pvrsgx_compat_uint_set((void *)__r, __n), \
			      (refcount_set)((void *)__r, __n)); \
})
#define refcount_read(r) ({ \
	typeof(r) __r = (r); \
	__builtin_choose_expr(pvrsgx_compat_is_uint(__r), \
			      pvrsgx_compat_uint_read((const void *)__r), \
			      (refcount_read)((const void *)__r)); \
})
#endif

/*
 * 6.16: a DMA device apart from drm_device.dev. Only the Cedarview binding
 * sets one, and it also gives its own device a DMA mask for kernels
 * without it.
 */
#ifndef PVRSGX_HAVE_DEV_SET_DMA_DEV
static inline void pvrsgx_compat_dev_set_dma_dev(struct drm_device *drm, struct device *dma_dev)
{
}

#define drm_dev_set_dma_dev pvrsgx_compat_dev_set_dma_dev
#endif

/* 6.15: the wedged event, 6.17: its task info */
#ifndef DRM_WEDGE_RECOVERY_REBIND
#define DRM_WEDGE_RECOVERY_REBIND BIT(1)
#endif

#ifndef PVRSGX_HAVE_WEDGED_EVENT_INFO
struct drm_wedge_task_info;

static inline int pvrsgx_compat_dev_wedged_event(struct drm_device *drm, unsigned long method,
						 struct drm_wedge_task_info *info)
{
#ifdef PVRSGX_HAVE_WEDGED_EVENT
	return drm_dev_wedged_event(drm, method);
#else
	return 0;
#endif
}

#define drm_dev_wedged_event pvrsgx_compat_dev_wedged_event
#endif

/* 7.0 */
#ifndef PVRSGX_HAVE_GPUVM_BO_OBTAIN_LOCKED
#define drm_gpuvm_bo_obtain_locked drm_gpuvm_bo_obtain
#endif

/* 6.18: drm_gpuvm_sm_map() takes its mapping as a request */
#ifndef PVRSGX_HAVE_GPUVM_MAP_REQ
struct drm_gpuvm_map_req {
	struct drm_gpuva_op_map map;
};

static inline int pvrsgx_compat_gpuvm_sm_map(struct drm_gpuvm *gpuvm, void *priv,
					     const struct drm_gpuvm_map_req *req)
{
	return drm_gpuvm_sm_map(gpuvm, priv, req->map.va.addr, req->map.va.range,
				req->map.gem.obj, req->map.gem.offset);
}

#define drm_gpuvm_sm_map pvrsgx_compat_gpuvm_sm_map
#endif

/* 6.17 */
#ifndef PVRSGX_HAVE_SCHED_JOB_CLIENT_ID
static inline int pvrsgx_compat_sched_job_init(struct drm_sched_job *job,
					       struct drm_sched_entity *entity,
					       u32 credits, void *owner, u64 client_id)
{
	return drm_sched_job_init(job, entity, credits, owner);
}

#define drm_sched_job_init pvrsgx_compat_sched_job_init
#endif

/* 6.13: drm_sched_start() takes the error for the pending jobs; 0 is a full restart */
#ifndef PVRSGX_HAVE_SCHED_START_ERRNO
static inline void pvrsgx_compat_sched_start(struct drm_gpu_scheduler *sched, int errno)
{
#ifdef PVRSGX_HAVE_SCHED_START_RECOVERY
	drm_sched_start(sched, true);
#else
	drm_sched_start(sched);
#endif
}

#define drm_sched_start pvrsgx_compat_sched_start
#endif

/* 6.15 */
#ifndef PVRSGX_HAVE_SCHED_INIT_ARGS
struct drm_sched_init_args {
	const struct drm_sched_backend_ops *ops;
	struct workqueue_struct *submit_wq;
	struct workqueue_struct *timeout_wq;
	u32 num_rqs;
	u32 credit_limit;
	unsigned int hang_limit;
	long timeout;
	atomic_t *score;
	const char *name;
	struct device *dev;
};
#endif

/*
 * 6.17: a timeout handler says a job isn't hung, and the scheduler puts it
 * back on its pending list; RESET is the old NOMINAL. Before that,
 * pvrsgx_compat.c wraps the driver's timedout_job() and does it there.
 */
#ifndef PVRSGX_HAVE_SCHED_STAT_NO_HANG
#define DRM_GPU_SCHED_STAT_RESET DRM_GPU_SCHED_STAT_NOMINAL
#define DRM_GPU_SCHED_STAT_NO_HANG ((enum drm_gpu_sched_stat)(DRM_GPU_SCHED_STAT_ENODEV + 1))
#endif

#if !defined(PVRSGX_HAVE_SCHED_INIT_ARGS) || !defined(PVRSGX_HAVE_SCHED_STAT_NO_HANG)
int pvrsgx_compat_sched_init(struct drm_gpu_scheduler *sched,
			     const struct drm_sched_init_args *args);
#define drm_sched_init pvrsgx_compat_sched_init
#endif

#endif /* PVRSGX_COMPAT_H */
