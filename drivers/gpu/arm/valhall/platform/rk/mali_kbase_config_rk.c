/*
 * (C) COPYRIGHT Rockchip Electronics Co., Ltd. All rights reserved.
 *
 * This program is free software and is provided to you under the terms of the
 * GNU General Public License version 2 as published by the Free Software
 * Foundation, and any use by you of this program is subject to the terms
 * of such GNU licence.
 */


/* #define ENABLE_DEBUG_LOG */
#include "custom_log.h"

#include <mali_kbase.h>
#include <mali_kbase_defs.h>
#include <mali_kbase_config.h>
#include <backend/gpu/mali_kbase_devfreq.h>
#include <backend/gpu/mali_kbase_pm_internal.h>
#include <backend/gpu/mali_kbase_pm_defs.h>

#include <asm/arch_timer.h>

#include <linux/clk.h>
#include <linux/pm_runtime.h>
#include <linux/suspend.h>
#include <linux/of.h>
#include <linux/delay.h>
#include <linux/mfd/syscon.h>
#include <linux/nvmem-consumer.h>
#include <linux/regmap.h>
#include <linux/soc/rockchip/pvtm.h>
#include <linux/thermal.h>
#include <soc/rockchip/rockchip_opp_select.h>
#include <soc/rockchip/rockchip_system_monitor.h>

#include "mali_kbase_config_platform.h"
#include "mali_kbase_rk.h"

#define POWER_DOWN_FREQ	200000000

/**
 * @file mali_kbase_config_rk.c
 * 对 platform_config_of_rk 的具体实现.
 *
 * mali_device_driver 包含两部分 :
 *      .DP : platform_dependent_part_in_mdd :
 *		依赖 platform 部分,
 *		源码在 <mdd_src_dir>/platform/<platform_name>/
 *		在 mali_device_driver 内部,
 *			记为 platform_dependent_part,
 *			也被记为 platform_specific_code.
 *      .DP : common_parts_in_mdd :
 *		arm 实现的通用的部分,
 *		源码在 <mdd_src_dir>/ 下.
 *		在 mali_device_driver 内部, 记为 common_parts.
 */

/*---------------------------------------------------------------------------*/
#ifndef CONFIG_MALI_VALHALL_DEVFREQ
static inline void kbase_pm_get_dvfs_metrics(struct kbase_device *kbdev,
					     struct kbasep_pm_metrics *last,
					     struct kbasep_pm_metrics *diff)
{
}
#endif

#ifdef CONFIG_REGULATOR
static int rk_pm_enable_regulator(struct kbase_device *kbdev);
static void rk_pm_disable_regulator(struct kbase_device *kbdev);
#else
static inline int rk_pm_enable_regulator(struct kbase_device *kbdev)
{
	return 0;
}

static inline void rk_pm_disable_regulator(struct kbase_device *kbdev)
{
}
#endif

static int rk_pm_enable_clk(struct kbase_device *kbdev);

static void rk_pm_disable_clk(struct kbase_device *kbdev);

static int kbase_platform_rk_create_sysfs_files(struct device *dev);

static void kbase_platform_rk_remove_sysfs_files(struct device *dev);

/*---------------------------------------------------------------------------*/

static void rk_pm_power_off_delay_work(struct work_struct *work)
{
	struct rk_context *platform =
		container_of(to_delayed_work(work), struct rk_context, work);
	struct kbase_device *kbdev = platform->kbdev;
	struct rockchip_opp_info *opp_info = &kbdev->opp_info;

	mutex_lock(&platform->lock);

	if (!platform->is_powered) {
		D("mali_dev is already powered off.");
		mutex_unlock(&platform->lock);
		return;
	}

	rockchip_opp_dvfs_lock(opp_info);
	if (pm_runtime_enabled(kbdev->dev)) {
		D("to put_sync_suspend mali_dev.");
		pm_runtime_put_sync_suspend(kbdev->dev);
	}
	rockchip_opp_dvfs_unlock(opp_info);

	rk_pm_disable_clk(kbdev);

	if (pm_runtime_suspended(kbdev->dev)) {
		rk_pm_disable_regulator(kbdev);
		platform->is_regulator_on = false;
	}

	platform->is_powered = false;
	wake_unlock(&platform->wake_lock);

	mutex_unlock(&platform->lock);
}

