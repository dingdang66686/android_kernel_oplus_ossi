// SPDX-License-Identifier: GPL-2.0
/*
 * PEYM00 DISP context, only between DPM suspend_noirq and resume_noirq.
 * Register lists from MT6885 smi_conf.h, smi_reg.h, mtk_iommu_v2.c
 * (Copyright (c) 2019 MediaTek Inc.) and ACK mtk_iommu.c. Save the live
 * settings, including firmware handoff values, not the BSP tuning defaults.
 */
#define pr_fmt(fmt) "ossi-smi: " fmt
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of_address.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/suspend.h>
#include "smi.h"

enum { SPM, TOP, MMSYS, M4U, SUB1, SUB0, COMMON, LARB1, LARB0 };
#define SMI_GATES	0x88880000
#define DISP_ON		BIT(20)
#define MM_OTHERS	(GENMASK(19, 12) | GENMASK(27, 23))

/* M4U0 has one non-secure bank on this board. The runtime driver may
 * defer its restore until the first client resumes. Cover the earlier
 * cold interval as well, without querying or touching secure banks.
 */
#define PT_BASE		0x000
#define INT_CONTROL	0x120
#define FAULT_ST1	0x134
#define INV_SEL		0x02c
#define INVALIDATE	0x020
static const u16 iommu_regs[] = {
	0x054, 0x048, 0x050, 0x110, 0x118, 0x114, PT_BASE, INT_CONTROL, 0x124,
};

#define BUS_SEL		0x220
#define DEBUG_MISC	0x440
static const u16 common_regs[] = {
	0x100, BUS_SEL, 0x234, 0x238, 0x23c, 0x300, 0x444,
	0x104, 0x108, 0x10c, 0x110, 0x114, 0x118, 0x11c, 0x120,
};
static const u16 sub_regs[] = {
	0x100, 0x244, 0x300, 0x444,
	0x104, 0x108, 0x10c, 0x110, 0x114, 0x118, 0x11c, 0x120,
};

/* The two DISP LARBs have 15 ports each. Restore non-secure routing
 * last, after M4U and both levels of arbitration are ready.
 */
static const u16 larb_regs[] = {
	0x020, 0x024, 0x040, 0x114, 0x118, 0x11c, 0x524,
	0x200, 0x204, 0x208, 0x20c, 0x210, 0x214, 0x218, 0x21c,
	0x220, 0x224, 0x228, 0x22c, 0x230, 0x234, 0x238,
	0x380, 0x384, 0x388, 0x38c, 0x390, 0x394, 0x398, 0x39c,
	0x3a0, 0x3a4, 0x3a8, 0x3ac, 0x3b0, 0x3b4, 0x3b8,
};

struct bank {
	const char *node;
	u32 phys;
	const u16 *regs;
	unsigned int nr;
	void __iomem *base;
	u32 saved[ARRAY_SIZE(larb_regs)];
};

#define BANK(node, addr, regs) { "/soc/" node, addr, regs, ARRAY_SIZE(regs) }
static struct bank banks[] = {
	[SPM] = { "/soc/sleep@10006000", 0x10006000 },
	[TOP] = { "/soc/syscon@10000000", 0x10000000 },
	[MMSYS] = { "/soc/syscon@14116000", 0x14116000 },
	[M4U] = BANK("iommu@1411a000", 0x1411a000, iommu_regs),
	[SUB1] = BANK("disp-smi-subcom1@14121000", 0x14121000, sub_regs),
	[SUB0] = BANK("disp-smi-subcom@14120000", 0x14120000, sub_regs),
	[COMMON] = BANK("smi-common@1411f000", 0x1411f000, common_regs),
	[LARB1] = BANK("smi-larb1@14119000", 0x14119000, larb_regs),
	[LARB0] = BANK("smi-larb0@14118000", 0x14118000, larb_regs),
};

#define RD(id, off) readl(banks[id].base + (off))
#ifndef MODULE
static bool ready, saved;
#endif

static bool live(void)
{
	u32 a = RD(SPM, 0x16c), b = RD(SPM, 0x170);
	u32 sel = RD(TOP, 0x20);

	/* Check disp_sel and both SPM acknowledgements before touching MMSYS. */
	return !(sel & BIT(7)) && (sel & 15) <= 9 &&
	       (a & b & DISP_ON) && !((a | b) & MM_OTHERS) &&
	       (RD(SPM, 0x350) & 0x111f) == 0xd &&
	       !(RD(MMSYS, 0x110) & SMI_GATES);
}

static int check_owner(const char *path)
{
	struct device_node *np __free(device_node) = of_find_node_by_path(path);
	struct platform_device *pdev;
	struct device *dev;
	int users;
	bool idle;

	if (!np)
		return -ENODEV;
	pdev = of_find_device_by_node(np);
	if (!pdev)
		return -ENODEV;
	dev = &pdev->dev;
	/* device_prepare() pins every DPM device with get_noresume()
	 * until device_complete(). Exclude just that reference.
	 */
	users = atomic_read(&dev->power.usage_count) - dev->power.is_prepared;
	idle = device_is_bound(dev) && pm_runtime_status_suspended(dev) &&
	       !users && !dev->power.runtime_error;
	put_device(dev);
	if (!idle)
		pr_warn_ratelimited("%s not idle, users=%d\n", path, users);
	return idle ? 0 : -EBUSY;
}

