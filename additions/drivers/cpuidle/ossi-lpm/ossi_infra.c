// SPDX-License-Identifier: GPL-2.0
/*
 * PEYM00 late boot handoff. Adapted from MediaTek clk-disable-unused.c
 * (Copyright (C) 2020 MediaTek Inc.) and mt6893-disable-unused.dtsi.
 * Only the unclaimed IFRAO gates observed on this board. Never write MMIO.
 */
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of_address.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/suspend.h>
#include "mt6893-clk.h"

#ifdef MODULE
static bool apply;
module_param(apply, bool, 0400);
MODULE_PARM_DESC(apply, "Release unused boot gates through CCF once after boot");
#else
#include "infra.h"
#define apply true
#endif

enum { CG0 = 0x90, CG1 = 0x94, CG3 = 0xac };
#define PWM_BITS (GENMASK(19, 15) | BIT(21))
static const struct gate {
	u16 id, reg, bit;
	const char *name;
} gates[] = {
	{ CLK_IFRAO_I2C0,     CG0, 11, "ifrao_i2c0" },
	{ CLK_IFRAO_UART2,    CG0, 24, "ifrao_uart2" },
	{ CLK_IFRAO_UART3,    CG0, 25, "ifrao_uart3" },
	{ CLK_IFRAO_CPUM,     CG1, 11, "ifrao_cpum" },
	{ CLK_IFRAO_PWM1,     CG0, 16, "ifrao_pwm1" },
	{ CLK_IFRAO_PWM2,     CG0, 17, "ifrao_pwm2" },
	{ CLK_IFRAO_PWM3,     CG0, 18, "ifrao_pwm3" },
	{ CLK_IFRAO_PWM4,     CG0, 19, "ifrao_pwm4" },
	{ CLK_IFRAO_PWM,      CG0, 21, "ifrao_pwm" },
	{ CLK_IFRAO_PWM_HCLK, CG0, 15, "ifrao_pwm_hclk" },
	{ CLK_IFRAO_SPI2,     CG3,  9, "ifrao_spi2" },
};

static void __iomem *map_page(struct device_node *np, u32 addr)
{
	struct resource r;

	if (!np || of_address_to_resource(np, 0, &r) ||
	    r.start != addr || resource_size(&r) < SZ_4K)
		return NULL;
	return of_iomap(np, 0);
}

static bool pwm_idle(void __iomem *infra, void __iomem *top)
{
	struct device_node *np __free(device_node) =
		of_find_compatible_node(NULL, NULL, "mediatek,pwm");
	struct platform_device *pdev;
	void __iomem *base;
	u32 en;

	if (!np)
		return false;
	pdev = of_find_device_by_node(np);
	if (!pdev)
		return false;
	if (device_is_bound(&pdev->dev)) {
		put_device(&pdev->dev);
		return false;
	}
	put_device(&pdev->dev);
	/* Read PWM_ENABLE only with HCLK, all PWM gates and 26 MHz live.
	 * CLK_CFG_14[31] = power down, [24] = UNIVPLL instead of 26 MHz.
	 */
	if ((readl(infra + CG0) & PWM_BITS) ||
	    (readl(top + 0xf0) & (BIT(31) | BIT(24))))
		return false;
	base = map_page(np, 0x11006000);
	if (!base)
		return false;
	en = readl(base);
	iounmap(base);
	pr_info("ossi-infra: PWM_ENABLE=%08x\n", en);
	return !en;
}

static struct clk *listed_clk(struct device_node *list, struct device_node *infra,
			      const struct gate *g)
{
	struct of_phandle_args spec;
	int i;

	for (i = 0; !of_parse_phandle_with_args(list, "clocks", "#clock-cells",
						i, &spec); i++) {
		bool match = spec.np == infra && spec.args_count == 1 &&
			     spec.args[0] == g->id;

		of_node_put(spec.np);
		if (match)
			return of_clk_get(list, i);
	}
	return ERR_PTR(-ENOENT);
}

