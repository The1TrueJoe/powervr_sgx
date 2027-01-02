// SPDX-License-Identifier: GPL-2.0-only
/* Copyright © 2026 Joseph Telaak */

#include <drm/drm_print.h>

#include <linux/clk.h>
#include <linux/devfreq.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/pm_opp.h>
#include <linux/pm_qos.h>
#include <linux/pm_runtime.h>
#include <linux/property.h>
#include <linux/units.h>

#include "pvrsgx_ccb.h"
#include "pvrsgx_device.h"
#include "pvrsgx_drv.h"
#include "pvrsgx_fw.h"
#include "pvrsgx_job.h"
#include "pvrsgx_pm.h"

/*
 * Runtime PM. The SGX function has no PCI PM capability, so the PCI core keeps
 * it in D0: suspend is the microkernel's power-off (pvrsgx_fw_stop), resume
 * the same full start a reset does. A job on the GPU holds a reference from
 * run_job until it leaves the active list.
 */
#define AUTOSUSPEND_MS	500

/*
 * A device tree SGX544's idle time before it powers off: the microkernel stops,
 * the glue gates the clocks and the power domain goes off; the next job powers
 * it up again with a full start. Negative keeps it awake from probe to remove.
 */
#define IDLE_SUSPEND_MS_DEFAULT	100
#define IDLE_SUSPEND_NEVER(ms)	((ms) < 0)
static int idle_suspend_ms = IDLE_SUSPEND_MS_DEFAULT;
module_param(idle_suspend_ms, int, 0444);
MODULE_PARM_DESC(idle_suspend_ms, "SGX544 on device tree SoCs: idle milliseconds before the GPU powers off (microkernel stopped, clocks gated, domain off); negative keeps it on (default 100)");

/*
 * The SGX544 on a device tree SoC (a platform device). The other device tree
 * cores, PCI and auxiliary ones keep AUTOSUSPEND_MS: the shorter delay has run
 * on the SGX544 alone.
 */
static bool idle_suspend_applies(const struct pvrsgx_device *sdev)
{
	return dev_is_platform(sdev->base.dev) && sdev->family->core == PVRSGX_CORE_SGX544;
}

/*
 * Parts whose graphics island nothing can power back once it is gated
 * (Clover Trail: ACPI's GFX0 _PS0 only writes GDDS, the island is the P-Unit's
 * APM block and there is no APM hand-over yet). The device then never idles.
 */
static bool island_always_on(const struct pvrsgx_device *sdev)
{
	return sdev->part && (sdev->part->flags & PVRSGX_PART_ISLAND_ALWAYS_ON);
}

int pvrsgx_power_get(struct pvrsgx_device *sdev)
{
	return pm_runtime_resume_and_get(sdev->base.dev);
}

void pvrsgx_power_put(struct pvrsgx_device *sdev, u32 n)
{
	if (!n)
		return;
	pm_runtime_mark_last_busy(sdev->base.dev);
	while (n--)
		pm_runtime_put_autosuspend(sdev->base.dev);
}

/*
 * After probe. The PCI core holds a reference over probe and forbids runtime
 * PM by default; an auxiliary device starts with runtime PM disabled, and its
 * parent (gma500, which powers the graphics island) stays up while it runs.
 */
void pvrsgx_power_init(struct pvrsgx_device *sdev)
{
	struct device *dev = sdev->base.dev;

	mutex_init(&sdev->pm_lock);
	pm_runtime_set_autosuspend_delay(dev, idle_suspend_applies(sdev) &&
					 !IDLE_SUSPEND_NEVER(idle_suspend_ms) ?
					 idle_suspend_ms : AUTOSUSPEND_MS);
	pm_runtime_use_autosuspend(dev);
	pm_runtime_mark_last_busy(dev);
	if (sdev->pdev) {
		pm_runtime_put_autosuspend(dev);
		/*
		 * Without an APM hand-over nothing would bring the island back,
		 * so on these parts runtime PM stays forbidden, as the PCI core
		 * left it: no idle stop, no microkernel stop, and power/control
		 * reads "on" for userspace to see. pvrsgx_runtime_suspend()
		 * still refuses if it is allowed by hand. The SGX535 stays
		 * awake too: its power-off and resume are untried.
		 */
		if (!island_always_on(sdev) && sdev->family->core != PVRSGX_CORE_SGX535)
			pm_runtime_allow(dev);
	} else {
		pm_runtime_set_active(dev);
		pm_runtime_enable(dev);
		/*
		 * A single-context core is still in bring-up: its power-off and
		 * the state loss of a suspend are untested, so it stays awake. So
		 * does a device tree SGX544 when idle_suspend_ms is negative.
		 */
		if (pvrsgx_core_single_context(sdev->family) ||
		    (idle_suspend_applies(sdev) && IDLE_SUSPEND_NEVER(idle_suspend_ms))) {
			pm_runtime_get_noresume(dev);
			sdev->pm_pinned = true;
		}
		/*
		 * Nothing has asked for an idle check yet: without this the GPU
		 * stays up from the load until the first job ends.
		 */
		if (!sdev->pm_pinned)
			pm_request_autosuspend(dev);
	}
}

