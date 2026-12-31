/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2019, 2021 MediaTek Inc.
 *
 * MT6893 AP ATM/PHPB and GPUFreq v2_legacy adaptation. See
 * notes/OSSI_ACK_A222_BUDGET.md for upstream functions and local policy.
 * Use the validated, descending GPUFreq table. All powers are in mW.
 */
#ifndef OSSI_MT6893_BUDGET_H
#define OSSI_MT6893_BUDGET_H

#define OSSI_BUDGET_OPPS 41

struct ossi_budget {
	unsigned int cpu_now_mw; /* input, zero when no CPU estimate is available */
	bool gpu_hotspot;	 /* input, hottest valid sensor belongs to TS5 */
	int prev_temp;
	unsigned int total_mw, cpu_mw, gpu_mw; /* outputs, zero when inactive */
};

/* Implemented alongside the generated GPUFreq table. */
static inline unsigned int ossi_budget_mhz(unsigned int i);

/* __gpufreq_get_dyn_pgpu + __gpufreq_measure_power, including truncation.
 * The largest product is 3352 * 100^3, which fits an unsigned int.
 */
static inline unsigned int ossi_budget_power(unsigned int khz, unsigned int volt)
{
	unsigned int p_dynamic = 3352;

	if (khz < 350000 || khz > 886000 || volt < 55000 || volt > 80000)
		return 0;

	p_dynamic = p_dynamic *
			((khz * 100) / 886000) *
			((volt * 100) / 80000) *
			((volt * 100) / 80000) /
			(100 * 100 * 100);
	return p_dynamic + 71;
}

/* __phpb_calc_delta, MT6893 profile 2 (65 C), fixed theta_max = 4.
 * Integrate the steady error for five 50 ms reference intervals. The
 * measured temperature change is already for the entire work interval.
 */
static inline int ossi_budget_delta(int temp, int prev, bool gpu_hotspot)
{
	int tt = 65000 - temp;
	int tp = prev - temp;
	int delta_power_tt, delta_power_tp;

	if (tt >= -1000 && tt <= 1000 && tp >= -2000 && tp <= 2000)
		return 0;

	delta_power_tt = tt / (temp < 65000 || !gpu_hotspot ? 10 : 80);
	delta_power_tp = tp / (gpu_hotspot ? 80 : 50);
	if (delta_power_tp < 0)
		delta_power_tp *= 2;

	return (5 * delta_power_tt + delta_power_tp) / 4;
}

/* ceiling is the result of ossi_safe_mhz(), including battery and fault
 * restrictions. Only narrow it. Never mutate the board's hot latch.
 */
static inline unsigned int ossi_budget_limit(struct ossi_budget *b, unsigned int ceiling,
					     int temp, unsigned int load, unsigned int cur_mhz,
					     const unsigned int *power)
{
	const unsigned int last = OSSI_BUDGET_OPPS - 1;
	unsigned int i, cur = 0, idx, gpu_limit;
	int total, delta;

	if (ceiling <= 350 || ceiling > 886 || temp < 0 || temp >= 70000)
		goto safe;
	if (temp <= 55000 || (!b->total_mw && temp < 65000))
		goto idle;
	if (!power)
		goto safe;

	for (i = 0; i <= last; i++) {
		if (!power[i] || power[i] > 3423 || (i && power[i] > power[i - 1]))
			goto safe;
		/* Map rounded-down PLL readings to the containing OPP. */
		if (ossi_budget_mhz(i) >= cur_mhz)
			cur = i;
	}

	/* _adaptive_power_ppb / get_total_curr_power. With no PPM,
	 * cap the initial estimate at the ATM profile's first step.
	 * An idle/parked OPP is not a usable estimate of burst demand.
	 */
	total = b->total_mw;
	if (!total) {
		total = 3000;
		if (b->cpu_now_mw && cur < last - 1)
			total = min(3000U, clamp(b->cpu_now_mw, 500U, 4000U) + power[cur] + 1);
		b->prev_temp = temp;
	}
	delta = ossi_budget_delta(temp, b->prev_temp, b->gpu_hotspot);
	b->prev_temp = temp;
	/* Reserve the boot-only OPP for the board guard and external caps.
	 * Reaching it would remove the DDR vote and stall the loop for 2 s.
	 */
	total = clamp(total + delta, 500 + (int)power[last - 1], 4000 + (int)power[0]);
	/* Profile 2 has a 10 C exit gap. Enough power for the highest
	 * GPU OPP plus the CPU minimum does not mean the CPU cap can
	 * be removed. Let the budget grow through the hysteresis band.
	 */

	/* P_adaptive + mt_gpufreq_get_limited_idx_by_power. Reserve
	 * 500 mW for all CPUs. Use the actual table bounds; the segment
	 * minimum exceeds the generic 500 mW GPU placeholder.
	 */
	gpu_limit = min((unsigned int)total - 500, power[0]);
	for (idx = 0; idx < last; idx++)
		if (power[idx] <= gpu_limit && ossi_budget_mhz(idx) <= ceiling)
			break;

	/* Low load requests one OPP down. Mid load holds the current OPP.
	 * Apply the same soft floor after the load-dependent adjustment.
	 */
	if (load <= 80) {
		if (load <= 40)
			cur++;
		idx = max(idx, min(cur, last - 1));
	}

	b->total_mw = total;
	b->gpu_mw = power[idx];
	b->cpu_mw = min(b->total_mw - b->gpu_mw, 4000U);
	return ossi_budget_mhz(idx);

safe:
	ceiling = 350;
idle:
	*b = (struct ossi_budget){};
	return ceiling;
}
#endif
