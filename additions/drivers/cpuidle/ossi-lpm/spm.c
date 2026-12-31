// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2019 MediaTek Inc.
 *
 * PEYM00 port of MT6885 lpm/platform/mtk_lpm_{irqremain,resource_ctrl,rc}.c
 * and modules/debug/mt6885/mt6885_logger.c. Keep the stock SiP and SPM
 * headers. Only the 7.3 SiP service list lacks MTK_SIP_MTK_LPM_CONTROL.
 */
#include <linux/io.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>
#include <linux/of_address.h>
#include <linux/of_irq.h>
#include <linux/sizes.h>
#include <linux/spinlock.h>

#include "mtk_lpm_module.h"
#include "mt6885_spm_reg.h"
#include "mt6885_spm_comm.h"
#include "spm.h"

#ifndef MTK_SIP_MTK_LPM_CONTROL
#define MTK_SIP_MTK_LPM_CONTROL MTK_SIP_SMC_CMD(0x507)
#endif

/* Original PEYM00 DTBO 7, in phandle order. GIC SPI numbers, not Linux IRQs.
 * Our DT adds DSI0 at the end. Its wake semantics are not in the stock ABI.
 */
static const u16 stock_spi[] = {
	74, 78, 419, 420, 421, 413, 414, 415, 416,
	362, 363, 364, 365, 366, 112, 152, 153, 376,
};

struct remain_irq {
	u32 hwirq, category, source;
};

static struct remain_irq irqs[ARRAY_SIZE(stock_spi)];
static void __iomem *spm;
static void __iomem *cpupm;
static DEFINE_MUTEX(config_lock);
static int probe_rc = -ENODEV;
static int commit_rc = -EAGAIN;
static u32 res_num, user_num;
static unsigned int submitted;
static unsigned long alloc_legacy, alloc_lp;

static int parse_irq(struct device_node *lpm, unsigned int i)
{
	struct device_node *np __free(device_node) = of_parse_phandle(lpm, "irq-remain", i);
	struct device_node *target __free(device_node) = NULL;
	struct of_phandle_args spec;
	u32 v[4];
	bool valid;

	if (!np || of_property_count_u32_elems(np, "value") != ARRAY_SIZE(v) ||
	    of_property_read_u32_array(np, "value", v, ARRAY_SIZE(v)))
		return -EINVAL;
	target = of_parse_phandle(np, "target", 0);
	if (!target || v[1] > 4 || of_irq_parse_one(target, v[1], &spec))
		return -EINVAL;

	/* The stock code maps IRQs and re-applies their trigger type. Parsing
	 * a direct GICv3 SPI gives the same INTID without touching a live IRQ.
	 */
	valid = of_device_is_compatible(spec.np, "arm,gic-v3") &&
		spec.args_count == 4 && !spec.args[0] && !spec.args[3] &&
		spec.args[1] == stock_spi[i] &&
		spec.args[2] == (i < 2 ? IRQ_TYPE_EDGE_RISING : IRQ_TYPE_LEVEL_HIGH) &&
		v[0] == (i < 2) && v[2] == (i == 1 ? BIT(31) : 0) &&
		v[3] == (i == 0 ? BIT(2) : i == 1 ? BIT(25) : 0);
	of_node_put(spec.np);
	if (!valid)
		return -EINVAL;
	irqs[i] = (struct remain_irq){ spec.args[1] + 32, v[2], v[3] };
	return 0;
}

static int check_table(struct device_node *lpm, const char *name, int n, u32 expected)
{
	int i;

	if (of_property_count_u32_elems(lpm, name) != n)
		return -EINVAL;
	for (i = 0; i < n; i++) {
		struct device_node *np __free(device_node) = of_parse_phandle(lpm, name, i);
		u32 id, value;

		if (!np || of_property_read_u32(np, "id", &id) || id != i ||
		    of_property_read_u32(np, "value", &value) || value != expected)
			return -EINVAL;
	}
	return 0;
}

#define spm_get(uid, idx) mtk_lpm_smc_spm_dbg(MT_SPM_DBG_SMC_UID_##uid, MT_LPM_SMC_ACT_GET, idx, 0)