static int kbase_platform_rk_init(struct kbase_device *kbdev)
{
	int ret = 0;
	struct rk_context *platform;

	platform = kzalloc(sizeof(*platform), GFP_KERNEL);
	if (!platform) {
		E("err.");
		return -ENOMEM;
	}

	platform->is_powered = false;
	platform->kbdev = kbdev;

	platform->delay_ms = 200;
	if (of_property_read_u32(kbdev->dev->of_node, "power-off-delay-ms",
				 &platform->delay_ms))
		W("power-off-delay-ms not available.");

	platform->power_off_wq = create_freezable_workqueue("gpu_power_off_wq");
	if (!platform->power_off_wq) {
		E("couldn't create workqueue");
		ret = -ENOMEM;
		goto err_wq;
	}
	INIT_DEFERRABLE_WORK(&platform->work, rk_pm_power_off_delay_work);

	wake_lock_init(&platform->wake_lock, WAKE_LOCK_SUSPEND, "gpu");

	platform->utilisation_period = DEFAULT_UTILISATION_PERIOD_IN_MS;

	ret = kbase_platform_rk_create_sysfs_files(kbdev->dev);
	if (ret) {
		E("fail to create sysfs_files. ret = %d.", ret);
		goto err_sysfs_files;
	}

	kbdev->platform_context = (void *)platform;
	pm_runtime_enable(kbdev->dev);

	mutex_init(&platform->lock);

	return 0;

err_sysfs_files:
	wake_lock_destroy(&platform->wake_lock);
	destroy_workqueue(platform->power_off_wq);
err_wq:
	return ret;
}

static void kbase_platform_rk_term(struct kbase_device *kbdev)
{
	struct rk_context *platform =
		(struct rk_context *)kbdev->platform_context;

	/* Run a pending power-off now rather than drop it, or the clocks and
	 * regulator stay enabled and regulator_put() warns.
	 */
	if (platform && cancel_delayed_work_sync(&platform->work))
		rk_pm_power_off_delay_work(&platform->work.work);

	pm_runtime_disable(kbdev->dev);
	kbdev->platform_context = NULL;

	if (platform) {
		/* System suspend turns the regulator on with the GPU off. */
		if (platform->is_regulator_on && pm_runtime_status_suspended(kbdev->dev)) {
			rk_pm_disable_regulator(kbdev);
			platform->is_regulator_on = false;
		}
		wake_lock_destroy(&platform->wake_lock);
		destroy_workqueue(platform->power_off_wq);
		platform->is_powered = false;
		platform->kbdev = NULL;
		kfree(platform);
	}
	kbase_platform_rk_remove_sysfs_files(kbdev->dev);
}

struct kbase_platform_funcs_conf platform_funcs = {
	.platform_init_func = &kbase_platform_rk_init,
	.platform_term_func = &kbase_platform_rk_term,
};

/*---------------------------------------------------------------------------*/

#if !IS_ENABLED(CONFIG_ROCKCHIP_OPP)
#include <linux/iopoll.h>

/* mali-dkms: on mainline the GPU "core" clock is SCMI_CLK_GPU, which TF-A
 * sources from the GPU PVTPLL at high rates. PD_GPU only enables the CRU bus
 * and core-group clocks while it powers up, and the vendor code that drops the
 * SCMI clock to POWER_DOWN_FREQ before power-off (is_scmi_clk) is only set up
 * by the Rockchip OPP BSP, so it never runs here. The devfreq suspend rate
 * doesn't help either: rk_mainline_opp_config_clks() skips that write once the
 * GPU is suspended, which it often already is. If PD_GPU goes down with the
 * clock on the PVTPLL, the next power-up fails the NIU idle release ("failed
 * to get ack on domain 'gpu'"), leaving the domain powered but its bus idled;
 * kbase ignores the failed power-on and its next register access is an SError.
 * On a ROCK 5A that was 25 of 300 power-ups; dropping the clock to 200 MHz
 * released the NIU every time, waiting longer at the old rate never did.
 *
 * gpu_clk_suspend_guard: drop the core clock to POWER_DOWN_FREQ in the runtime
 * suspend callback (PD_GPU still on) and restore it on resume, as the vendor
 * code does with is_scmi_clk. With it, 0 of 300 power-ups failed.
 */
static bool gpu_clk_suspend_guard = true;
module_param(gpu_clk_suspend_guard, bool, 0644);
MODULE_PARM_DESC(gpu_clk_suspend_guard,
		 "Drop the SCMI GPU clock to 200 MHz before runtime suspend (RK3588 mainline)");

static struct clk *rk_core_clk;

/* Last "core" rate the OPP core wrote, and the rate whose write the config_clks
 * hook skipped because the GPU was already suspended (0 if none since).
 */
