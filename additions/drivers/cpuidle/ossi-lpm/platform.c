// SPDX-License-Identifier: GPL-2.0
/*
 * PEYM00 MT6893. MT6885 mailbox protocol and suspend model, adapted
 * from MediaTek 4.19 and lpm_legacy/suspend_v1 in the 6.6 vendor tree.
 * Copyright (c) 2019 MediaTek Inc.
 */
#define pr_fmt(fmt) "ossi-lpm: " fmt
#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/cpuidle.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of_address.h>
#include <linux/of_platform.h>
#include <linux/pm_qos.h>
#include <linux/suspend.h>
#include <asm/sysreg.h>
#include <clocksource/arm_arch_timer.h>
#include "slots.h"
#include "spm.h"
#include "adsp_handoff.h"
#include "infra.h"
#include "smi.h"
#include "disp.h"
#include "pll.h"

/* mbox0/1 belong to CPUHVFS. Acquire only the independent mbox3 window. */
static void __iomem *mbox;
static unsigned int mbox_read(unsigned int slot)
{
	return readl(mbox + slot * 4);
}

static void mbox_write(unsigned int slot, unsigned int value)
{
	writel(value, mbox + slot * 4);
}

#include "mcupm.inc"
#include "handshake.h"

static const int latency[] = { 2, 150, 350, 1500, 1900 };
static struct pm_qos_request ceiling;
static int setup = -ENODEV, spm_rc = -ENODEV, handshake = -EAGAIN;
static unsigned int level;
/* Only arm after an explicit request. DPM serializes the noirq pair. */
static bool media_sleep;
module_param(media_sleep, bool, 0600);
extern int ossi_media_park(bool sleep);
static int (*park_mm)(bool);
static bool pll_held, media_fault;
static DEFINE_RAW_SPINLOCK(idle_lock);
static u32 counter_hz;
/* Bound repeated sub-millisecond rendezvous without masking wake IRQs. */
#define SHORT_LIMIT 64
static struct {
	u32 seq, in, seen, out, last, first, full, errors, irq;
	u32 entries[ARRAY_SIZE(latency)];
	u64 joined, initial_ticks, longest_ticks;
	u32 initial_last, initial_first, initial_pending, short_run, short_total;
	bool guard;
} cycle;

static int status_get(char *buf, const struct kernel_param *kp)
{
	typeof(cycle) c;
	unsigned long flags;

	raw_spin_lock_irqsave(&idle_lock, flags);
	c = cycle;
	raw_spin_unlock_irqrestore(&idle_lock, flags);
	return sysfs_emit(buf, "setup=%d spm=%d handshake=%d level=%u task=%u ap=%u ctrl=%#x buck=%u pll=%u seq=%u in=%#x seen=%#x out=%#x full=%u last=%u first=%u errors=%u irq=%u entries=%u,%u,%u,%u\n"
		"counter_hz=%u first_pair=%u/%u pending=%u first_ticks=%llu max_ticks=%llu short=%u guard=%u\n",
		setup, spm_rc, handshake, level,
		mbox ? mbox_read(APMCU_MCUPM_MBOX_TASK_STA) : ~0U,
		mbox ? mbox_read(APMCU_MCUPM_MBOX_AP_READY) : 0,
		mbox ? mbox_read(APMCU_MCUPM_MBOX_PWR_CTRL_EN) : 0,
		mbox ? mbox_read(APMCU_MCUPM_MBOX_BUCK_MODE) : 0,
		mbox ? mbox_read(APMCU_MCUPM_MBOX_ARMPLL_MODE) : 0,
		c.seq, c.in, c.seen, c.out, c.full, c.last, c.first,
		c.errors, c.irq, c.entries[1], c.entries[2], c.entries[3], c.entries[4],
		counter_hz, c.initial_last, c.initial_first, c.initial_pending,
		c.initial_ticks, c.longest_ticks, c.short_total, c.guard);
}

static const struct kernel_param_ops status_ops = { .get = status_get };
module_param_cb(status, &status_ops, NULL, 0400);

static int set_level(const char *buf, const struct kernel_param *kp)
{
	unsigned int requested, flags;
	int ret = kstrtouint(buf, 0, &requested);

	if (ret || requested >= ARRAY_SIZE(latency) || setup)
		return ret ?: (setup ?: -EINVAL);
	flags = lock_system_sleep();
	if (!requested)
		goto done;
	if (ktime_get_boottime_seconds() < 60 || num_online_cpus() != 8 ||
	    !cpufreq_quick_get(0) || !cpufreq_quick_get(4) || !cpufreq_quick_get(7)) {
		ret = -EAGAIN;
		goto done;
	}
	if (spm_rc) {
		ret = spm_rc;
		goto done;
	}
	/* Original boot barrier. Restrict idle only during the transition.
	 * No mailbox writes on a normal A286 boot or on the WFI test. */
	cpu_latency_qos_update_request(&ceiling, latency[0]);
	cpuidle_pause_and_lock();
	spm_rc = ossi_spm_enable();
	if (!spm_rc)
		handshake = mcupm_start();
	ret = spm_rc ?: handshake;
	cpuidle_resume_and_unlock();
	cpu_latency_qos_update_request(&ceiling, PM_QOS_DEFAULT_VALUE);
done:
	level = ret ? 0 : requested;
	if (level == 4)
		ossi_infra_handoff();
	unlock_system_sleep(flags);
	return ret;
}

