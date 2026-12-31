/* SPDX-License-Identifier: GPL-2.0-only */
#include <linux/delay.h>
#include <linux/of_platform.h>
#include <linux/pm_qos.h>
#include <linux/power_supply.h>
#include <linux/reboot.h>
#include <linux/regulator/consumer.h>
#include <linux/thermal.h>
#include <linux/unaligned.h>
#include "ossi_ddr.h"
#include "mt6893-clocks.h"
#include "mt6893-guard.h"
#include "mt6893-atm.h"

/* The max_freq sysfs limit and the simple_ondemand governor remain active.
 * Keep the boot ceiling on new boards until the LVTS handoff is verified.
 */
static unsigned int ossi_max_mhz = 886;
module_param(ossi_max_mhz, uint, 0600);
MODULE_PARM_DESC(ossi_max_mhz, "MT6893 GPU ceiling (350..886 MHz)");

static bool ossi_ddr_boost = true;
module_param(ossi_ddr_boost, bool, 0600);
MODULE_PARM_DESC(ossi_ddr_boost, "Request DDR bandwidth for high GPU OPPs");

struct ossi_dvfs {
	struct ossi_atm atm;
	struct panfrost_devfreq *df;
	struct ossi_eemg *eemg;
	struct ossi_mfg clocks;
	struct regulator *vgpu;
	struct regulator *vsram;
	struct dev_pm_qos_request cap;
	struct delayed_work work;
	unsigned long limit;
	struct notifier_block reboot;
	bool hot, ddr_ready, stopping, pod2;
	unsigned int vgpu_now, vsram_now;
};

#include "ossi_gpufreq.h"
#include "mt6893-eemg.h"

static inline unsigned int ossi_budget_mhz(unsigned int i)
{
	return ossi_opps[i].khz / 1000;
}

static unsigned int ossi_atm_ceiling(struct ossi_dvfs *d, unsigned int mhz, int temp)
{
	struct ossi_atm *a = &d->atm;
	struct devfreq *df = d->df->devfreq;
	struct ossi_cpu_cost cpu = {};
	const struct ossi_opp *opps = ossi_opps;
	unsigned int power[OSSI_BUDGET_OPPS], i, result, cur;
	bool valid;

	/* No new budget or CPU policy references on the resume path. */
	if (!READ_ONCE(ossi_atm) || !df || d->pod2) {
		ossi_atm_reset(a);
		return mhz;
	}
	if (mhz <= 350) {
		/* Keep existing CPU cooling while the hard guard is active. */
		a->split = (struct ossi_budget){};
		return mhz;
	}
	if (temp <= 55000) {
		ossi_atm_reset(a);
		return mhz;
	}
	if (atomic_read(&df->suspend_count))
		return mhz;
	valid = ossi_cpu_sample(a, &cpu);
	if (temp < 65000 && !a->split.total_mw) {
		ossi_cpu_vote(a, NULL);
		a->load = 0;
		return mhz;
	}

	/* Read the most recent governor sample without consuming busy time.
	 * Drop both locks before updating either QoS subsystem.
	 */
	{
		guard(mutex)(&df->lock);
		const struct devfreq_dev_status *st = &df->last_status;

		cur = d->df->current_frequency / HZ_PER_MHZ;
		a->load = st->total_time ?
			div64_u64(100ULL * st->busy_time, st->total_time) : 100;
	}
	a->split.cpu_now_mw = valid ? cpu.now : 0;
	a->split.gpu_hotspot = false;
	static_assert(ARRAY_SIZE(ossi_opps) == OSSI_BUDGET_OPPS);
	{
		if (d->eemg)
			mutex_lock(&d->eemg->lock);
		if (d->eemg && d->eemg->selected &&
		    time_before(jiffies, d->eemg->expires)) {
			opps = d->eemg->table;
			a->split.gpu_hotspot = d->eemg->gpu_temp >= temp;
		}
		for (i = 0; i < ARRAY_SIZE(power); i++)
			power[i] = ossi_budget_power(opps[i].khz, opps[i].volt);
		if (d->eemg)
			mutex_unlock(&d->eemg->lock);
	}
	result = ossi_budget_limit(&a->split, mhz, temp, a->load, cur, power);
	if (valid || !a->split.cpu_mw)
		ossi_cpu_allocate(a, &cpu);
	return min(mhz, result);
}

/* One PEYM00 GPU. Export a copy, never a pointer into the device. */
static DEFINE_MUTEX(ossi_atm_status_lock);
static char ossi_atm_text[192];