static unsigned long rk_core_clk_written;
static unsigned long rk_core_clk_skipped;

/* RK3588 PMU registers for PD_GPU, see drivers/pmdomain/rockchip/pm-domains.c */
#define RK3588_PMU_PWR_CON	0x14c	/* bit 0: 1 = off, write mask in [31:16] */
#define RK3588_PMU_IDLE_REQ	0x10c	/* bit 0: NIU idle request, write mask in [31:16] */
#define RK3588_PMU_IDLE_ACK	0x118
#define RK3588_PMU_IDLE_ST	0x120
#define RK3588_PMU_REPAIR_ST	0x290	/* bit 1: 1 = PD_GPU on */
#define RK3588_PD_GPU		BIT(0)
#define RK3588_PD_GPU_REPAIR	BIT(1)
#define RK_PD_GPU_RELEASE_US	100000

static void rk_pd_gpu_dump(struct device *dev, struct regmap *pmu, const char *when)
{
	u32 pwr = 0, req = 0, ack = 0, idle = 0, repair = 0;

	regmap_read(pmu, RK3588_PMU_PWR_CON, &pwr);
	regmap_read(pmu, RK3588_PMU_IDLE_REQ, &req);
	regmap_read(pmu, RK3588_PMU_IDLE_ACK, &ack);
	regmap_read(pmu, RK3588_PMU_IDLE_ST, &idle);
	regmap_read(pmu, RK3588_PMU_REPAIR_ST, &repair);
	dev_err(dev, "PD_GPU %s: pwr_con=%#x idle_req=%#x idle_ack=%#x idle_st=%#x repair_st=%#x core_clk written=%lu skipped=%lu guard=%d\n",
		when, pwr, req, ack, idle, repair, rk_core_clk_written, rk_core_clk_skipped, gpu_clk_suspend_guard);
}

static bool rk_pd_gpu_idle_released(struct regmap *pmu)
{
	u32 ack = 0, idle = 0;

	regmap_read(pmu, RK3588_PMU_IDLE_ACK, &ack);
	regmap_read(pmu, RK3588_PMU_IDLE_ST, &idle);
	return !(ack & RK3588_PD_GPU) && !(idle & RK3588_PD_GPU);
}

static int rk_pd_gpu_release_idle(struct regmap *pmu)
{
	bool released;

	regmap_write(pmu, RK3588_PMU_IDLE_REQ, RK3588_PD_GPU << 16);
	return read_poll_timeout(rk_pd_gpu_idle_released, released, released,
				 100, RK_PD_GPU_RELEASE_US, false, pmu);
}

/* Called after pm_runtime_get_sync() failed. The pmdomain driver has left PD_GPU
 * powered with its NIU still idled, and will not retry the idle release (it
 * sees the domain on). Release it here; which step works says why it failed.
 * The domain's QoS registers are not restored on this path.
 */
static int rk_pm_recover_pd_gpu(struct kbase_device *kbdev)
{
	struct device *dev = kbdev->dev;
	struct regmap *pmu;
	u32 repair = 0;
	int err;

	pmu = syscon_regmap_lookup_by_compatible("rockchip,rk3588-pmu");
	if (IS_ERR(pmu))
		return PTR_ERR(pmu);

	rk_pd_gpu_dump(dev, pmu, "power-up failed");

	regmap_read(pmu, RK3588_PMU_REPAIR_ST, &repair);
	if (!(repair & RK3588_PD_GPU_REPAIR))
		return -EIO;

	if (!rk_pd_gpu_release_idle(pmu)) {
		dev_warn(dev, "PD_GPU recovered: idle released on retry with the clock unchanged\n");
		return 0;
	}
	rk_pd_gpu_dump(dev, pmu, "idle release retry failed");

	if (!rk_core_clk)
		return -ETIMEDOUT;
	err = clk_set_rate(rk_core_clk, POWER_DOWN_FREQ);
	if (err) {
		dev_err(dev, "failed to set core clock to %u: %d\n", POWER_DOWN_FREQ, err);
		return err;
	}
	if (!rk_pd_gpu_release_idle(pmu)) {
		dev_warn(dev, "PD_GPU recovered: idle released after dropping the core clock to %u\n",
			 POWER_DOWN_FREQ);
		return 0;
	}
	rk_pd_gpu_dump(dev, pmu, "recovery failed");
	return -ETIMEDOUT;
}