static const struct kernel_param_ops level_ops = {
	.set = set_level,
	.get = param_get_uint,
};
module_param_cb(level, &level_ops, &level, 0600);

/* MT6885 tracks the last CPU entering and the first leaving.
 * Never hold the lock across PSCI. tick_freeze and CPU PM are owned by ACK.
 * This board uses flat PSCI states. The normal idle path is untouched. */
static int ossi_enter(struct cpuidle_device *dev, struct cpuidle_driver *drv, int idx)
{
	unsigned int cpu = dev->cpu, bit = BIT(cpu);
	u64 elapsed;
	bool abort = false;
	int ret;

	if (unlikely(idx > READ_ONCE(level))) {
		pm_system_wakeup();
		return -EBUSY;
	}
	raw_spin_lock(&idle_lock);
	cycle.in |= bit;
	cycle.seen |= bit;
	cycle.entries[idx]++;
	if (cycle.in == 0xff) {
		cycle.last = cpu;
		cycle.full++;
		cycle.joined = arch_timer_read_counter();
	}
	raw_spin_unlock(&idle_lock);

	ret = drv->states[idx].enter(dev, drv, idx);

	raw_spin_lock(&idle_lock);
	if (cycle.in == 0xff) {
		cycle.first = cpu;
		elapsed = arch_timer_read_counter() - cycle.joined;
		if (cycle.full == 1) {
			cycle.initial_last = cycle.last;
			cycle.initial_first = cpu;
			cycle.initial_ticks = elapsed;
			/* Non-acknowledging GICv3 read, before IRQ dispatch. */
			cycle.initial_pending = read_sysreg_s(SYS_ICC_HPPIR1_EL1) & 0xffffff;
		}
		cycle.longest_ticks = max(cycle.longest_ticks, elapsed);
		/* As on MT6885, a local return is not a system wake event.
		 * Return to ACK for tick unfreeze and real IRQ delivery before
		 * another idle attempt. Stop a tight loop if firmware stalls. */
		if (idx == 4 && elapsed < counter_hz / 1000) {
			cycle.short_total++;
			if (++cycle.short_run >= SHORT_LIMIT)
				abort = cycle.guard = true;
		} else {
			cycle.short_run = 0;
		}
	}
	cycle.in &= ~bit;
	cycle.out |= bit;
	if (ret < 0)
		cycle.errors++;
	raw_spin_unlock(&idle_lock);
	if (abort || ret < 0)
		pm_system_wakeup();
	return ret;
}

static int ossi_begin(void)
{
	unsigned long flags;
	u32 seq;

	if (media_fault)
		return -EIO;
	if (level && (num_online_cpus() != 8 || !mcupm_ready()))
		return -EAGAIN;
	raw_spin_lock_irqsave(&idle_lock, flags);
	seq = cycle.seq + 1;
	cycle = (typeof(cycle)){ .seq = seq, .last = 8, .first = 8,
		.initial_last = 8, .initial_first = 8, .initial_pending = 1023 };
	raw_spin_unlock_irqrestore(&idle_lock, flags);
	cpu_latency_qos_update_request(&ceiling, latency[level]);
	pr_info("begin seq=%u level=%u\n", seq, level);
	return 0;
}

static int ossi_prepare_late(void)
{
	int ret;

	if (level && !mcupm_ready())
		return -EAGAIN;
	if (!spm_rc)
		ossi_spm_prepare();
	pr_info("late seq=%u\n", cycle.seq);
	if (level != 4)
		return 0;
	ret = ossi_adsp_prepare();
	if (ret || !READ_ONCE(media_sleep))
		return ret;

	/* All device interrupts have been quiesced by this point. Pin the
	 * DVFSRC clock owner until restore_early, including error unwind. */
	park_mm = symbol_get(ossi_media_park);
	if (!park_mm)
		return -ENODEV;
	ret = ossi_smi_prepare();
	if (!ret)
		ret = ossi_disp_prepare();
	if (ret)
		return ret;
	ret = ossi_pll_hold();
	if (!ret) {
		pll_held = true;
		ret = park_mm(true);
		if (!ret)
			ret = ossi_pll_prepare();
	}
	/* A live consumer can veto PLL parking without losing CPU sleep. */
	if (ret == -ENOTRECOVERABLE)
		return ret;
	if (ret)
		pr_warn_ratelimited("media clocks retained (%d)\n", ret);
	return 0;
}