static int probe_spm(void)
{
	struct device_node *lpm __free(device_node) =
		of_find_compatible_node(NULL, NULL, "mediatek,mtk-lpm");
	struct device_node *sleep __free(device_node) =
		of_find_compatible_node(NULL, NULL, "mediatek,sleep");
	struct resource res;
	int i, n;

	if (!of_machine_is_compatible("oplus,ossi") || !of_machine_is_compatible("oplus,21061") ||
	    !of_machine_is_compatible("mediatek,mt6893") || !lpm || !sleep ||
	    of_address_to_resource(sleep, 0, &res) ||
	    res.start != 0x10006000 || resource_size(&res) != SZ_4K)
		return -ENODEV;
	n = of_property_count_u32_elems(lpm, "irq-remain");
	if ((n != ARRAY_SIZE(irqs) && n != ARRAY_SIZE(irqs) + 1) ||
	    check_table(lpm, "resource-ctrl", 5, 0) ||
	    check_table(lpm, "constraints", 3, 1))
		return -EINVAL;
	for (i = 0; i < ARRAY_SIZE(irqs); i++) {
		if (parse_irq(lpm, i)) {
			pr_err("ossi-spm: invalid irq-remain entry %d\n", i);
			return -EINVAL;
		}
	}

	/* Same always-on page as the sleep syscon, never claim or write it. */
	spm = of_iomap(sleep, 0);
	if (!spm)
		return -ENOMEM;
	/* MT6885 debug ABI counts XO_FPM too, unlike the five DOE controls. */
	res_num = spm_get(RES_NUM, 0);
	if (res_num != 6)
		return -EOPNOTSUPP;
	user_num = spm_get(RES_USER_NUM, 0);
	if (!user_num || user_num > 32)
		return -EOPNOTSUPP;
	return 0;
}

int ossi_spm_init(void)
{
	struct device_node *np __free(device_node) =
		of_find_compatible_node(NULL, NULL, "mediatek,cpupm-sysram");
	struct resource r;

	mutex_lock(&config_lock);
	if (np && !of_address_to_resource(np, 0, &r) &&
	    r.start == 0x11b000 && resource_size(&r) == 0x500)
		cpupm = of_iomap(np, 0);
	probe_rc = probe_spm();
	mutex_unlock(&config_lock);
	pr_info("ossi-spm: probe=%d resources=%u users=%u\n", probe_rc, res_num, user_num);
	return probe_rc;
}

/* No documented readback for the IRQ table. Stop on the first error,
 * including a positive response we do not know how to interpret.
 */
static int spm_write(u32 uid, u32 act, u32 p1, u32 p2)
{
	unsigned long ret = mtk_lpm_smc(MTK_SIP_MTK_LPM_CONTROL, uid, act, p1, p2);

	if (!ret)
		return 0;
	pr_err("ossi-spm: uid=%#x args=%#x/%#x/%#x reply=%#lx\n", uid, act, p1, p2, ret);
	return -EIO;
}

#define cpu_pm(uid) MT_LPM_SMC_USER_ID_CPU_PM(uid)
#define cpu_lp(uid) MT_LPM_SMC_USER_ID_CPU_PM_LP(uid)
#define dbg_pm(uid) MT_LPM_SMC_USER_ID_SPM_DBG(MT_SPM_DBG_SMC_UID_##uid)

/* ABI v1 and its LP extension are both present in the shipping kernel
 * (kernel.Image offset 0x203dd10). Only an explicit NOT_SUPPORTED at
 * allocation may drop one ABI. Never push after a failed allocation.
 */
static int submit_irqs(void)
{
	int i;

	alloc_legacy = mtk_lpm_smc_cpu_pm(IRQ_REMAIN_LIST_ALLOC, ARRAY_SIZE(irqs), 0, 0);
	if (alloc_legacy && (s32)alloc_legacy != SIP_SVC_E_NOT_SUPPORTED)
		return -EIO;
	alloc_lp = mtk_lpm_smc_cpu_pm_lp(IRQS_REMAIN_ALLOC, MT_LPM_SMC_ACT_SET, ARRAY_SIZE(irqs), 0);
	if (alloc_lp && (s32)alloc_lp != SIP_SVC_E_NOT_SUPPORTED)
		return -EIO;
	if (alloc_legacy && alloc_lp)
		return -EOPNOTSUPP;

	/* The vendor parser inserts at the list head. */
	for (i = ARRAY_SIZE(irqs) - 1; i >= 0; i--) {
		const struct remain_irq *r = &irqs[i];

		if (!alloc_legacy && spm_write(cpu_pm(IRQ_REMAIN_IRQ_ADD), r->hwirq,
					      r->category, r->source))
			return -EIO;
		if (alloc_lp)
			continue;
		if (spm_write(cpu_lp(IRQS_REMAIN_IRQ), MT_LPM_SMC_ACT_SET, r->hwirq, 0) ||
		    spm_write(cpu_lp(IRQS_REMAIN_WAKEUP_CAT), MT_LPM_SMC_ACT_SET, r->category, 0) ||
		    spm_write(cpu_lp(IRQS_REMAIN_WAKEUP_SRC), MT_LPM_SMC_ACT_SET, r->source, 0) ||
		    spm_write(cpu_lp(IRQS_REMAIN_CTRL), MT_LPM_SMC_ACT_PUSH, 0, 0))
			return -EIO;
	}
	if (!alloc_legacy) {
		if (spm_write(cpu_pm(IRQ_REMAIN_IRQ_SUBMIT), 0, 0, 0))
			return -EIO;
		submitted |= BIT(0);
	}
	if (!alloc_lp) {
		if (spm_write(cpu_lp(IRQS_REMAIN_CTRL), MT_LPM_SMC_ACT_SUBMIT, 0, 0))
			return -EIO;
		submitted |= BIT(1);
	}
	return 0;
}

