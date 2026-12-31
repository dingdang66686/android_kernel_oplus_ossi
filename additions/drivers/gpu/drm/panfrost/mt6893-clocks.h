/* SPDX-License-Identifier: GPL-2.0-only */
/* MT6893 G77 firmware handoff. The original GPU node references the OPP
 * table, while the three clock inputs live on the gpufreq node. */
#ifndef OSSI_MT6893_CLOCKS_H
#define OSSI_MT6893_CLOCKS_H
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/io.h>
#include <linux/of_address.h>
#include <linux/units.h>

#define OSSI_MFG_BOOT 350000000UL
#define OSSI_MFG_MAX  886000000UL
#define OSSI_MFG_PARK 218400000UL
#define OSSI_MFGPLL_CON0 0x268
#define OSSI_MFGPLL_CON1 0x26c
#define OSSI_MAINPLL_CON0 0x340
#define OSSI_CLK_CFG5 0x60
#define OSSI_PARENT_PLL 1
#define OSSI_PARENT_SUB 3
/* CLK_APMIXED_MFGPLL in the MT6893 one-cell clock binding. */
#define OSSI_APMIXED_MFGPLL 11

struct ossi_mfg {
	struct clk *mux, *main, *sub, *pll;
	void __iomem *apmixed, *top;
	bool fault;
};

static bool ossi_rate_ok(unsigned long measured, unsigned long target)
{
	/* One step of the 14-bit fractional PLL at /4 is under 400 Hz. */
	return measured >= target - 1000 && measured <= target + 1000;
}

static unsigned long ossi_pll_rate(struct ossi_mfg *g)
{
	u32 pll = readl(g->apmixed + OSSI_MFGPLL_CON1);
	unsigned int post = (pll >> 24) & 7;

	return DIV_ROUND_CLOSEST_ULL(26000000ULL * (pll & GENMASK(21, 0)),
				     1U << (14 + post));
}

static bool ossi_mux_at(struct ossi_mfg *g, unsigned int sel)
{
	return ((readl(g->top + OSSI_CLK_CFG5) >> 8) & 0xff) == sel &&
		clk_is_match(clk_get_parent(g->mux),
			     sel == OSSI_PARENT_PLL ? g->main : g->sub);
}

static void ossi_clk_put(void *clk)
{
	clk_put(clk);
}

static int ossi_get_input(struct device *dev, struct device_node *np,
			  const char *name, struct clk **clk)
{
	*clk = of_clk_get_by_name(np, name);
	if (IS_ERR(*clk))
		return PTR_ERR(*clk);
	return devm_add_action_or_reset(dev, ossi_clk_put, *clk);
}

static void __iomem *ossi_clk_regs(struct device *dev, const char *name,
				   resource_size_t addr)
{
	struct device_node *np __free(device_node) =
		of_find_compatible_node(NULL, NULL, name);
	struct resource r;

	if (!np || of_address_to_resource(np, 0, &r) || r.start != addr ||
	    resource_size(&r) < SZ_4K)
		return NULL;
	/* Readback only. CCF owns all writes and the mux update strobe. */
	return devm_ioremap(dev, r.start, SZ_4K);
}

static int ossi_get_clocks(struct device *dev, struct ossi_mfg *g)
{
	struct device_node *np __free(device_node) =
		of_find_compatible_node(NULL, NULL, "mediatek,gpufreq");
	struct device_node *apmixed __free(device_node) =
		of_find_compatible_node(NULL, NULL, "mediatek,mt6893-apmixedsys");
	struct of_phandle_args spec = {
		.np = apmixed, .args_count = 1, .args = { OSSI_APMIXED_MFGPLL },
	};
	struct clk *parent;
	int ret;

	if (!of_machine_is_compatible("oplus,ossi") || !np || !apmixed ||
	    !of_device_is_available(apmixed) ||
	    !of_device_is_available(np))
		return -ENODEV;
	ret = ossi_get_input(dev, np, "clk_mux", &g->mux);
	if (!ret)
		ret = ossi_get_input(dev, np, "clk_main_parent", &g->main);
	if (!ret)
		ret = ossi_get_input(dev, np, "clk_sub_parent", &g->sub);
	if (ret)
		return ret;
	/* mfgpll_ck is a fixed 1:1 factor without CLK_SET_RATE_PARENT. */
	parent = clk_get_parent(g->main);
	if (!parent || strcmp(__clk_get_name(parent), "mfgpll") ||
	    strcmp(__clk_get_name(g->mux), "mfg_sel") ||
	    strcmp(__clk_get_name(g->sub), "mainpll_d5_d2"))
		return -ENODEV;
	/* Acquire a consumer reference from the actual clock provider. */
	g->pll = of_clk_get_from_provider(&spec);
	if (IS_ERR(g->pll))
		return PTR_ERR(g->pll);
	ret = devm_add_action_or_reset(dev, ossi_clk_put, g->pll);
	if (ret)
		return ret;
	if (!clk_is_match(g->pll, parent))
		return -ENODEV;
	g->apmixed = ossi_clk_regs(dev, "mediatek,mt6893-apmixedsys", 0x1000c000);
	g->top = ossi_clk_regs(dev, "mediatek,mt6893-topckgen", 0x10000000);
	if (!g->apmixed || !g->top)
		return -ENODEV;
	if (!ossi_mux_at(g, OSSI_PARENT_PLL) ||
	    !(readl(g->apmixed + OSSI_MFGPLL_CON0) & BIT(0)) ||
	    !(readl(g->apmixed + OSSI_MAINPLL_CON0) & BIT(0)) ||
	    !ossi_rate_ok(ossi_pll_rate(g), OSSI_MFG_BOOT) ||
	    !ossi_rate_ok(clk_get_rate(g->mux), OSSI_MFG_BOOT) ||
	    clk_get_rate(g->sub) != OSSI_MFG_PARK)
		return -ERANGE;
	return 0;
}
#endif