static void rk_mainline_clk_guard_off(struct kbase_device *kbdev)
{
	if (!gpu_clk_suspend_guard || !rk_core_clk)
		return;
	if (clk_set_rate(rk_core_clk, POWER_DOWN_FREQ))
		dev_err(kbdev->dev, "failed to set power down rate\n");
}

static void rk_mainline_clk_guard_on(struct kbase_device *kbdev)
{
	if (!rk_core_clk || !kbdev->current_nominal_freq)
		return;
	/* Also covers a clock dropped by rk_pm_recover_pd_gpu(). */
	if (clk_get_rate(rk_core_clk) != kbdev->current_nominal_freq &&
	    clk_set_rate(rk_core_clk, kbdev->current_nominal_freq))
		dev_err(kbdev->dev, "failed to restore clk rate\n");
}
#else
static inline int rk_pm_recover_pd_gpu(struct kbase_device *kbdev)
{
	return -ETIMEDOUT;
}

static inline void rk_mainline_clk_guard_off(struct kbase_device *kbdev)
{
}

static inline void rk_mainline_clk_guard_on(struct kbase_device *kbdev)
{
}
#endif

static __maybe_unused int rk_pm_callback_runtime_on(struct kbase_device *kbdev)
{
	struct rockchip_opp_info *opp_info = &kbdev->opp_info;
	int ret = 0;

	rk_mainline_clk_guard_on(kbdev);

	if (!kbdev->current_nominal_freq)
		return 0;

	ret = clk_bulk_prepare_enable(opp_info->nclocks,  opp_info->clocks);
	if (ret) {
		dev_err(kbdev->dev, "failed to enable opp clks\n");
		return ret;
	}
	if (opp_info->data && opp_info->data->set_read_margin)
		opp_info->data->set_read_margin(kbdev->dev, opp_info,
						opp_info->target_rm);
	if (opp_info->is_scmi_clk) {
		if (clk_set_rate(opp_info->clk, kbdev->current_nominal_freq))
			dev_err(kbdev->dev, "failed to restore clk rate\n");
	}
	clk_bulk_disable_unprepare(opp_info->nclocks, opp_info->clocks);

	return 0;
}

static __maybe_unused void rk_pm_callback_runtime_off(struct kbase_device *kbdev)
{
	struct rockchip_opp_info *opp_info = &kbdev->opp_info;

	if (opp_info->is_scmi_clk) {
		if (clk_set_rate(opp_info->clk, POWER_DOWN_FREQ))
			dev_err(kbdev->dev, "failed to set power down rate\n");
	}
	rk_mainline_clk_guard_off(kbdev);
	opp_info->current_rm = UINT_MAX;
}

static int rk_pm_callback_power_on(struct kbase_device *kbdev)
{
	int ret = 1; /* Assume GPU has been powered off */
	int err = 0;
	struct rk_context *platform = get_rk_context(kbdev);
	struct rockchip_opp_info *opp_info = &kbdev->opp_info;

	cancel_delayed_work_sync(&platform->work);

	mutex_lock(&platform->lock);

	if (platform->is_powered) {
		D("mali_device is already powered.");
		ret = 0;
		goto out;
	}

	/* we must enable vdd_gpu before pd_gpu_in_chip. */
	if (!platform->is_regulator_on) {
		err = rk_pm_enable_regulator(kbdev);
		if (err) {
			E("fail to enable regulator, err : %d.", err);
			ret = err;
			goto out;
		}
		platform->is_regulator_on = true;
	}

	err = rk_pm_enable_clk(kbdev);
	if (err) {
		E("failed to enable clk: %d", err);
		ret = err;
		goto out;
	}

	rockchip_opp_dvfs_lock(opp_info);
	/* 若 mali_dev 的 runtime_pm 是 enabled 的, 则... */
	if (pm_runtime_enabled(kbdev->dev)) {
		D("to resume mali_dev syncly.");
		/* 对 pd_in_chip 的 on 操作,
		 * 将在 pm_domain 的 runtime_pm_callbacks 中完成.
		 */
		err = pm_runtime_get_sync(kbdev->dev);
		if (err < 0) {
			/* A failed resume leaves the usage count raised and
			 * power.runtime_error set; drop the count, and reset the
			 * status only to retry once PD_GPU has been recovered.
			 */
			pm_runtime_put_noidle(kbdev->dev);
			if (!rk_pm_recover_pd_gpu(kbdev)) {
				pm_runtime_set_suspended(kbdev->dev);
				err = pm_runtime_get_sync(kbdev->dev);
				if (err < 0)
					pm_runtime_put_noidle(kbdev->dev);
			}
		}
		if (err < 0) {
			rockchip_opp_dvfs_unlock(opp_info);
			E("failed to runtime resume device: %d.", err);
			ret = err;
			goto out;
		} else if (err == 1) { /* runtime_pm_status is still active */
			D("chip has NOT been powered off, no need to re-init.");
			ret = 0;
		}
	}
	rockchip_opp_dvfs_unlock(opp_info);

	platform->is_powered = true;
	wake_lock(&platform->wake_lock);

out:
	mutex_unlock(&platform->lock);
	return ret;
}