static void ossi_atm_record(struct ossi_dvfs *d, int temp, int error, unsigned int delay)
{
	const struct ossi_budget *b = &d->atm.split;

	guard(mutex)(&ossi_atm_status_lock);
	scnprintf(ossi_atm_text, sizeof(ossi_atm_text),
		  "ms=%llu temp=%d error=%d hot=%d limit=%lu load=%u now=%u cpu=%u gpu=%u total=%u next=%u\n",
		  ktime_get_boottime_ns() / NSEC_PER_MSEC, temp, error, d->hot,
		  d->limit / HZ_PER_MHZ, d->atm.load, b->cpu_now_mw,
		  b->cpu_mw, b->gpu_mw, b->total_mw, delay);
}

static int ossi_atm_get(char *buf, const struct kernel_param *kp)
{
	guard(mutex)(&ossi_atm_status_lock);
	return scnprintf(buf, PAGE_SIZE, "%s", ossi_atm_text);
}

static const struct kernel_param_ops ossi_atm_ops = { .get = ossi_atm_get };
module_param_cb(ossi_atm_status, &ossi_atm_ops, NULL, 0400);

static bool ossi_rails(struct ossi_dvfs *d)
{
	return regulator_is_enabled(d->vgpu) > 0 &&
	       regulator_is_enabled(d->vsram) > 0 &&
	       regulator_get_voltage(d->vgpu) == d->vgpu_now * 10 &&
	       regulator_get_voltage(d->vsram) == d->vsram_now * 10;
}

/* The zone name lookup in this ACK does not pin its owner. Serialize
 * with the LVTS driver's unbind and use the boot limit during teardown.
 */
static int ossi_soc_temp(struct ossi_dvfs *d, int *temp)
{
	struct device_node *np __free(device_node) =
		of_find_compatible_node(NULL, NULL, "mediatek,mt6893-lvts");
	struct platform_device *pdev;
	struct thermal_zone_device *tz;
	int ret = -ENODEV;

	if (!np)
		return ret;
	pdev = of_find_device_by_node(np);
	if (!pdev)
		return ret;
	if (device_trylock(&pdev->dev)) {
		if (device_is_bound(&pdev->dev)) {
			tz = thermal_zone_get_zone_by_name("lvts-max");
			if (!IS_ERR(tz))
				ret = thermal_zone_get_temp(tz, temp);
			if (!ret)
				ossi_eemg_refresh(d->eemg, *temp >= 0 && *temp < 70000);
		}
		device_unlock(&pdev->dev);
	}
	put_device(&pdev->dev);
	return ret;
}

/* The gauge serves its cached sample. MT6893 battery throttling uses OPP 34. */
static unsigned int ossi_battery_limit(unsigned int requested)
{
	struct power_supply *psy = power_supply_get_by_name("battery");
	union power_supply_propval uv, health;

	if (!psy)
		return 350;
	if (power_supply_get_property(psy, POWER_SUPPLY_PROP_VOLTAGE_NOW, &uv) ||
	    power_supply_get_property(psy, POWER_SUPPLY_PROP_HEALTH, &health) ||
	    health.intval != POWER_SUPPLY_HEALTH_GOOD)
		requested = 350;
	else if (uv.intval < 3500000)
		requested = min(requested, ossi_opps[34].khz / 1000);
	power_supply_put(psy);
	return requested;
}

static void ossi_limit_apply(struct ossi_dvfs *d, unsigned long limit)
{
	if (limit == READ_ONCE(d->limit))
		return;

	/* The QoS notifier may call ossi_target() synchronously. */
	WRITE_ONCE(d->limit, limit);
	if (dev_pm_qos_update_request(&d->cap, limit / HZ_PER_KHZ) < 0)
		WRITE_ONCE(d->limit, OSSI_MFG_BOOT);
}

static void ossi_limit_refresh(struct ossi_dvfs *d)
{
	unsigned int ceiling = READ_ONCE(ossi_max_mhz);
	int temp = 0, ret = -ENODEV;
	unsigned int delay;
	unsigned long limit;

	/* Read temperatures outside the devfreq lock. Thermal cooling can
	 * itself call the devfreq QoS notifier under a thermal zone lock.
	 */
	if (READ_ONCE(d->stopping))
		return;
	if (ceiling > 350 && ceiling <= 886 && !READ_ONCE(d->clocks.fault)) {
		ret = ossi_soc_temp(d, &temp);
		if (!ret)
			ceiling = ossi_battery_limit(ceiling);
	}
	if (ret)
		ossi_eemg_refresh(d->eemg, false);
	ceiling = ossi_safe_mhz(ceiling, ret, temp, &d->hot);
	limit = ossi_atm_ceiling(d, ceiling, temp) * HZ_PER_MHZ;
	ossi_limit_apply(d, limit);
	ossi_eemg_retarget(d->eemg);
	delay = READ_ONCE(ossi_atm) && (temp >= 63000 || d->atm.split.total_mw) ?
		250 : 500;
	if (limit <= OSSI_MFG_BOOT)
		delay = 2000;
	ossi_atm_record(d, temp, ret, delay);
	queue_delayed_work(system_freezable_wq, &d->work, msecs_to_jiffies(delay));
}

