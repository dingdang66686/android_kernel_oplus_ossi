/* SPDX-License-Identifier: GPL-2.0-only */
/* PEYM00 bridge between the MT6893 ATM split and CPUFreq's UPower EM.
 * GPU runtime PM serializes resume and draining of the limit worker.
 * The three CPU policies are permanent on this board. No CPU minimum
 * requests: step_wise, battery and all other maximum votes still win.
 */
#include <linux/cpufreq.h>
#include <linux/energy_model.h>
#include "mt6893-budget.h"

static bool ossi_atm = true;
module_param(ossi_atm, bool, 0600);
MODULE_PARM_DESC(ossi_atm, "Apply the MT6893 thermal power budget before the hard guard");

struct ossi_atm {
	struct ossi_budget split;
	struct cpufreq_policy *policy[3];
	struct freq_qos_request vote[3];
	u64 idle[8], wall[8];
	unsigned int load;
};

static void ossi_cpu_detach(struct ossi_atm *a)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(a->policy); i++) {
		if (!a->policy[i])
			continue;
		freq_qos_remove_request(&a->vote[i]);
		cpufreq_cpu_put(a->policy[i]);
		a->policy[i] = NULL;
	}
}

static bool ossi_cpu_attach(struct ossi_atm *a)
{
	static const unsigned int first[] = { 0, 4, 7 };
	int i;

	if (a->policy[0])
		return true;
	for (i = 0; i < ARRAY_SIZE(first); i++) {
		struct cpufreq_policy *p = cpufreq_cpu_get(first[i]);

		if (!p)
			goto fail;
		if (freq_qos_add_request(&p->constraints, &a->vote[i],
					 FREQ_QOS_MAX, FREQ_QOS_MAX_DEFAULT_VALUE) < 0) {
			cpufreq_cpu_put(p);
			goto fail;
		}
		a->policy[i] = p;
	}
	return true;
fail:
	ossi_cpu_detach(a);
	return false;
}

static void ossi_cpu_vote(struct ossi_atm *a, const unsigned int *khz)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(a->policy); i++)
		if (a->policy[i])
			freq_qos_update_request(&a->vote[i], khz ? khz[i] :
						FREQ_QOS_MAX_DEFAULT_VALUE);
}

static void ossi_atm_reset(struct ossi_atm *a)
{
	ossi_cpu_vote(a, NULL);
	memset(a->wall, 0, sizeof(a->wall));
	a->split = (struct ossi_budget){};
	a->load = 0;
}

/* Estimate dynamic power with the same per-core uW table as the scheduler.
 * Rank 0 is the highest OPP. CPUFreq exposes 15/15/16 states. With a
 * common rank the shortest tables saturate at their last state.
 */
struct ossi_cpu_cost {
	unsigned int khz[16][3];
	unsigned int mw[16], now;
};

static bool ossi_cpu_sample(struct ossi_atm *a, struct ossi_cpu_cost *cost)
{
	static const unsigned int first[] = { 0, 4, 7, 8 };
	unsigned int i, c, rank, busy[3] = {};
	bool valid = true;

	if (!ossi_cpu_attach(a))
		return false;
	for (c = 0; c < 3; c++) {
		for (i = first[c]; i < first[c + 1]; i++) {
			u64 wall, idle, dt, di;

			if (!cpu_online(i)) {
				a->wall[i] = 0;
				continue;
			}
			idle = get_cpu_idle_time(i, &wall, 0);
			dt = wall - a->wall[i];
			di = idle - a->idle[i];
			/* Idle and IO-wait are read separately in CPUFreq.
			 * Clamp sub-ms skew, reject counter resets and stale data.
			 */
			if (!a->wall[i] || dt < 10000 || dt > 3000000 ||
			    idle < a->idle[i] || di > dt + 1000)
				valid = false;
			else
				busy[c] += div64_u64((dt - min(dt, di)) * 1000, dt);
			a->wall[i] = wall;
			a->idle[i] = idle;
		}
	}
	if (!valid)
		return false;
	guard(rcu)();
	for (c = 0; c < 3; c++) {
		struct em_perf_domain *pd = em_cpu_get(first[c]);
		struct em_perf_state *table;
		unsigned int khz = READ_ONCE(a->policy[c]->cur);
		int n, idx;

		if (!pd || !(pd->flags & EM_PERF_DOMAIN_MICROWATTS) ||
		    em_is_artificial(pd) || !khz)
			return false;
		n = em_pd_nr_perf_states(pd);
		if (n < 1 || n > ARRAY_SIZE(cost->mw))
			return false;
		table = em_perf_state_from_pd(pd);
		for (idx = 0; idx + 1 < n && table[idx].frequency < khz; idx++)
			;
		cost->now += div_u64(table[idx].power * busy[c], 1000000);
		for (rank = 0; rank < ARRAY_SIZE(cost->mw); rank++) {
			idx = max(0, n - 1 - (int)rank);
			cost->khz[rank][c] = table[idx].frequency;
			cost->mw[rank] += div_u64(table[idx].power * busy[c], 1000000);
		}
	}
	return true;
}

static void ossi_cpu_allocate(struct ossi_atm *a, const struct ossi_cpu_cost *cost)
{
	unsigned int i;

	if (!a->split.cpu_mw || cost->mw[0] <= a->split.cpu_mw) {
		ossi_cpu_vote(a, NULL);
		return;
	}
	for (i = 1; i + 1 < ARRAY_SIZE(cost->mw); i++)
		if (cost->mw[i] <= a->split.cpu_mw)
			break;
	ossi_cpu_vote(a, cost->khz[i]);
}