static int snapshot(void)
{
	/* The other consumers below are children of the separate MDP
	 * power controller. Never access their powered-off register banks.
	 */
	static const char * const clients[] = {
		"/soc/smi-larb5@1600d000", "/soc/smi-larb7@17010000",
		"/soc/smi-larb11@1582e000", "/soc/smi-larb14@1a002000",
		"/soc/smi-larb17@1a010000",
	};
	unsigned int i, j;
	int ret;

	for (i = 0; i < ARRAY_SIZE(clients); i++) {
		ret = check_owner(clients[i]);
		if (ret)
			return ret;
	}
	for (i = M4U; i < ARRAY_SIZE(banks); i++) {
		if (i == SUB0 || i == SUB1)
			continue;
		ret = check_owner(banks[i].node);
		if (ret)
			return ret;
	}
	if (!live())
		return -EHOSTDOWN;
#ifdef MODULE
	pr_info("idle check larbs=%x/%x common=%u/%u/%u bus=%x ttbr_valid=%u ctrl=%x fault=%x\n",
		RD(LARB0, 0), RD(LARB1, 0), RD(COMMON, DEBUG_MISC) & 1,
		RD(SUB0, DEBUG_MISC) & 1, RD(SUB1, DEBUG_MISC) & 1,
		RD(COMMON, BUS_SEL), !!RD(M4U, PT_BASE), RD(M4U, 0x110), RD(M4U, FAULT_ST1));
#endif
	/* MT6885 smi_debug_bus_hang_detect: LARB_STAT must read zero,
	 * SMI_DEBUG_MISC bit 0 must be set for each common.
	 */
	if (RD(LARB0, 0) || RD(LARB1, 0) || RD(M4U, FAULT_ST1) ||
	    (RD(M4U, INT_CONTROL) & BIT(12)))
		return -EBUSY;
	for (i = SUB1; i <= COMMON; i++) {
		u32 status = RD(i, DEBUG_MISC);

		if (status == U32_MAX || !(status & BIT(0))) {
			pr_warn_ratelimited("%s not idle (%08x)\n", banks[i].node, status);
			return -EBUSY;
		}
	}
	if (RD(COMMON, BUS_SEL) != 0x4514 || !RD(M4U, PT_BASE) ||
	    RD(M4U, PT_BASE) == U32_MAX || !(RD(M4U, 0x110) & BIT(5)))
		return -EIO;
	for (i = M4U; i < ARRAY_SIZE(banks); i++) {
		struct bank *b = &banks[i];

		for (j = 0; j < b->nr; j++)
			b->saved[j] = readl(b->base + b->regs[j]);
	}
	return 0;
}

#ifndef MODULE
int ossi_smi_prepare(void)
{
	int ret;

	if (!ready || pm_suspend_target_state != PM_SUSPEND_TO_IDLE)
		return -ENODEV;
	if (saved)
		return -EBUSY;
	ret = snapshot();
	if (!ret)
		saved = true;
	else
		pr_warn_ratelimited("context unavailable: %d\n", ret);
	return ret;
}

int ossi_smi_restore(void)
{
	unsigned int i, j, count = 0;
	int ret = 0;

	if (!saved)
		return 0;
	saved = false;
	if (!live()) {
		ready = false;
		return -EHOSTDOWN;
	}

	for (i = M4U; i < ARRAY_SIZE(banks); i++) {
		struct bank *b = &banks[i];
		bool changed = false;

		for (j = 0; j < b->nr; j++) {
			void __iomem *reg = b->base + b->regs[j];

			if (readl(reg) == b->saved[j])
				continue;
			writel(b->saved[j], reg);
			changed = true;
			count++;
			/* No trigger or W1C registers are part of the saved image. */
			if (readl(reg) != b->saved[j])
				writel(b->saved[j], reg);
			if (readl(reg) != b->saved[j]) {
				pr_err("restore mismatch %s +%#x\n", b->node, b->regs[j]);
				ret = -EIO;
			}
		}
		if (i == M4U && changed) {
			/* mtk_iommu_tlb_flush_all(), both MMU engines. */
			writel(3, b->base + INV_SEL);
			writel(2, b->base + INVALIDATE);
			wmb(); /* Complete invalidation before enabling LARB routing. */
		}
	}
	if (ret)
		ready = false;
	else if (count)
		pr_info_ratelimited("restored %u SMI/M4U settings\n", count);
	return ret;
}
#endif

static void release_maps(void)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(banks); i++)
		if (banks[i].base)
			iounmap(banks[i].base);
}

static int __init smi_init(void)
{
	unsigned int i;
	int ret = -ENODEV;

	if (!of_machine_is_compatible("oplus,21061"))
		return 0;
	for (i = 0; i < ARRAY_SIZE(banks); i++) {
		struct bank *b = &banks[i];
		struct device_node *np __free(device_node) = of_find_node_by_path(b->node);
		struct resource r;

		if (!np || of_address_to_resource(np, 0, &r) ||
		    r.start != b->phys || resource_size(&r) < SZ_4K)
			goto out;
		b->base = ioremap(r.start, SZ_4K);
		if (!b->base)
			goto out;
	}
#ifdef MODULE
	/* Test build has no restore path and cannot change MMIO. */
	{
		unsigned int flags = lock_system_sleep();

		ret = snapshot();
		unlock_system_sleep(flags);
	}
	pr_info("read-only preflight: %d\n", ret);
#else
	ready = true;
	return 0;
#endif
out:
	release_maps();
	return ret;
}
#ifdef MODULE
static void __exit smi_exit(void)
{
	/* Preflight already released the mappings. */
}

module_init(smi_init);
module_exit(smi_exit);
MODULE_DESCRIPTION("PEYM00 read-only SMI and M4U suspend preflight");
MODULE_LICENSE("GPL");
#else
late_initcall(smi_init);
#endif