static void ossi_limit_work(struct work_struct *work)
{
	ossi_limit_refresh(container_of(to_delayed_work(work),
					struct ossi_dvfs, work));
}

static void ossi_limit_suspend(struct ossi_dvfs *d)
{
	/* Drain self-requeue before dropping the last active temperature cap.
	 * The next reset runs at the boot ceiling until LVTS is checked again.
	 */
	cancel_delayed_work_sync(&d->work);
	ossi_atm_reset(&d->atm);
	ossi_eemg_pause(d->eemg);
	ossi_limit_apply(d, OSSI_MFG_BOOT);
	ossi_eemg_retarget(d->eemg);
	if (d->ddr_ready)
		ossi_ddr_vote(0);
}

static int ossi_reboot(struct notifier_block *nb, unsigned long action, void *data)
{
	struct ossi_dvfs *d = container_of(nb, struct ossi_dvfs, reboot);

	WRITE_ONCE(d->stopping, true);
	ossi_limit_suspend(d);
	return NOTIFY_DONE;
}

static void ossi_limit_stop(void *data)
{
	struct ossi_dvfs *d = data;

	cancel_delayed_work_sync(&d->work);
	ossi_cpu_detach(&d->atm);
	dev_pm_qos_remove_request(&d->cap);
}

/* Keep both the clock tree and the live mux readback consistent. No raw
 * register writes, no change to the inherited gate/PLL enable state.
 * On failure never return the GPU to a PLL with an unverified rate.
 */
static int ossi_change_rate(struct ossi_mfg *g, unsigned long rate,
			    unsigned long old)
{
	int ret;

	if (!ossi_mux_at(g, OSSI_PARENT_PLL) ||
	    !ossi_rate_ok(ossi_pll_rate(g), old) ||
	    !ossi_rate_ok(clk_round_rate(g->pll, rate), rate) ||
	    !(readl(g->apmixed + OSSI_MAINPLL_CON0) & BIT(0)) ||
	    clk_get_rate(g->sub) != OSSI_MFG_PARK)
		return -EIO;

	ret = clk_set_parent(g->mux, g->sub);
	if (ret || !ossi_mux_at(g, OSSI_PARENT_SUB))
		return ret ?: -EIO;

	ret = clk_set_rate(g->pll, rate);
	if (ret || !ossi_rate_ok(ossi_pll_rate(g), rate) ||
	    !ossi_rate_ok(clk_get_rate(g->pll), rate)) {
		/* Try to recover the firmware frequency while still parked. */
		if (!clk_set_rate(g->pll, OSSI_MFG_BOOT) &&
		    ossi_rate_ok(ossi_pll_rate(g), OSSI_MFG_BOOT) &&
		    ossi_mux_at(g, OSSI_PARENT_SUB))
			clk_set_parent(g->mux, g->main);
		return ret ?: -EIO;
	}

	ret = clk_set_parent(g->mux, g->main);
	if (ret || !ossi_mux_at(g, OSSI_PARENT_PLL) ||
	    !ossi_rate_ok(clk_get_rate(g->mux), rate))
		return ret ?: -EIO;
	return 0;
}

static const struct ossi_opp *ossi_find_opp(unsigned long freq, bool pod2)
{
	const unsigned int first = ARRAY_SIZE(ossi_opps) - ARRAY_SIZE(ossi_pod2);
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(ossi_opps); i++) {
		if (ossi_opps[i].khz * HZ_PER_KHZ != freq)
			continue;
		if (pod2 && i >= first)
			return &ossi_pod2[i - first];
		return &ossi_opps[i];
	}
	return NULL;
}

/* MTK v2_legacy __gpufreq_generic_commit_gpu ordering. The largest transient
 * rail difference on this segment is 250 mV, below the 300 mV limit.
 */