static int handoff(void)
{
	struct device_node *np __free(device_node) =
		of_find_compatible_node(NULL, NULL, "mediatek,mt6893-infracfg_ao");
	struct device_node *top_np __free(device_node) =
		of_find_compatible_node(NULL, NULL, "mediatek,mt6893-topckgen");
	struct device_node *list __free(device_node) =
		of_find_node_by_name(NULL, "disable-unused-clk-infracfg_ao");
	void __iomem *infra, *top;
	struct clk *clks[ARRAY_SIZE(gates)] = {};
	bool pwm;
	int i, ret = 0;

	if (!of_machine_is_compatible("oplus,21061") || !list ||
	    !of_device_is_compatible(list, "mediatek,clk-disable-unused") ||
	    !of_device_is_available(list))
		return -ENODEV;
	if (system_state != SYSTEM_RUNNING || READ_ONCE(pm_suspend_target_state))
		return -EBUSY;
	infra = map_page(np, 0x10001000);
	top = map_page(top_np, 0x10000000);
	if (!infra || !top) {
		ret = -ENODEV;
		goto out;
	}
	for (i = 0; i < ARRAY_SIZE(gates); i++) {
		struct clk *c;

		if (gates[i].id == CLK_IFRAO_SPI2) {
			struct device_node *spi __free(device_node) =
				of_find_node_by_path("/soc/spi2@11012000");

			/* Only hand off the AP gate on the SensorHub board. */
			if (!spi || of_device_is_available(spi))
				continue;
		}
		c = listed_clk(list, np, &gates[i]);

		if (IS_ERR(c)) {
			ret = PTR_ERR(c);
			goto out;
		}
		clks[i] = c;
		/* This provider implements .is_prepared as a hardware test.
		 * .is_enabled is absent, so __clk_is_enabled tests CCF users.
		 */
		if (strcmp(__clk_get_name(c), gates[i].name) ||
		    (clk_hw_get_flags(__clk_get_hw(c)) & (CLK_IS_CRITICAL | CLK_IGNORE_UNUSED)) ||
		    __clk_is_enabled(c)) {
			ret = -EBUSY;
			goto out;
		}
	}
	pwm = pwm_idle(infra, top);
	pr_info("ossi-infra: apply=%d pwm_idle=%d before=%08x/%08x\n",
		apply, pwm, readl(infra + CG0), readl(infra + CG1));
	for (i = 0; apply && i < ARRAY_SIZE(gates); i++) {
		const struct gate *g = gates + i;

		if (!clks[i])
			continue;
		if ((g->reg == CG0 && (BIT(g->bit) & PWM_BITS) && !pwm) ||
		    (readl(infra + g->reg) & BIT(g->bit)) || __clk_is_enabled(clks[i]))
			continue;
		/* Never disturb a running shared UART mux, including a console. */
		if ((g->id == CLK_IFRAO_UART2 || g->id == CLK_IFRAO_UART3) &&
		    !(readl(top + 0x70) & BIT(23)))
			continue;
		ret = clk_prepare_enable(clks[i]);
		if (ret)
			break;
		clk_disable_unprepare(clks[i]);
	}
	pr_info("ossi-infra: after=%08x/%08x/%08x ret=%d\n",
		readl(infra + CG0), readl(infra + CG1), readl(infra + CG3), ret);
out:
	for (i = 0; i < ARRAY_SIZE(gates); i++)
		clk_put(clks[i]);
	if (top)
		iounmap(top);
	if (infra)
		iounmap(infra);
	return ret;
}
#ifdef MODULE
module_init(handoff);

static void __exit ossi_infra_exit(void) {}
module_exit(ossi_infra_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("PEYM00 MT6893 unused INFRA boot clock handoff");

#else
/* Called after boot with the system sleep lock held. */
void ossi_infra_handoff(void)
{
	static bool tried;
	int ret;

	if (tried)
		return;
	tried = true;
	ret = handoff();
	if (ret)
		pr_info("ossi-infra: skipped boot clock handoff (%d)\n", ret);
}
#endif
