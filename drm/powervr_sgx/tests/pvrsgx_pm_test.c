// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (C) 2026 Viktor Semykin */

#include <kunit/device.h>
#include <kunit/test.h>
#include <linux/device/driver.h>

struct pm_test_wait {
	struct pvrsgx_inval_wait wait;
	bool done;
};

static void pm_test_wait_done(struct pvrsgx_inval_wait *wait)
{
	container_of(wait, struct pm_test_wait, wait)->done = true;
}

/* A stopped GPU cannot consume another command. Even waiters past the ring's
 * current sequence must retire when runtime suspend establishes quiescence.
 */
static void pm_test_stop_retires_waiters(struct kunit *test)
{
	struct pvrsgx_device *sdev = kunit_kzalloc(test, sizeof(*sdev), GFP_KERNEL);
	struct device *dev = kunit_kzalloc(test, sizeof(*dev), GFP_KERNEL);
	struct pm_test_wait first = { .wait = { .seq = 1, .done = pm_test_wait_done } };
	struct pm_test_wait last = { .wait = { .seq = U64_MAX, .done = pm_test_wait_done } };

	KUNIT_ASSERT_NOT_NULL(test, sdev);
	KUNIT_ASSERT_NOT_NULL(test, dev);
	mutex_init(&sdev->reset_lock);
	spin_lock_init(&sdev->inval_lock);
	INIT_LIST_HEAD(&sdev->inval_waits);
	dev_set_drvdata(dev, sdev);
	list_add_tail(&first.wait.node, &sdev->inval_waits);
	list_add_tail(&last.wait.node, &sdev->inval_waits);
	KUNIT_EXPECT_EQ(test, pvrsgx_runtime_suspend(dev), 0);
	KUNIT_EXPECT_TRUE(test, first.done);
	KUNIT_EXPECT_TRUE(test, last.done);
	KUNIT_EXPECT_TRUE(test, list_empty(&sdev->inval_waits));
	mutex_destroy(&sdev->reset_lock);
}

#ifdef CONFIG_PM_SLEEP
static int pm_test_fail_power_on(struct device *dev)
{
	return -ETIMEDOUT;
}

/* A job waiting on an input fence can outlive the suspend drain. */
static void pm_test_failed_resume_restarts_scheduler(struct kunit *test)
{
	static const struct dev_pm_ops ops = { .runtime_resume = pm_test_fail_power_on };
	static const struct pvrsgx_core_info core;
	struct pvrsgx_device *sdev = kunit_kzalloc(test, sizeof(*sdev), GFP_KERNEL);
	struct device_driver *drv;
	struct device *dev;
	int err;

	KUNIT_ASSERT_NOT_NULL(test, sdev);
	drv = kunit_driver_create(test, "pvrsgx-pm");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, drv);
	drv->pm = &ops;
	dev = kunit_device_register_with_driver(test, "pvrsgx-pm", drv);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	dev_set_drvdata(dev, sdev);
	sdev->base.dev = dev;
	sdev->family = pvrsgx_core_family_get(531);
	KUNIT_ASSERT_NOT_NULL(test, sdev->family);
	sdev->core = &core;
	mutex_init(&sdev->pm_lock);
	mutex_init(&sdev->done_lock);
	mutex_init(&sdev->ccb_lock);
	mutex_init(&sdev->kobj_lock);
	KUNIT_ASSERT_EQ(test, pm_runtime_set_active(dev), 0);
	KUNIT_ASSERT_EQ(test, pvrsgx_job_init(sdev), 0);

	/* Keep the device in use so force_suspend requests a matching resume. */
	pm_runtime_get_noresume(dev);
	pm_runtime_get_noresume(dev);
	pm_runtime_enable(dev);
	sdev->renders_done = 1;
	err = pvrsgx_suspend(dev);
	KUNIT_EXPECT_EQ(test, err, 0);
	if (!err) {
		KUNIT_EXPECT_TRUE(test, sdev->quiesced);
		KUNIT_EXPECT_TRUE(test, READ_ONCE(sdev->sched.pause_submit));
		KUNIT_EXPECT_EQ(test, pvrsgx_resume(dev), -ETIMEDOUT);
		KUNIT_EXPECT_EQ(test, sdev->renders_at_power_up, 0);
		KUNIT_EXPECT_TRUE(test, sdev->lost);
		KUNIT_EXPECT_FALSE(test, sdev->quiesced);
		KUNIT_EXPECT_FALSE(test, READ_ONCE(sdev->sched.pause_submit));
		KUNIT_EXPECT_FALSE(test, sdev->powered);
	}
	pm_runtime_disable(dev);
	pm_runtime_put_noidle(dev);
	pm_runtime_put_noidle(dev);
	pvrsgx_job_fini(sdev);
}
#endif

static struct kunit_case pvrsgx_pm_test_cases[] = {
	KUNIT_CASE(pm_test_stop_retires_waiters),
#ifdef CONFIG_PM_SLEEP
	KUNIT_CASE(pm_test_failed_resume_restarts_scheduler),
#endif
	{}
};

static struct kunit_suite pvrsgx_pm_test_suite = {
	.name = "pvrsgx_pm",
	.test_cases = pvrsgx_pm_test_cases,
};

kunit_test_suite(pvrsgx_pm_test_suite);