static void rk_pm_callback_power_off(struct kbase_device *kbdev)
{
	struct rk_context *platform = get_rk_context(kbdev);

	D("enter");

	queue_delayed_work(platform->power_off_wq, &platform->work,
			   msecs_to_jiffies(platform->delay_ms));
}

static __maybe_unused int rk_kbase_device_runtime_init(struct kbase_device *kbdev)
{
	return 0;
}

static __maybe_unused void rk_kbase_device_runtime_disable(struct kbase_device *kbdev)
{
}

struct kbase_pm_callback_conf pm_callbacks = {
	.power_on_callback = rk_pm_callback_power_on,
	.power_off_callback = rk_pm_callback_power_off,
	.power_runtime_init_callback = pm_ptr(rk_kbase_device_runtime_init),
	.power_runtime_term_callback = pm_ptr(rk_kbase_device_runtime_disable),
	.power_runtime_on_callback = pm_ptr(rk_pm_callback_runtime_on),
	.power_runtime_off_callback = pm_ptr(rk_pm_callback_runtime_off),
};

/*---------------------------------------------------------------------------*/

#ifdef CONFIG_REGULATOR
static int rk_pm_enable_regulator(struct kbase_device *kbdev)
{
	int ret = 0;
	unsigned int i;

	for (i = 0; i < kbdev->nr_regulators; i++) {
		struct regulator *regulator = kbdev->regulators[i];
		if (!regulator) {
			W("no mali regulator control, no need to enable.");
			goto EXIT;
		}

		D("to enable regulator.");
		ret = regulator_enable(regulator);
		if (ret) {
			E("fail to enable regulator, ret : %d.", ret);
			goto EXIT;
		}
	}

EXIT:
	return ret;
}

static void rk_pm_disable_regulator(struct kbase_device *kbdev)
{
	unsigned int i;

	for (i = 0; i < kbdev->nr_regulators; i++) {
		struct regulator *regulator = kbdev->regulators[i];

		if (!regulator) {
			W("no mali regulator control, no need to disable.");
			return;
		}

		D("to disable regulator.");
		regulator_disable(regulator);
	}
}
#endif

static int rk_pm_enable_clk(struct kbase_device *kbdev)
{
	int err = 0;
	unsigned int i;

	for (i = 0; i < kbdev->nr_clocks; i++) {
		struct clk *clock = kbdev->clocks[i];

		if (!clock) {
			W("no mali clock control, no need to enable.");
		} else {
			D("to enable clk.");
			err = clk_enable(clock);
			if (err)
				E("failed to enable clk: %d.", err);
		}
	}

	return err;
}

static void rk_pm_disable_clk(struct kbase_device *kbdev)
{
	unsigned int i;

	for (i = 0; i < kbdev->nr_clocks; i++) {
		struct clk *clock = kbdev->clocks[i];

		if (!clock) {
			W("no mali clock control, no need to disable.");
		} else {
			D("to disable clk.");
			clk_disable(clock);
		}
	}
}

/*---------------------------------------------------------------------------*/

static ssize_t utilisation_period_show(struct device *dev,
				       struct device_attribute *attr,
				       char *buf)
{
	struct kbase_device *kbdev = dev_get_drvdata(dev);
	struct rk_context *platform = get_rk_context(kbdev);
	ssize_t ret = 0;

	ret += snprintf(buf, PAGE_SIZE, "%u\n", platform->utilisation_period);

	return ret;
}

static ssize_t utilisation_period_store(struct device *dev,
					struct device_attribute *attr,
					const char *buf,
					size_t count)
{
	struct kbase_device *kbdev = dev_get_drvdata(dev);
	struct rk_context *platform = get_rk_context(kbdev);
	int ret = 0;

	ret = kstrtouint(buf, 0, &platform->utilisation_period);
	if (ret) {
		E("invalid input period : %s.", buf);
		return ret;
	}
	D("set utilisation_period to '%d'.", platform->utilisation_period);

	return count;
}

