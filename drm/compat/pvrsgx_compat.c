// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright © 2026 Joseph Telaak
 *
 * drm_sched_init() on kernels before 6.15 (no init arguments) and before
 * 6.17 (no DRM_GPU_SCHED_STAT_NO_HANG). See pvrsgx_compat.h.
 */
#include <linux/bug.h>
#include <linux/list.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>

#if !defined(PVRSGX_HAVE_SCHED_INIT_ARGS) || !defined(PVRSGX_HAVE_SCHED_STAT_NO_HANG)

#undef drm_sched_init

#ifndef PVRSGX_HAVE_SCHED_STAT_NO_HANG
/* The driver has one scheduler table; its devices share this copy. */
static const struct drm_sched_backend_ops *pvrsgx_compat_driver_ops;
static struct drm_sched_backend_ops pvrsgx_compat_ops;

/*
 * The scheduler took the job off its pending list before calling the
 * driver. A job that isn't hung goes back at the head, and the free work
 * runs in case it finished while it was off the list, as 6.17's scheduler
 * does.
 */
static enum drm_gpu_sched_stat pvrsgx_compat_timedout_job(struct drm_sched_job *job)
{
	struct drm_gpu_scheduler *sched = job->sched;
	enum drm_gpu_sched_stat stat = pvrsgx_compat_driver_ops->timedout_job(job);

	if (stat != DRM_GPU_SCHED_STAT_NO_HANG)
		return stat;
	spin_lock(&sched->job_list_lock);
	list_add(&job->list, &sched->pending_list);
	spin_unlock(&sched->job_list_lock);
	if (!READ_ONCE(sched->pause_submit))
		queue_work(sched->submit_wq, &sched->work_free_job);
	return DRM_GPU_SCHED_STAT_NOMINAL;
}

static const struct drm_sched_backend_ops *
pvrsgx_compat_wrap_ops(const struct drm_sched_backend_ops *ops)
{
	if (!pvrsgx_compat_driver_ops) {
		pvrsgx_compat_driver_ops = ops;
		pvrsgx_compat_ops = *ops;
		pvrsgx_compat_ops.timedout_job = pvrsgx_compat_timedout_job;
	}
	WARN_ON(ops != pvrsgx_compat_driver_ops);
	return &pvrsgx_compat_ops;
}
#else
static const struct drm_sched_backend_ops *
pvrsgx_compat_wrap_ops(const struct drm_sched_backend_ops *ops)
{
	return ops;
}
#endif

int pvrsgx_compat_sched_init(struct drm_gpu_scheduler *sched,
			     const struct drm_sched_init_args *args)
{
	const struct drm_sched_backend_ops *ops = pvrsgx_compat_wrap_ops(args->ops);

#ifdef PVRSGX_HAVE_SCHED_INIT_ARGS
	struct drm_sched_init_args a = *args;

	a.ops = ops;
	return drm_sched_init(sched, &a);
#else
	return drm_sched_init(sched, ops, args->submit_wq, args->num_rqs,
			      args->credit_limit, args->hang_limit, args->timeout,
			      args->timeout_wq, args->score, args->name, args->dev);
#endif
}

#endif