/* Before remove: undo pvrsgx_power_init, with the device awake. */
void pvrsgx_power_fini(struct pvrsgx_device *sdev)
{
	struct device *dev = sdev->base.dev;

	if (sdev->pdev) {
		pm_runtime_forbid(dev);
		pm_runtime_dont_use_autosuspend(dev);
		pm_runtime_get_noresume(dev);
	} else {
		pm_runtime_get_sync(dev);
		pm_runtime_dont_use_autosuspend(dev);
		pm_runtime_disable(dev);
		pm_runtime_set_suspended(dev);
		pm_runtime_put_noidle(dev);
		if (sdev->pm_pinned) {
			pm_runtime_put_noidle(dev);
			sdev->pm_pinned = false;
		}
	}
}

/* Both under the reset lock: never in the middle of a reset's restart. */
static int pvrsgx_runtime_suspend(struct device *dev)
{
	struct pvrsgx_device *sdev = dev_get_drvdata(dev);

	/* None while a device is only being identified (pvrsgx_of.c). */
	if (!sdev)
		return 0;
	/* Forbidden in pvrsgx_power_init(); allowed by hand, a stop would gate the island. */
	if (island_always_on(sdev))
		return -EBUSY;
	/* Lost too: after a failed start the clocks are still on (fw_stop's second branch). */
	mutex_lock(&sdev->reset_lock);
	if (sdev->hw_only)
		pvrsgx_hw_stop(sdev);
	else
		pvrsgx_fw_stop(sdev);
	mutex_unlock(&sdev->reset_lock);
	/* A device tree SoC's own GPU clocks and reset, if it has them; the domain follows. */
	pvrsgx_of_power_off(sdev);
	/*
	 * Power-off resets the BIF: no cached walk can reach retired mappings.
	 * Drain waiters here rather than waiting for unrelated future GPU work.
	 * Outside the reset lock: the callbacks free buffers, which takes their
	 * reservation locks. Nothing queues a waiter now that powered is clear.
	 */
	pvrsgx_ccb_inval_reap(sdev, true);
	return 0;
}

static int pvrsgx_runtime_resume(struct device *dev)
{
	struct pvrsgx_device *sdev = dev_get_drvdata(dev);
	int err;

	if (!sdev)
		return 0;
	err = pvrsgx_of_power_on(sdev);
	if (err)
		return err;
	/* A failed start loses the device: run_job then fails every job with -EIO. */
	mutex_lock(&sdev->reset_lock);
	if (sdev->hw_only) {
		/* The whole power-up order again: nothing survives a power-off. */
		if (!sdev->lost)
			pvrsgx_hw_start(sdev);
	} else if (!sdev->lost && pvrsgx_fw_restart(sdev)) {
		drm_err(&sdev->base, "microkernel did not start on resume: device lost\n");
		pvrsgx_fw_stop(sdev);
		sdev->lost = true;
	}
	mutex_unlock(&sdev->reset_lock);
	return 0;
}

/*
 * System sleep. The core loses power, so the microkernel has to stop first and
 * start again after: drain the GPU, then the runtime suspend and resume above.
 * Behind gma500 this runs before its suspend and after its resume, with the
 * graphics island up.
 */