static ssize_t utilisation_show(struct device *dev,
				struct device_attribute *attr,
				char *buf)
{
	struct kbase_device *kbdev = dev_get_drvdata(dev);
	struct rk_context *platform = get_rk_context(kbdev);
	ssize_t ret = 0;
	unsigned long period_in_us = platform->utilisation_period * 1000;
	u32 utilisation;
	struct kbasep_pm_metrics metrics_when_start;
	struct kbasep_pm_metrics metrics_diff = {}; /* between start and end. */
	u32 total_time = 0;
	u32 busy_time = 0;

	/* get current metrics data. */
	kbase_pm_get_dvfs_metrics(kbdev, &metrics_when_start, &metrics_diff);
	/* sleep for 'period_in_us'. */
	usleep_range(period_in_us, period_in_us + 100);
	/* get metrics data between start and end. */
	kbase_pm_get_dvfs_metrics(kbdev, &metrics_when_start, &metrics_diff);

	total_time = metrics_diff.time_busy + metrics_diff.time_idle;
	busy_time = metrics_diff.time_busy;
	D("total_time : %u, busy_time : %u.", total_time, busy_time);

	utilisation = busy_time * 100 / total_time;
	ret += snprintf(buf, PAGE_SIZE, "%d\n", utilisation);

	return ret;
}

static DEVICE_ATTR_RW(utilisation_period);
static DEVICE_ATTR_RO(utilisation);

static int kbase_platform_rk_create_sysfs_files(struct device *dev)
{
	int ret = 0;

	ret = device_create_file(dev, &dev_attr_utilisation_period);
	if (ret) {
		E("fail to create sysfs file 'utilisation_period'.");
		goto out;
	}

	ret = device_create_file(dev, &dev_attr_utilisation);
	if (ret) {
		E("fail to create sysfs file 'utilisation'.");
		goto remove_utilisation_period;
	}

	return 0;

remove_utilisation_period:
	device_remove_file(dev, &dev_attr_utilisation_period);
out:
	return ret;
}

static void kbase_platform_rk_remove_sysfs_files(struct device *dev)
{
	device_remove_file(dev, &dev_attr_utilisation_period);
	device_remove_file(dev, &dev_attr_utilisation);
}

#if IS_ENABLED(CONFIG_ROCKCHIP_OPP) /* vendor OPP-select helpers; mainline path is below */
static int rk3576_gpu_set_read_margin(struct device *dev,
				      struct rockchip_opp_info *opp_info,
				      u32 rm)
{
	if (!opp_info->grf || !opp_info->volt_rm_tbl)
		return 0;
	if (rm == opp_info->current_rm || rm == UINT_MAX)
		return 0;

	dev_dbg(dev, "set rm to %d\n", rm);
	regmap_write(opp_info->grf, 0x3c, 0x001c0000 | (rm << 2));
	regmap_write(opp_info->grf, 0x40, 0x001c0000 | (rm << 2));
	regmap_write(opp_info->grf, 0x48, 0x001c0000 | (rm << 2));

	opp_info->current_rm = rm;

	return 0;
}

static int rk3588_gpu_get_soc_info(struct device *dev, struct device_node *np,
			       int *bin, int *process)
{
	int ret = 0;
	u8 value = 0;

	if (!bin)
		return 0;

	if (of_property_match_string(np, "nvmem-cell-names",
				     "specification_serial_number") >= 0) {
		ret = rockchip_nvmem_cell_read_u8(np,
						  "specification_serial_number",
						  &value);
		if (ret) {
			dev_err(dev,
				"Failed to get specification_serial_number\n");
			return ret;
		}
		/* RK3588M */
		if (value == 0xd)
			*bin = 1;
		/* RK3588J */
		else if (value == 0xa)
			*bin = 2;
	}
	if (*bin < 0)
		*bin = 0;
	dev_info(dev, "bin=%d\n", *bin);

	return ret;
}

static int rk3588_gpu_set_soc_info(struct device *dev, struct device_node *np,
				   struct rockchip_opp_info *opp_info)
{
	int bin = opp_info->bin;

	if (opp_info->volt_sel < 0)
		return 0;
	if (bin < 0)
		bin = 0;

	if (!of_property_read_bool(np, "rockchip,supported-hw"))
		return 0;

	/* SoC Version */
	opp_info->supported_hw[0] = BIT(bin);
	/* Speed Grade */
	opp_info->supported_hw[1] = BIT(opp_info->volt_sel);

	return 0;
}

