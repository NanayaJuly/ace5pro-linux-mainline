// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2013 Red Hat
 * Author: Rob Clark <robdclark@gmail.com>
 */

#include "msm_gpu.h"
#include "msm_gpu_trace.h"

#include <linux/devfreq.h>
#include <linux/devfreq_cooling.h>
#include <linux/firmware/qcom/qcom_scm.h>
#include <linux/math64.h>
#include <linux/units.h>

void devfreq_get_freq_range(struct devfreq *devfreq, unsigned long *min_freq,
			    unsigned long *max_freq);

/*
 * Power Management:
 */

static int msm_devfreq_target(struct device *dev, unsigned long *freq,
		u32 flags)
{
	struct msm_gpu *gpu = dev_to_gpu(dev);
	struct msm_gpu_devfreq *df = &gpu->devfreq;
	struct dev_pm_opp *opp;

	/*
	 * The custom target callback overrides the governor's choice after
	 * devfreq core has applied its limits, so enforce the devfreq/thermal
	 * frequency range here again.
	 */
	if (df->devfreq) {
		unsigned long min_freq, max_freq;

		devfreq_get_freq_range(df->devfreq, &min_freq, &max_freq);
		*freq = clamp(*freq, min_freq, max_freq);
	}

	/*
	 * Note that devfreq_recommended_opp() can modify the freq
	 * to something that actually is in the opp table:
	 */
	opp = devfreq_recommended_opp(dev, freq, flags);
	if (IS_ERR(opp))
		return PTR_ERR(opp);

	trace_msm_gpu_freq_change(dev_pm_opp_get_freq(opp));

	/*
	 * If the GPU is idle, devfreq is not aware, so just stash
	 * the new target freq (to use when we return to active)
	 */
	if (df->idle_freq) {
		df->idle_freq = *freq;
		dev_pm_opp_put(opp);
		return 0;
	}

	if (gpu->funcs->gpu_set_freq) {
		mutex_lock(&df->lock);
		gpu->funcs->gpu_set_freq(gpu, opp, df->suspended);
		mutex_unlock(&df->lock);
	} else {
		dev_pm_opp_set_rate(dev, *freq);
	}

	dev_pm_opp_put(opp);

	return 0;
}

static unsigned long get_freq(struct msm_gpu *gpu)
{
	struct msm_gpu_devfreq *df = &gpu->devfreq;

	/*
	 * If the GPU is idle, use the shadow/saved freq to avoid
	 * confusing devfreq (which is unaware that we are switching
	 * to lowest freq until the device is active again)
	 */
	if (df->idle_freq)
		return df->idle_freq;

	if (gpu->funcs->gpu_get_freq)
		return gpu->funcs->gpu_get_freq(gpu);

	return clk_get_rate(gpu->core_clk);
}

/*
 * Downstream msm-adreno-tz governor algorithm: accumulate busy/total time
 * and ask the stock TrustZone DCVS service for a power-level delta.
 */
#define MSM_TZ_FLOOR_US		5000
#define MSM_TZ_MIN_BUSY_US	1000
#define MSM_TZ_CEILING_US	50000