static int commit_spm(void)
{
	int i, ret;

	ret = submit_irqs();
	if (ret)
		return ret;
	for (i = 0; i < 5; i++)
		if (spm_write(dbg_pm(DOE_RESOURCE_CTRL), MT_LPM_SMC_ACT_SET, i, 0))
			return -EIO;
	for (i = 0; i < 3; i++)
		if (spm_write(dbg_pm(DOE_RC), MT_LPM_SMC_ACT_SET, i, 0))
			return -EIO;
	for (i = 0; i < 3; i++) {
		long rc = (s32)spm_get(RC_SWITCH, i);

		if (rc < 0 || !(rc & BIT(0))) /* MT_SPM_RC_VALID_SW */
			return -EIO;
	}
	return 0;
}

int ossi_spm_enable(void)
{
	int ret;

	mutex_lock(&config_lock);
	if (!probe_rc && commit_rc == -EAGAIN)
		commit_rc = commit_spm();
	ret = probe_rc ?: commit_rc;
	mutex_unlock(&config_lock);
	return ret;
}

struct spm_sample {
	u32 r12, misc, ticks, off26m, dbg0, dbg1, mcusys;
};

static DEFINE_RAW_SPINLOCK(sample_lock);
static struct spm_sample before, after;
static unsigned int attempts, returns;

static struct spm_sample sample(void)
{
	/* MT6885 mtk_cpc_did_mcusys_pwr_off, both counters are read-only here. */
	return (struct spm_sample) {
		.mcusys = cpupm ? readl_relaxed(cpupm + 0x1f4) +
				   readl_relaxed(cpupm + 0x1ec) : 0,
		.r12 = readl_relaxed(spm + SPM_BK_WAKE_EVENT),
		.misc = readl_relaxed(spm + SPM_BK_WAKE_MISC),
		.ticks = readl_relaxed(spm + SPM_BK_PCM_TIMER),
		.off26m = readl_relaxed(spm + SPM_BK_VTCXO_DUR),
		.dbg0 = readl_relaxed(spm + PCM_WDT_LATCH_SPARE_0),
		.dbg1 = readl_relaxed(spm + PCM_WDT_LATCH_SPARE_1),
	};
}

void ossi_spm_prepare(void)
{
	unsigned long flags;

	if (!spm)
		return;
	raw_spin_lock_irqsave(&sample_lock, flags);
	before = sample();
	after = (struct spm_sample){};
	attempts++;
	returns = 0;
	raw_spin_unlock_irqrestore(&sample_lock, flags);
}

void ossi_spm_resume(void)
{
	unsigned long flags;

	if (!spm)
		return;
	raw_spin_lock_irqsave(&sample_lock, flags);
	after = sample();
	returns++;
	raw_spin_unlock_irqrestore(&sample_lock, flags);
}

static int status_get(char *buf, const struct kernel_param *kp)
{
	struct spm_sample a, b;
	unsigned long flags;
	unsigned int seq, n;
	int len, i;

	raw_spin_lock_irqsave(&sample_lock, flags);
	a = before;
	b = after;
	seq = attempts;
	n = returns;
	raw_spin_unlock_irqrestore(&sample_lock, flags);

	mutex_lock(&config_lock);
	len = sysfs_emit(buf, "probe=%d res_num=%u user_num=%u commit=%d submitted=%x",
			 probe_rc, res_num, user_num, commit_rc, submitted);
	if (commit_rc != -EAGAIN)
		len += sysfs_emit_at(buf, len, " alloc=%lx/%lx", alloc_legacy, alloc_lp);
	if (!probe_rc) {
		for (i = 0; i < 3; i++)
			len += sysfs_emit_at(buf, len, " rc%d=%lx/%lu", i,
					     spm_get(RC_SWITCH, i), spm_get(RC_CNT, i));
		len += sysfs_emit_at(buf, len, " usage=%lx", spm_get(RES_USAGE, -1UL));
	}
	mutex_unlock(&config_lock);

	len += sysfs_emit_at(buf, len, "\nattempt=%u returns=%u before_ticks=%u ", seq, n, a.ticks);
	if (cpupm && n)
		len += sysfs_emit_at(buf, len, "mcusys=%u/%u delta=%u ",
				     a.mcusys, b.mcusys, b.mcusys - a.mcusys);
	len += sysfs_emit_at(buf, len, "r12=%08x misc=%08x ticks=%u off26m=%u dbg=%08x/%08x abort=%u\n",
			     b.r12, b.misc, b.ticks, b.off26m,
			     b.dbg0, b.dbg1, !!((b.dbg0 & DEBUG_ABORT_MASK) |
						 (b.dbg1 & DEBUG_ABORT_MASK_1)));
	return len;
}

static const struct kernel_param_ops status_ops = { .get = status_get };
module_param_cb(spm_status, &status_ops, NULL, 0400);