static int ossi_commit(struct ossi_dvfs *d, unsigned long old, unsigned long freq,
		       const struct ossi_opp *opp)
{
	int ret;

	if (freq < old) {
		ret = ossi_change_rate(&d->clocks, freq, old);
		if (ret)
			return ret;
	}
	if (!ossi_rails(d))
		return -EIO;
	ret = __gpufreq_volt_scale_gpu(d, d->vgpu_now, opp->volt, d->vsram_now, opp->vsram);
	if (ret)
		return ret;
	d->vgpu_now = opp->volt;
	d->vsram_now = opp->vsram;
	if (freq > old)
		return ossi_change_rate(&d->clocks, freq, old);
	return 0;
}

static int ossi_target(struct device *dev, struct panfrost_devfreq *df,
		       unsigned long *freq)
{
	struct ossi_dvfs *d = df->ossi;
	struct ossi_mfg *g = &d->clocks;
	const struct ossi_opp *opp;
	struct ossi_opp calibrated;
	unsigned long limit = READ_ONCE(d->limit);
	unsigned int floor = 0;
	int ret;

	if (READ_ONCE(g->fault))
		return -EIO;
	if (*freq < OSSI_MFG_BOOT || *freq > OSSI_MFG_MAX || READ_ONCE(d->stopping))
		*freq = OSSI_MFG_BOOT;
	/* A governor update can still carry the old ceiling between the
	 * board limit store and its synchronous PM QoS notification.
	 */
	else if (*freq > limit)
		*freq = ossi_find_opp(limit, d->pod2) ? limit : OSSI_MFG_BOOT;
	opp = ossi_find_opp(*freq, d->pod2);
	if (!opp)
		return -EINVAL;

	if (!d->pod2 && ossi_eemg_lookup(d->eemg, opp, &calibrated))
		opp = &calibrated;
	if (d->ddr_ready && READ_ONCE(ossi_ddr_boost) &&
	    limit > OSSI_MFG_BOOT && !READ_ONCE(d->stopping)) {
		if (opp->khz >= 800000)
			floor = 4266;
		else if (opp->khz >= 675000)
			floor = 3733;
		else
			floor = 3200;
	}
	if (floor && *freq >= df->current_frequency)
		ossi_ddr_vote(floor);
	if (*freq != df->current_frequency || d->vgpu_now != opp->volt) {
		ret = ossi_commit(d, df->current_frequency, *freq, opp);
		if (ret) {
			/* A failed downscale leaves enough voltage for the lower
			 * clock. Never retry a rise on an uncertain PMIC state.
			 */
			if (ossi_mux_at(g, OSSI_PARENT_PLL) && clk_get_rate(g->mux) > OSSI_MFG_BOOT)
				ossi_change_rate(g, OSSI_MFG_BOOT, clk_get_rate(g->mux));
			WRITE_ONCE(g->fault, true);
			df->current_frequency = clk_get_rate(g->mux);
			if (d->ddr_ready)
				ossi_ddr_vote(0);
			dev_err(dev, "GPU OPP %lu failed (%d), stopped at %lu Hz\n",
				*freq, ret, df->current_frequency);
			return ret;
		}
	}
	if (d->ddr_ready && (!floor || *freq < df->current_frequency))
		ossi_ddr_vote(floor);
	return 0;
}

int mt6893_gpu_prepare(struct device *dev, struct panfrost_devfreq *df)
{
	struct ossi_dvfs *d;
	int ret;

	d = devm_kzalloc(dev, sizeof(*d), GFP_KERNEL);
	if (!d)
		return -ENOMEM;
	ret = ossi_get_clocks(dev, &d->clocks);
	if (ret)
		return ret;
	d->vgpu = devm_regulator_get_optional(dev, "vgpu");
	if (IS_ERR(d->vgpu))
		return PTR_ERR(d->vgpu);
	d->vsram = devm_regulator_get_optional(dev, "vsram");
	if (IS_ERR(d->vsram))
		return PTR_ERR(d->vsram);
	d->vgpu_now = 75000;
	d->vsram_now = 75000;
	if (!ossi_rails(d))
		return -ENODEV;
	df->ossi = d;
	return 0;
}

/* Use the same read-only LK copy as the CPU bin driver. Never access the
 * fuse controller, write a replacement DT table or assume a missing cell
 * is a valid bin. EEMG INIT02 calibration is separate from this adjustment.
 */