static int msm_adreno_tz_update(struct msm_gpu *gpu, unsigned long *freq)
{
	struct msm_gpu_devfreq *df = &gpu->devfreq;
	struct devfreq_dev_status *stats = &df->devfreq->last_status;
	s64 busy;
	int level, val;
	u32 i;

	if (!df->tz_tried) {
		u32 count = df->devfreq->max_state;
		u32 table[33] = { };
		int version = 0;
		int ret = -EINVAL;

		df->tz_tried = true;
		if (count && count <= ARRAY_SIZE(df->tz_freqs)) {
			/* Stock KGSL/TZ table order: level 0 is the fastest OPP. */
			for (i = 0; i < count; i++)
				df->tz_freqs[i] =
					df->devfreq->freq_table[count - 1 - i];
			table[0] = count;
			for (i = 0; i < count; i++)
				table[i + 1] = df->tz_freqs[i];

			if (qcom_scm_dcvs_core_available())
				ret = qcom_scm_dcvs_init_v2(table, sizeof(table),
							    &version);
			if (!ret && version <= 0) {
				df->tz_nlevels = count;
				df->tz_mod_percent = 100;
				df->tz_disable_busy_time_burst = false;
				df->tz_ready = true;
				dev_info(&gpu->pdev->dev,
					 "msm-adreno-tz: TZ DCVS initialized (%u levels, version %d)\n",
					 count, version);
			} else {
				dev_info(&gpu->pdev->dev,
					 "msm-adreno-tz: TZ DCVS unavailable (%d, version %d), falling back to simple_ondemand\n",
					 ret, version);
			}
		}
	}

	if (!df->tz_ready)
		return -ENODEV;

	*freq = stats->current_frequency;
	if (!stats->total_time)
		return 0;

	busy = stats->busy_time * df->tz_mod_percent;
	do_div(busy, 100);
	if (busy > stats->total_time)
		busy = stats->total_time;

	df->tz_total_time += stats->total_time;
	df->tz_busy_time += busy;

	if (df->tz_total_time < MSM_TZ_FLOOR_US ||
	    df->tz_busy_time < MSM_TZ_MIN_BUSY_US)
		return 0;

	level = -1;
	for (i = 0; i < df->tz_nlevels; i++) {
		if (df->tz_freqs[i] == stats->current_frequency) {
			level = i;
			break;
		}
	}
	if (level < 0)
		return 0;

	if (!df->tz_disable_busy_time_burst &&
	    df->tz_busy_time > MSM_TZ_CEILING_US)
		val = -level;
	else
		val = qcom_scm_dcvs_update_v2(level, df->tz_total_time,
					      df->tz_busy_time);

	df->tz_total_time = 0;
	df->tz_busy_time = 0;

	if (val) {
		level += val;
		level = clamp(level, 0, (int)df->tz_nlevels - 1);
	}
	*freq = df->tz_freqs[level];
	return 0;
}

static int msm_devfreq_simple_fallback(struct device *dev,
		unsigned long *freq, u32 flags)
{
	struct msm_gpu *gpu = dev_to_gpu(dev);
	struct msm_gpu_devfreq *df = &gpu->devfreq;
	struct devfreq_dev_status *stat = &df->devfreq->last_status;
	unsigned int upthreshold = 80, downdifferential = 5;
	unsigned long long a, b;

	if (!stat->total_time || !stat->current_frequency) {
		*freq = df->devfreq->scaling_max_freq;
		return msm_devfreq_target(dev, freq, flags);
	}

	if (stat->busy_time * 100 > stat->total_time * upthreshold) {
		*freq = df->devfreq->scaling_max_freq;
		return msm_devfreq_target(dev, freq, flags);
	}

	if (stat->busy_time * 100 >
	    stat->total_time * (upthreshold - downdifferential)) {
		*freq = stat->current_frequency;
		return msm_devfreq_target(dev, freq, flags);
	}

	a = stat->busy_time;
	a *= stat->current_frequency;
	b = div_u64(a, stat->total_time);
	b *= 100;
	b = div_u64(b, upthreshold - downdifferential / 2);
	*freq = (unsigned long)b;
	return msm_devfreq_target(dev, freq, flags);
}

static int msm_devfreq_governor_target(struct device *dev, unsigned long *freq,
		u32 flags)
{
	struct msm_gpu *gpu = dev_to_gpu(dev);

	if (!msm_adreno_tz_update(gpu, freq))
		return msm_devfreq_target(dev, freq, flags);

	return msm_devfreq_simple_fallback(dev, freq, flags);
}

static struct devfreq_dev_profile msm_devfreq_profile;

static int msm_devfreq_get_dev_status(struct device *dev,
		struct devfreq_dev_status *status)
{
	struct msm_gpu *gpu = dev_to_gpu(dev);
	struct msm_gpu_devfreq *df = &gpu->devfreq;
	u64 busy_cycles, busy_time;
	unsigned long sample_rate;
	ktime_t time;
	s64 elapsed;

	mutex_lock(&df->lock);

	status->current_frequency = get_freq(gpu);
	time = ktime_get();
	elapsed = ktime_us_delta(time, df->time);

	status->total_time = elapsed;
	df->time = time;
	df->active_sample = status->total_time && !df->suspended &&
			    !df->idle_freq && READ_ONCE(gpu->active_submits);

	if (df->suspended) {
		mutex_unlock(&df->lock);
		status->busy_time = 0;
		return 0;
	}

	busy_cycles = gpu->funcs->gpu_busy(gpu, &sample_rate);
	busy_time = busy_cycles - df->busy_cycles;
	df->busy_cycles = busy_cycles;