static void ossi_restore_early(void)
{
	int pll = 0, mm = 0, disp = 0, smi = 0;

	if (!spm_rc)
		ossi_spm_resume();
	if (park_mm) {
		if (pll_held) {
			pll = ossi_pll_restore();
			mm = park_mm(false);
			if (mm)
				mm = park_mm(false);
			if (!mm && !pll)
				ossi_pll_finish();
			pll_held = false;
		}
		disp = ossi_disp_restore();
		if (!disp)
			smi = ossi_smi_restore();
		symbol_put(ossi_media_park);
		park_mm = NULL;
		if (pll || mm || disp || smi) {
			pr_err("media restore pll=%d mm=%d disp=%d smi=%d\n",
			       pll, mm, disp, smi);
			media_fault = true;
			WRITE_ONCE(media_sleep, false);
			level = 0;
		}
	}
	if (ossi_adsp_restore())
		level = 0;
	pr_info("returned seq=%u irq=%u\n", cycle.seq, pm_wakeup_irq());
}

static void ossi_end(void)
{
	cpu_latency_qos_update_request(&ceiling, PM_QOS_DEFAULT_VALUE);
	cycle.irq = pm_wakeup_irq();
	pr_info("end seq=%u irq=%u full=%u errors=%u\n",
		cycle.seq, cycle.irq, cycle.full, cycle.errors);
	if (cycle.errors || cycle.guard)
		level = 0;
}

static const struct platform_s2idle_ops ossi_ops = {
	.begin = ossi_begin,
	.prepare_late = ossi_prepare_late,
	.restore_early = ossi_restore_early,
	.end = ossi_end,
};

static int __init bind_states(void)
{
	struct cpuidle_driver *d;
	int cpu, i;

	if (num_present_cpus() != 8)
		return -ENODEV;
	for_each_present_cpu(cpu) {
		d = cpuidle_get_cpu_driver(per_cpu(cpuidle_devices, cpu));
		if (cpu >= 8 || !d || strcmp(d->name, "psci_idle") ||
		    d->state_count != ARRAY_SIZE(latency) ||
		    strcmp(d->states[4].name, "s2idle"))
			return -ENODEV;
		for (i = 1; i < d->state_count; i++)
			if (!d->states[i].enter || d->states[i].enter_s2idle != d->states[i].enter ||
			    d->states[i].exit_latency_ns != latency[i] * NSEC_PER_USEC)
				return -EINVAL;
	}
	for_each_present_cpu(cpu) {
		d = cpuidle_get_cpu_driver(per_cpu(cpuidle_devices, cpu));
		for (i = 1; i < d->state_count; i++)
			d->states[i].enter_s2idle = ossi_enter;
	}
	return 0;
}

static int __init ossi_lpm_init(void)
{
	struct device_node *np;
	struct resource r;
	int slot;

	if (!of_machine_is_compatible("oplus,ossi") ||
	    !of_machine_is_compatible("mediatek,mt6893"))
		return 0;
	counter_hz = arch_timer_get_rate();
	if (counter_hz < 1000)
		return setup = -ENODEV;
	np = of_find_compatible_node(NULL, NULL, "mediatek,mcupm");
	if (!np)
		return -ENODEV;
	slot = of_property_match_string(np, "reg-names", "mbox3_base");
	setup = slot < 0 ? slot : of_address_to_resource(np, slot, &r);
	of_node_put(np);
	if (setup || r.start != 0x1031fec0 || resource_size(&r) != 0xa0)
		return setup = -EINVAL;
	if (!request_mem_region(r.start, resource_size(&r), "ossi-lpm"))
		return setup = -EBUSY;
	mbox = ioremap(r.start, resource_size(&r));
	if (!mbox) {
		release_mem_region(r.start, resource_size(&r));
		return setup = -ENOMEM;
	}

	cpuidle_pause_and_lock();
	setup = bind_states();
	cpuidle_resume_and_unlock();
	if (setup)
		return setup;
	spm_rc = ossi_spm_init();
	cpu_latency_qos_add_request(&ceiling, PM_QOS_DEFAULT_VALUE);
	s2idle_set_ops(&ossi_ops);
	mem_sleep_current = PM_SUSPEND_TO_IDLE;
	pr_info("s2idle, task=%u spm=%d\n",
		mbox_read(APMCU_MCUPM_MBOX_TASK_STA), spm_rc);
	return 0;
}
late_initcall(ossi_lpm_init);