static int rk3588_gpu_set_read_margin(struct device *dev,
				      struct rockchip_opp_info *opp_info,
				      u32 rm)
{
	int ret = 0;
	u32 val;

	if (!opp_info->grf || !opp_info->volt_rm_tbl)
		return 0;
	if (rm == opp_info->current_rm || rm == UINT_MAX)
		return 0;

	dev_dbg(dev, "set rm to %d\n", rm);

	ret = regmap_read(opp_info->grf, 0x24, &val);
	if (ret < 0) {
		dev_err(dev, "failed to get rm from 0x24\n");
		return ret;
	}
	val &= ~0x1c;
	regmap_write(opp_info->grf, 0x24, val | (rm << 2));

	ret = regmap_read(opp_info->grf, 0x28, &val);
	if (ret < 0) {
		dev_err(dev, "failed to get rm from 0x28\n");
		return ret;
	}
	val &= ~0x1c;
	regmap_write(opp_info->grf, 0x28, val | (rm << 2));

	opp_info->current_rm = rm;

	return 0;
}

static int gpu_opp_config_regulators(struct device *dev,
				     struct dev_pm_opp *old_opp,
				     struct dev_pm_opp *new_opp,
				     struct regulator **regulators,
				     unsigned int count)
{
	struct kbase_device *kbdev = dev_get_drvdata(dev);

	return rockchip_opp_config_regulators(dev, old_opp, new_opp, regulators,
					      count, &kbdev->opp_info);
}

static int gpu_opp_config_clks(struct device *dev, struct opp_table *opp_table,
			       struct dev_pm_opp *opp, void *data,
			       bool scaling_down)
{
	struct kbase_device *kbdev = dev_get_drvdata(dev);

	return rockchip_opp_config_clks(dev, opp_table, opp, data, scaling_down,
					&kbdev->opp_info);
}

static const struct rockchip_opp_data rk3576_gpu_opp_data = {
	.set_read_margin = rk3576_gpu_set_read_margin,
	.set_soc_info = rockchip_opp_set_low_length,
	.config_regulators = gpu_opp_config_regulators,
	.config_clks = gpu_opp_config_clks,
};

static const struct rockchip_opp_data rk3588_gpu_opp_data = {
	.get_soc_info = rk3588_gpu_get_soc_info,
	.set_soc_info = rk3588_gpu_set_soc_info,
	.set_read_margin = rk3588_gpu_set_read_margin,
	.config_regulators = gpu_opp_config_regulators,
	.config_clks = gpu_opp_config_clks,
};

static const struct rockchip_opp_data rockchip_gpu_opp_data = {
	.config_clks = gpu_opp_config_clks,
};

static const struct of_device_id rockchip_mali_of_match[] = {
	{
		.compatible = "rockchip,rk3576",
		.data = (void *)&rk3576_gpu_opp_data,
	},
	{
		.compatible = "rockchip,rk3588",
		.data = (void *)&rk3588_gpu_opp_data,
	},
	{},
};

#endif /* CONFIG_ROCKCHIP_OPP -- end of vendor OPP-select helpers */

#if !IS_ENABLED(CONFIG_ROCKCHIP_OPP)
#include <linux/pm_opp.h>

/* mali-dkms: on RK3588 the "core" clock may be SCMI_CLK_GPU (TF-A switches it
 * onto the GPU PVTPLL for high rates). Setting its rate while the GPU is
 * runtime-suspended (CLK_GPU gated / PD_GPU off) can SError in TF-A, and kbase
 * queues devfreq_suspend_device() from its idle path, which drops to the
 * opp-suspend rate right around power-off. Skip the clock write in that case,
 * as the matching Armbian panthor patch does; the regulator is still updated
 * and devfreq_resume_device() sets the real rate once the GPU is back up.
 */
static int rk_mainline_opp_config_clks(struct device *dev, struct opp_table *opp_table,
				       struct dev_pm_opp *opp, void *data, bool scaling_down)
{
	struct kbase_device *kbdev = dev_get_drvdata(dev);
	struct devfreq *devfreq = kbdev ? kbdev->devfreq : NULL;
	int ret = 0;

	pm_runtime_get_noresume(dev);
	if (!pm_runtime_suspended(dev) || !devfreq || !devfreq->suspend_freq) {
		ret = dev_pm_opp_config_clks_simple(dev, opp_table, opp, data, scaling_down);
		if (!ret) {
			rk_core_clk_written = dev_pm_opp_get_freq(opp);
			rk_core_clk_skipped = 0;
		}
	} else {
		rk_core_clk_skipped = dev_pm_opp_get_freq(opp);
	}
	pm_runtime_put_noidle(dev);