static int pvrsgx_suspend(struct device *dev)
{
	struct pvrsgx_device *sdev = dev_get_drvdata(dev);
	int err;

	/*
	 * Coming back from system sleep means powering the graphics island
	 * again, which nothing can do before the APM hand-over exists
	 * (docs/porting/cores/clovertrail.md). Refusing the sleep is honest:
	 * the alternative is waking up with a dead GPU. Remove the module to
	 * let the machine sleep.
	 */
	if (island_always_on(sdev)) {
		dev_warn_once(dev,
			      "Clover Trail: no APM island hand-over; refusing to sleep (rmmod powervr_sgx first)\n");
		return -EBUSY;
	}

	guard(mutex)(&sdev->pm_lock);
	/* A bring-up core runs no jobs. */
	if (!sdev->hw_only) {
		err = pvrsgx_job_quiesce(sdev);
		if (err)
			return err;
	}
	err = pm_runtime_force_suspend(dev);
	if (err && !sdev->hw_only)
		pvrsgx_job_unquiesce(sdev);
	return err;
}

static int pvrsgx_resume(struct device *dev)
{
	struct pvrsgx_device *sdev = dev_get_drvdata(dev);
	unsigned long flags;
	int err;

	guard(mutex)(&sdev->pm_lock);
	err = pm_runtime_force_resume(dev);
	if (!err) {
		/* Powered up again: no render yet (DRM_POWERVR_SGX_STATE_RENDERED). */
		spin_lock_irqsave(&sdev->fence_lock, flags);
		sdev->renders_at_power_up = sdev->renders_done;
		spin_unlock_irqrestore(&sdev->fence_lock, flags);
	}
	if (!sdev->hw_only) {
		/*
		 * Jobs waiting on dependencies can outlive the drain. Let run_job
		 * fail them with -EIO before it touches the unpowered GPU.
		 */
		if (err)
			WRITE_ONCE(sdev->lost, true);
		pvrsgx_job_unquiesce(sdev);
	}
	return err;
}

const struct dev_pm_ops pvrsgx_pm_ops = {
	SYSTEM_SLEEP_PM_OPS(pvrsgx_suspend, pvrsgx_resume)
	RUNTIME_PM_OPS(pvrsgx_runtime_suspend, pvrsgx_runtime_resume, NULL)
};

#if IS_ENABLED(CONFIG_PM_DEVFREQ)
/* The clock is above both the rate asked for and the live limit. */
static bool pvrsgx_above_cap(struct pvrsgx_device *sdev, unsigned long freq)
{
	s32 cap = dev_pm_qos_read_value(sdev->base.dev, DEV_PM_QOS_MAX_FREQUENCY);

	return sdev->clock_rate_hz > freq &&
	       cap < DIV_ROUND_UP(sdev->clock_rate_hz, HZ_PER_KHZ);
}

/*
 * Cooling remembers the requested state even on error. Re-evaluate the
 * governor and the live limits instead of replaying a stale frequency.
 * The devfreq lock serializes this with target and QoS notifications.
 */
static void pvrsgx_cap_work(struct work_struct *work)
{
	struct pvrsgx_device *sdev = container_of(to_delayed_work(work), struct pvrsgx_device,
						  cap_work);
	struct devfreq *df;

	scoped_guard(mutex, &sdev->pm_lock) {
		df = sdev->devfreq;
		if (!df)
			return;
	}

	guard(mutex)(&df->lock);
	if (sdev->cap_retries)
		update_devfreq(df);
}

/* Bound the number of scheduler drains if the clock keeps failing. */
static void pvrsgx_retry_cap(struct pvrsgx_device *sdev, unsigned long freq, int err)
{
	static const unsigned int delays_ms[] = { 100, 200, 400 };
	unsigned int retry = sdev->cap_retries;

	if (!err || !sdev->devfreq || sdev->lost || !pvrsgx_above_cap(sdev, freq)) {
		sdev->cap_retries = 0;
		return;
	}

	if (retry == ARRAY_SIZE(delays_ms)) {
		drm_err_ratelimited(&sdev->base, "clock still above limit at %u Hz: %d\n",
				    sdev->clock_rate_hz, err);
		return;
	}

	sdev->cap_retries++;
	mod_delayed_work(system_freezable_wq, &sdev->cap_work, msecs_to_jiffies(delays_ms[retry]));
}