	busy_time *= USEC_PER_SEC;
	busy_time = div64_ul(busy_time, sample_rate);
	if (WARN_ON(busy_time > ~0LU))
		busy_time = ~0LU;

	status->busy_time = busy_time;
	df->window_total = status->total_time;
	df->window_busy = status->busy_time;

	mutex_unlock(&df->lock);

	return 0;
}

static int msm_devfreq_get_cur_freq(struct device *dev, unsigned long *freq)
{
	*freq = get_freq(dev_to_gpu(dev));

	return 0;
}

#define MSM_DEVFREQ_POLLING_MS 10

static struct devfreq_dev_profile msm_devfreq_profile = {
	.timer = DEVFREQ_TIMER_DELAYED,
	.polling_ms = MSM_DEVFREQ_POLLING_MS,
	.target = msm_devfreq_governor_target,
	.get_dev_status = msm_devfreq_get_dev_status,
	.get_cur_freq = msm_devfreq_get_cur_freq,
};

static void msm_devfreq_boost_work(struct kthread_work *work);
static void msm_devfreq_idle_work(struct kthread_work *work);

static bool has_devfreq(struct msm_gpu *gpu)
{
	struct msm_gpu_devfreq *df = &gpu->devfreq;
	return !!df->devfreq;
}

void msm_devfreq_init(struct msm_gpu *gpu)
{
	struct msm_gpu_devfreq *df = &gpu->devfreq;
	struct msm_drm_private *priv = gpu->dev->dev_private;
	int ret;

	/* We need target support to do devfreq */
	if (!gpu->funcs->gpu_busy)
		return;

	/*
	 * Setup default values for simple_ondemand governor tuning.
	 * Upstream throttles up at 50% load for the double-buffer case,
	 * where a client stalled on vblank looks half busy. That holds the
	 * GPU near its top clock whenever it is about half busy: a game at
	 * 60 fps on a Kaanapali Adreno ran at 1.15 GHz and 44% busy where
	 * 584 MHz and 76% busy kept every frame, and the phone drew 1.8 W
	 * more. A frame late for its deadline still raises the clock
	 * (msm_fence_set_deadline), so aim for 75-80% busy instead. At
	 * 80-85% the same game ran at 554 MHz, its rise capped
	 * (msm_devfreq_governor_target), and missed more than twice the
	 * frames: a heavier frame found no room.
	 */
	priv->gpu_devfreq_config.upthreshold = 80;
	priv->gpu_devfreq_config.downdifferential = 5;

	/*
	 * The stock msm-adreno-tz TZ algorithm does not lower the clock while
	 * the GPU is completely idle (busy < MIN_BUSY). Stock KGSL handles
	 * that with its idle timer; enable the mainline equivalent for this
	 * GPU so an idle GPU drops back to the lowest OPP.
	 */
	priv->gpu_clamp_to_idle = true;

	mutex_init(&df->lock);
	df->suspended = true;

	ret = dev_pm_qos_add_request(&gpu->pdev->dev, &df->boost_freq,
				     DEV_PM_QOS_MIN_FREQUENCY, 0);
	if (ret < 0) {
		DRM_DEV_ERROR(&gpu->pdev->dev, "Couldn't initialize QoS\n");
		return;
	}

	/* Stock qcom,initial-pwrlevel points every speed bin at 222 MHz. */
	msm_devfreq_profile.initial_freq = 222000000;
	msm_devfreq_profile.polling_ms = df->polling_ms ?: MSM_DEVFREQ_POLLING_MS;

	/*
	 * Don't set the freq_table or max_state and let devfreq build the table
	 * from OPP
	 * After a deferred probe, these may have be left to non-zero values,
	 * so set them back to zero before creating the devfreq device
	 */
	msm_devfreq_profile.freq_table = NULL;
	msm_devfreq_profile.max_state = 0;

	df->devfreq = devm_devfreq_add_device(&gpu->pdev->dev,
			&msm_devfreq_profile, DEVFREQ_GOV_SIMPLE_ONDEMAND,
			&priv->gpu_devfreq_config);

	if (IS_ERR(df->devfreq)) {
		DRM_DEV_ERROR(&gpu->pdev->dev, "Couldn't initialize GPU devfreq\n");
		dev_pm_qos_remove_request(&df->boost_freq);
		df->devfreq = NULL;
		return;
	}

	devfreq_suspend_device(df->devfreq);

	/*
	 * With opp-microwatt in the GPU's OPP table the cooling device gets an
	 * energy model, which lets the power allocator governor budget it.
	 */
	gpu->cooling = devfreq_cooling_em_register(df->devfreq, NULL);
	if (IS_ERR(gpu->cooling)) {
		DRM_DEV_ERROR(&gpu->pdev->dev,
				"Couldn't register GPU cooling device\n");
		gpu->cooling = NULL;
	}

	msm_hrtimer_work_init(&df->boost_work, gpu->worker, msm_devfreq_boost_work,
			      CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	msm_hrtimer_work_init(&df->idle_work, gpu->worker, msm_devfreq_idle_work,
			      CLOCK_MONOTONIC, HRTIMER_MODE_REL);
}

static void cancel_idle_work(struct msm_gpu_devfreq *df)
{
	hrtimer_cancel(&df->idle_work.timer);
	kthread_cancel_work_sync(&df->idle_work.work);
}

static void cancel_boost_work(struct msm_gpu_devfreq *df)
{
	hrtimer_cancel(&df->boost_work.timer);
	kthread_cancel_work_sync(&df->boost_work.work);
}

void msm_devfreq_cleanup(struct msm_gpu *gpu)
{
	struct msm_gpu_devfreq *df = &gpu->devfreq;

	if (!has_devfreq(gpu))
		return;

	cancel_idle_work(df);
	cancel_boost_work(df);

	devfreq_cooling_unregister(gpu->cooling);
	dev_pm_qos_remove_request(&df->boost_freq);
	devm_devfreq_remove_device(&gpu->pdev->dev, df->devfreq);
	df->devfreq = NULL;
}

void msm_devfreq_resume(struct msm_gpu *gpu)
{
	struct msm_gpu_devfreq *df = &gpu->devfreq;
	unsigned long sample_rate;

	if (!has_devfreq(gpu))
		return;

	mutex_lock(&df->lock);
	df->busy_cycles = gpu->funcs->gpu_busy(gpu, &sample_rate);
	df->time = ktime_get();
	df->suspended = false;
	mutex_unlock(&df->lock);

	mutex_lock(&df->devfreq->lock);
	df->was_light = false;
	mutex_unlock(&df->devfreq->lock);

	devfreq_resume_device(df->devfreq);
}

void msm_devfreq_suspend(struct msm_gpu *gpu)
{
	struct msm_gpu_devfreq *df = &gpu->devfreq;

	if (!has_devfreq(gpu))
		return;

	mutex_lock(&df->lock);
	df->suspended = true;
	mutex_unlock(&df->lock);

	devfreq_suspend_device(df->devfreq);

	cancel_idle_work(df);
	cancel_boost_work(df);
}

static void msm_devfreq_boost_work(struct kthread_work *work)
{
	struct msm_gpu_devfreq *df = container_of(work,
			struct msm_gpu_devfreq, boost_work.work);

	dev_pm_qos_update_request(&df->boost_freq, 0);
}

void msm_devfreq_boost(struct msm_gpu *gpu, unsigned factor)
{
	struct msm_gpu_devfreq *df = &gpu->devfreq;
	uint64_t freq;

	if (!has_devfreq(gpu))
		return;

	freq = get_freq(gpu);
	freq *= factor;

	/*
	 * A nice little trap is that PM QoS operates in terms of KHz,
	 * while devfreq operates in terms of Hz:
	 */
	do_div(freq, HZ_PER_KHZ);

	dev_pm_qos_update_request(&df->boost_freq, freq);

	msm_hrtimer_queue_work(&df->boost_work,
			       ms_to_ktime(msm_devfreq_profile.polling_ms),
			       HRTIMER_MODE_REL);
}

/*
 * A fence still pending shortly before its deadline: the clock running its work
 * was not enough. Raise the floor one OPP above that clock for a polling
 * window. Doubling it sent a 645 MHz Adreno to its 1150 MHz top whenever a
 * frame ran late, and a boost doubled an already boosted clock. A frame still
 * late one step up raises it again at its own deadline.
 *
 * However a late fence from a GPU whose last polling window was under the
 * governor's keep band (upthreshold - downdifferential) was delayed by
 * submission or CPU work, not by the GPU clock: the governor itself is
 * already trying to lower the clock there, and raising the floor for ~120 Hz
 * frames walks it up to the top OPP at a few percent GPU busy and drops it
 * back whenever the frame stream pauses. Require the GPU to be in the keep
 * band in the last full polling window before stepping the clock up.
 */

void msm_devfreq_boost_step(struct msm_gpu *gpu)
{
	struct msm_gpu_devfreq *df = &gpu->devfreq;
	struct msm_drm_private *priv = gpu->dev->dev_private;
	struct devfreq_simple_ondemand_data *tuning = &priv->gpu_devfreq_config;
	struct dev_pm_opp *opp;
	unsigned long now, freq;
	u32 min_busy;
	bool busy;

	if (!has_devfreq(gpu))
		return;

	min_busy = tuning->upthreshold > tuning->downdifferential ?
		   tuning->upthreshold - tuning->downdifferential :
		   tuning->upthreshold;
	if (min_busy > 100)
		min_busy = 100;

	mutex_lock(&df->lock);
	busy = !df->suspended && df->window_total &&
	       (u64)df->window_busy * 100 >=
	       (u64)df->window_total * min_busy;
	mutex_unlock(&df->lock);
	if (!busy)
		return;

	now = get_freq(gpu);
	freq = now + 1;
	opp = dev_pm_opp_find_freq_ceil(&gpu->pdev->dev, &freq);
	if (IS_ERR(opp))
		freq = now;
	else
		dev_pm_opp_put(opp);

	dev_pm_qos_update_request(&df->boost_freq, DIV_ROUND_UP(freq, HZ_PER_KHZ));

	msm_hrtimer_queue_work(&df->boost_work,
			       ms_to_ktime(msm_devfreq_profile.polling_ms),
			       HRTIMER_MODE_REL);
}

void msm_devfreq_active(struct msm_gpu *gpu)
{
	struct msm_gpu_devfreq *df = &gpu->devfreq;
	unsigned long target_freq;

	if (!has_devfreq(gpu))
		return;

	/*
	 * Cancel any pending transition to idle frequency:
	 */
	cancel_idle_work(df);

	/*
	 * Hold devfreq lock to synchronize with get_dev_status()/
	 * target() callbacks
	 */
	mutex_lock(&df->devfreq->lock);

	target_freq = df->idle_freq;

	df->idle_freq = 0;

	/*
	 * We could have become active again before the idle work had a
	 * chance to run, in which case the df->idle_freq would have
	 * still been zero.  In this case, no need to change freq.
	 */
	if (target_freq)
		msm_devfreq_target(&gpu->pdev->dev, &target_freq, 0);

	mutex_unlock(&df->devfreq->lock);
}


static void msm_devfreq_idle_work(struct kthread_work *work)
{
	struct msm_gpu_devfreq *df = container_of(work,
			struct msm_gpu_devfreq, idle_work.work);
	struct msm_gpu *gpu = container_of(df, struct msm_gpu, devfreq);
	struct msm_drm_private *priv = gpu->dev->dev_private;
	unsigned long idle_freq, target_freq = 0;

	/*
	 * Hold devfreq lock to synchronize with get_dev_status()/
	 * target() callbacks
	 */
	mutex_lock(&df->devfreq->lock);

	idle_freq = get_freq(gpu);

	if (priv->gpu_clamp_to_idle) {
		msm_devfreq_target(&gpu->pdev->dev, &target_freq, 0);
		/*
		 * Stock KGSL drops to its lowest power level when the GPU
		 * stays idle. Keep the shadow frequency at that clamped OPP
		 * too, so a later isolated submit does not restore a stale
		 * high clock; the TZ DCVS algorithm steps up from there.
		 */
		df->idle_freq = df->devfreq->scaling_min_freq;
	} else {
		df->idle_freq = idle_freq;
	}

	mutex_unlock(&df->devfreq->lock);
}

void msm_devfreq_idle(struct msm_gpu *gpu)
{
	struct msm_gpu_devfreq *df = &gpu->devfreq;

	if (!has_devfreq(gpu))
		return;

	df->idle_time = ktime_get();

	/*
	 * Like stock KGSL's GPU idle timer, wait long enough that a stream
	 * of normal frames cancels it; only a real idle gap clamps the clock.
	 */
	msm_hrtimer_queue_work(&df->idle_work, ms_to_ktime(80),
			       HRTIMER_MODE_REL);
}