static bool ossi_use_pod2(struct device *dev, bool *nominal)
{
	struct device_node *np __free(device_node) =
		of_find_compatible_node(NULL, NULL, "mediatek,gpufreq");
	static const char * const names[] = { "efuse_segment_cell", "efuse_pod19" };
	static const u32 offsets[] = { 0x78, 0x114 };
	u32 values[ARRAY_SIZE(names)], reg[2], words;
	const u8 *atag;
	int i, len;

	if (!np || !of_chosen)
		goto fallback;
	atag = of_get_property(of_chosen, "atag,devinfo", &len);
	if (!atag || len < 4)
		goto fallback;
	words = get_unaligned_le32(atag);
	if (words > (len - 4) / 4)
		goto fallback;
	for (i = 0; i < ARRAY_SIZE(names); i++) {
		int idx = of_property_match_string(np, "nvmem-cell-names", names[i]);
		struct device_node *cell __free(device_node) =
			idx < 0 ? NULL : of_parse_phandle(np, "nvmem-cells", idx);

		if (!cell || !of_device_is_compatible(cell->parent, "mediatek,devinfo") ||
		    of_property_read_u32_array(cell, "reg", reg, 2) ||
		    reg[0] != offsets[i] || reg[1] != 4 || reg[0] / 4 >= words)
			goto fallback;
		values[i] = get_unaligned_le32(atag + 4 + reg[0]);
	}
	if ((values[0] & 0xff) != 0x40)
		goto fallback;
	*nominal = !((values[1] >> 4) & 3);
	dev_info(dev, "MT6893 GPU bin: %s\n",
		 ((values[1] >> 4) & 3) == 2 ? "POD2" : "nominal");
	return ((values[1] >> 4) & 3) == 2;
fallback:
	dev_warn(dev, "GPU bin unavailable, using nominal OPPs\n");
	return false;
}

static int ossi_dvfs_prepare(struct device *dev, struct panfrost_devfreq *df)
{
	struct ossi_dvfs *d;
	struct dev_pm_opp *opp;
	unsigned long f = 0, uv;
	int count = 0, ret;
	bool nominal = false;

	d = df->ossi;
	if (!d)
		return -ENODEV;
	ret = devm_pm_opp_of_add_table(dev);
	if (ret)
		return ret;

	/* PEYM00 MT6893 segment 2. Require the complete vendor sign-off table. */
	for (;;) {
		opp = dev_pm_opp_find_freq_ceil(dev, &f);
		if (IS_ERR(opp))
			break;
		uv = dev_pm_opp_get_voltage(opp);
		dev_pm_opp_put(opp);
		if (count >= ARRAY_SIZE(ossi_opps) ||
		    ossi_find_opp(f, false) != &ossi_opps[ARRAY_SIZE(ossi_opps) - 1 - count] ||
		    uv != ossi_find_opp(f, false)->volt * 10 ||
		    !ossi_rate_ok(clk_round_rate(d->clocks.pll, f), f))
			return -ERANGE;
		count++;
		f++;
	}
	if (count != ARRAY_SIZE(ossi_opps) || dev_pm_opp_get_opp_count(dev) != count)
		return -EINVAL;
	d->pod2 = ossi_use_pod2(dev, &nominal);
	if (nominal) {
		d->eemg = devm_kzalloc(dev, sizeof(*d->eemg), GFP_KERNEL);
		if (d->eemg) {
			d->eemg->df = df;
			mutex_init(&d->eemg->lock);
		}
	}
	if (regulator_is_supported_voltage(d->vgpu, 550000, 550000) <= 0 ||
	    regulator_is_supported_voltage(d->vgpu, 800000, 800000) <= 0 ||
	    regulator_is_supported_voltage(d->vsram, 800000, 800000) <= 0)
		return -ERANGE;
	d->df = df;
	d->limit = OSSI_MFG_BOOT;
	d->hot = true;
	INIT_DELAYED_WORK(&d->work, ossi_limit_work);
	ret = dev_pm_qos_add_request(dev, &d->cap, DEV_PM_QOS_MAX_FREQUENCY,
				     OSSI_MFG_BOOT / HZ_PER_KHZ);
	if (ret < 0)
		return ret;
	ret = devm_add_action_or_reset(dev, ossi_limit_stop, d);
	if (ret)
		return ret;
	d->reboot.notifier_call = ossi_reboot;
	ret = devm_register_reboot_notifier(dev, &d->reboot);
	if (ret)
		return ret;
#ifdef OSSI_DDR_OWNER
	ret = ossi_ddr_attach();
#else
	ret = ossi_ddr_init(dev);
#endif
	if (ret)
		dev_warn(dev, "GPU DDR vote unavailable (%d)\n", ret);
	d->ddr_ready = !ret;
	return 0;
}