static int pvrsgx_set_rate(struct pvrsgx_device *sdev, unsigned long freq)
{
	struct device *dev = sdev->base.dev;
	u32 host_enable;
	int err;

	guard(mutex)(&sdev->reset_lock);
	err = pvrsgx_fw_pause(sdev, &host_enable);
	if (err)
		return err;

	err = dev_pm_opp_set_rate(dev, freq);
	pvrsgx_clock_read(sdev);

	/* Retry a failed cap once while the GPU is still idle. */
	if (err && pvrsgx_above_cap(sdev, freq)) {
		err = dev_pm_opp_set_rate(dev, freq);
		pvrsgx_clock_read(sdev);
	}

	if (!sdev->clock_rate_hz) {
		/* The register port may still be isolated. */
		WRITE_ONCE(sdev->fw_running, false);
		WRITE_ONCE(sdev->lost, true);
		drm_err(&sdev->base, "core clock lost during rate change\n");
		return -EIO;
	}

	pvrsgx_fw_unpause(sdev, host_enable);
	if (!err && sdev->clock_rate_hz != freq)
		return -EIO;
	return err;
}

/*
 * The core clock's rate, on a device tree SoC whose GPU node has an operating
 * point table. The clock driver may stop the clock to switch it, so the jobs
 * finish and the core goes idle first. No load is reported: the rate follows
 * the limits set by the thermal framework or the user.
 */
static int pvrsgx_devfreq_target(struct device *dev, unsigned long *freq, u32 flags)
{
	struct pvrsgx_device *sdev = dev_get_drvdata(dev);
	struct dev_pm_opp *opp;
	int err;

	opp = devfreq_recommended_opp(dev, freq, flags);
	if (IS_ERR(opp))
		return PTR_ERR(opp);
	dev_pm_opp_put(opp);

	guard(mutex)(&sdev->pm_lock);
	if (sdev->quiesced)
		return -EBUSY;
	if (clk_get_rate(sdev->soc.core_clk) == *freq) {
		sdev->cap_retries = 0;
		return 0;
	}

	err = pvrsgx_power_get(sdev);
	if (err)
		return err;
	err = pvrsgx_job_quiesce(sdev);
	if (!err) {
		err = pvrsgx_set_rate(sdev, *freq);
		pvrsgx_job_unquiesce(sdev);
		pvrsgx_retry_cap(sdev, *freq, err);
	}
	pvrsgx_power_put(sdev, 1);
	return err;
}

static int pvrsgx_devfreq_get_cur_freq(struct device *dev, unsigned long *freq)
{
	struct pvrsgx_device *sdev = dev_get_drvdata(dev);

	*freq = clk_get_rate(sdev->soc.core_clk);
	return 0;
}

/* After probe: the first change may come at once, and stops and starts the GPU. */
int pvrsgx_devfreq_init(struct pvrsgx_device *sdev)
{
	struct device *dev = sdev->base.dev;
	struct devfreq_dev_profile *profile;
	struct devfreq *df;
	int err;

	if (sdev->hw_only || !sdev->soc.core_clk ||
	    !device_property_present(dev, "operating-points-v2"))
		return 0;
	err = devm_pm_opp_set_clkname(dev, "core");
	if (err)
		return err;
	err = devm_pm_opp_of_add_table(dev);
	if (err)
		return err;
	profile = devm_kzalloc(dev, sizeof(*profile), GFP_KERNEL);
	if (!profile)
		return -ENOMEM;
	profile->initial_freq = clk_get_rate(sdev->soc.core_clk);
	profile->target = pvrsgx_devfreq_target;
	profile->get_cur_freq = pvrsgx_devfreq_get_cur_freq;
	profile->is_cooling_device = device_property_present(dev, "#cooling-cells");
	INIT_DELAYED_WORK(&sdev->cap_work, pvrsgx_cap_work);
	df = devfreq_add_device(dev, profile, DEVFREQ_GOV_PERFORMANCE, NULL);
	if (IS_ERR(df))
		return PTR_ERR(df);
	guard(mutex)(&sdev->pm_lock);
	sdev->devfreq = df;
	return 0;
}

/* Before remove and shutdown, while the GPU can still be stopped and started. */
void pvrsgx_devfreq_fini(struct pvrsgx_device *sdev)
{
	struct devfreq *df;

	/* Stop target from queuing retries before waiting for a running one. */
	scoped_guard(mutex, &sdev->pm_lock) {
		df = sdev->devfreq;
		if (!df)
			return;
		sdev->devfreq = NULL;
	}

	cancel_delayed_work_sync(&sdev->cap_work);
	devfreq_remove_device(df);
}
#endif

#if IS_ENABLED(CONFIG_DRM_POWERVR_SGX_KUNIT_TEST)
#include "tests/pvrsgx_pm_test.c"
#endif