	return ret;
}
#endif

int kbase_platform_rk_init_opp_table(struct kbase_device *kbdev)
{
#if IS_ENABLED(CONFIG_ROCKCHIP_OPP)
	struct rockchip_opp_info *info = &kbdev->opp_info;

	info->data = &rockchip_gpu_opp_data;
	rockchip_get_opp_data(rockchip_mali_of_match, &kbdev->opp_info);

	return rockchip_init_opp_table(kbdev->dev, &kbdev->opp_info, "clk_mali", "mali");
#else
	/* mali-dkms: mainline kernels have no Rockchip OPP-select BSP (the helpers
	 * above compile out). Load the standard operating-points-v2 table from DT so
	 * kbase devfreq gets a frequency table and DVFS works.
	 *
	 * rockchip_init_opp_table() is what normally hands the OPP core the clock
	 * and "mali" supply; without it dev_pm_opp_set_rate() only changes the
	 * clock and vdd_gpu stays at its boot voltage (too low for the upper OPPs,
	 * which on the PVTPLL means a lower real frequency). Register both here.
	 */
	static const char *const clk_names[] = { "core", NULL };
	static const char *const reg_names[] = { "mali", NULL };
	struct dev_pm_opp_config config = {
		.clk_names = clk_names,
		.config_clks = rk_mainline_opp_config_clks,
		.regulator_names = reg_names,
	};
	int err;

	err = devm_pm_opp_set_config(kbdev->dev, &config);
	if (err)
		return err;

	rk_core_clk = devm_clk_get(kbdev->dev, "core");
	if (IS_ERR(rk_core_clk)) {
		dev_warn(kbdev->dev, "no core clock for the suspend guard: %ld\n",
			 PTR_ERR(rk_core_clk));
		rk_core_clk = NULL;
	}

	return dev_pm_opp_of_add_table(kbdev->dev);
#endif
}

void kbase_platform_rk_uninit_opp_table(struct kbase_device *kbdev)
{
#if IS_ENABLED(CONFIG_ROCKCHIP_OPP)
	rockchip_uninit_opp_table(kbdev->dev, &kbdev->opp_info);
#else
	dev_pm_opp_of_remove_table(kbdev->dev);
#endif
}

int kbase_platform_rk_enable_regulator(struct kbase_device *kbdev)
{
	struct rk_context *platform = get_rk_context(kbdev);
	int err = 0;

	if (!platform->is_regulator_on) {
		err = rk_pm_enable_regulator(kbdev);
		if (err) {
			E("fail to enable regulator, err : %d.", err);
			return err;
		}
		platform->is_regulator_on = true;
	}

	return 0;
}

/*---------------------------------------------------------------------------*/

static void *enumerate_gpu_clk(struct kbase_device *kbdev,
		unsigned int index)
{
	if (index >= kbdev->nr_clocks)
		return NULL;

	return kbdev->clocks[index];
}

static unsigned long get_gpu_clk_rate(struct kbase_device *kbdev,
		void *gpu_clk_handle)
{
	return clk_get_rate((struct clk *)gpu_clk_handle);
}

static int gpu_clk_notifier_register(struct kbase_device *kbdev,
		void *gpu_clk_handle, struct notifier_block *nb)
{
	compiletime_assert(offsetof(struct clk_notifier_data, clk) ==
		offsetof(struct kbase_gpu_clk_notifier_data, gpu_clk_handle),
		"mismatch in the offset of clk member");

	compiletime_assert(sizeof(((struct clk_notifier_data *)0)->clk) ==
	     sizeof(((struct kbase_gpu_clk_notifier_data *)0)->gpu_clk_handle),
	     "mismatch in the size of clk member");

	return clk_notifier_register((struct clk *)gpu_clk_handle, nb);
}

static void gpu_clk_notifier_unregister(struct kbase_device *kbdev,
		void *gpu_clk_handle, struct notifier_block *nb)
{
	clk_notifier_unregister((struct clk *)gpu_clk_handle, nb);
}

struct kbase_clk_rate_trace_op_conf clk_rate_trace_ops = {
	.get_gpu_clk_rate = get_gpu_clk_rate,
	.enumerate_gpu_clk = enumerate_gpu_clk,
	.gpu_clk_notifier_register = gpu_clk_notifier_register,
	.gpu_clk_notifier_unregister = gpu_clk_notifier_unregister,
};
