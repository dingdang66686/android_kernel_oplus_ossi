// SPDX-License-Identifier: GPL-2.0
// MT6893 display clocks. Gate assignments from MediaTek clk-mt6893-mm.c.
// Copyright (c) 2020 MediaTek Inc.
// Original author: Owen Chen <owen.chen@mediatek.com>

#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include "clk-gate.h"
#include "mt6893-clk.h"
#include "../../../cpuidle/ossi-lpm/pll.h"

struct mm_gate {
	const char *name, *parent;
	u16 status;
	u8 bit;
};

static const struct mm_gate gates[CLK_MM_NR_CLK] = {
	[CLK_MM_DISP_RSZ0] = { "mm_disp_rsz0", "disp_ck", 0x100, 0 },
	[CLK_MM_DISP_RSZ1] = { "mm_disp_rsz1", "disp_ck", 0x100, 1 },
	[CLK_MM_DISP_OVL0] = { "mm_disp_ovl0", "disp_ck", 0x100, 2 },
	[CLK_MM_INLINE] = { "mm_inline", "disp_ck", 0x100, 3 },
	[CLK_MM_MDP_TDSHP4] = { "mm_mdp_tdshp4", "disp_ck", 0x100, 4 },
	[CLK_MM_MDP_TDSHP5] = { "mm_mdp_tdshp5", "disp_ck", 0x100, 5 },
	[CLK_MM_MDP_AAL4] = { "mm_mdp_aal4", "disp_ck", 0x100, 6 },
	[CLK_MM_MDP_AAL5] = { "mm_mdp_aal5", "disp_ck", 0x100, 7 },
	[CLK_MM_MDP_HDR4] = { "mm_mdp_hdr4", "disp_ck", 0x100, 8 },
	[CLK_MM_MDP_HDR5] = { "mm_mdp_hdr5", "disp_ck", 0x100, 9 },
	[CLK_MM_MDP_RSZ4] = { "mm_mdp_rsz4", "disp_ck", 0x100, 10 },
	[CLK_MM_MDP_RSZ5] = { "mm_mdp_rsz5", "disp_ck", 0x100, 11 },
	[CLK_MM_MDP_RDMA4] = { "mm_mdp_rdma4", "disp_ck", 0x100, 12 },
	[CLK_MM_MDP_RDMA5] = { "mm_mdp_rdma5", "disp_ck", 0x100, 13 },
	[CLK_MM_DISP_FAKE_ENG0] = { "mm_disp_fake_eng0", "disp_ck", 0x100, 14 },
	[CLK_MM_DISP_FAKE_ENG1] = { "mm_disp_fake_eng1", "disp_ck", 0x100, 15 },
	[CLK_MM_DISP_OVL0_2L] = { "mm_disp_ovl0_2l", "disp_ck", 0x100, 16 },
	[CLK_MM_DISP_OVL1_2L] = { "mm_disp_ovl1_2l", "disp_ck", 0x100, 17 },
	[CLK_MM_DISP_OVL2_2L] = { "mm_disp_ovl2_2l", "disp_ck", 0x100, 18 },
	[CLK_MM_DISP_MUTEX] = { "mm_disp_mutex", "disp_ck", 0x100, 19 },
	[CLK_MM_DISP_OVL1] = { "mm_disp_ovl1", "disp_ck", 0x100, 20 },
	[CLK_MM_DISP_OVL3_2L] = { "mm_disp_ovl3_2l", "disp_ck", 0x100, 21 },
	[CLK_MM_DISP_CCORR0] = { "mm_disp_ccorr0", "disp_ck", 0x100, 22 },
	[CLK_MM_DISP_CCORR1] = { "mm_disp_ccorr1", "disp_ck", 0x100, 23 },
	[CLK_MM_DISP_COLOR0] = { "mm_disp_color0", "disp_ck", 0x100, 24 },
	[CLK_MM_DISP_COLOR1] = { "mm_disp_color1", "disp_ck", 0x100, 25 },
	[CLK_MM_DISP_POSTMASK0] = { "mm_disp_postmask0", "disp_ck", 0x100, 26 },
	[CLK_MM_DISP_POSTMASK1] = { "mm_disp_postmask1", "disp_ck", 0x100, 27 },
	[CLK_MM_DISP_DITHER0] = { "mm_disp_dither0", "disp_ck", 0x100, 28 },
	[CLK_MM_DISP_DITHER1] = { "mm_disp_dither1", "disp_ck", 0x100, 29 },
	[CLK_MM_DSI0_MM_CLK] = { "mm_dsi0_mm_clk", "disp_ck", 0x100, 30 },
	[CLK_MM_DSI1_MM_CLK] = { "mm_dsi1_mm_clk", "disp_ck", 0x100, 31 },
	[CLK_MM_DISP_GAMMA0] = { "mm_disp_gamma0", "disp_ck", 0x110, 0 },
	[CLK_MM_DISP_GAMMA1] = { "mm_disp_gamma1", "disp_ck", 0x110, 1 },
	[CLK_MM_DISP_AAL0] = { "mm_disp_aal0", "disp_ck", 0x110, 2 },
	[CLK_MM_DISP_AAL1] = { "mm_disp_aal1", "disp_ck", 0x110, 3 },
	[CLK_MM_DISP_WDMA0] = { "mm_disp_wdma0", "disp_ck", 0x110, 4 },
	[CLK_MM_DISP_WDMA1] = { "mm_disp_wdma1", "disp_ck", 0x110, 5 },
	[CLK_MM_DISP_UFBC_WDMA0] = { "mm_disp_ufbc_wdma0", "disp_ck", 0x110, 6 },
	[CLK_MM_DISP_UFBC_WDMA1] = { "mm_disp_ufbc_wdma1", "disp_ck", 0x110, 7 },
	[CLK_MM_DISP_RDMA0] = { "mm_disp_rdma0", "disp_ck", 0x110, 8 },
	[CLK_MM_DISP_RDMA1] = { "mm_disp_rdma1", "disp_ck", 0x110, 9 },
	[CLK_MM_DISP_RDMA4] = { "mm_disp_rdma4", "disp_ck", 0x110, 10 },
	[CLK_MM_DISP_RDMA5] = { "mm_disp_rdma5", "disp_ck", 0x110, 11 },
	[CLK_MM_DISP_DSC_WRAP] = { "mm_disp_dsc_wrap", "disp_ck", 0x110, 12 },
	[CLK_MM_DP_INTF_MM_CLK] = { "mm_dp_intf_mm_clk", "disp_ck", 0x110, 13 },
	[CLK_MM_DISP_MERGE0] = { "mm_disp_merge0", "disp_ck", 0x110, 14 },
	[CLK_MM_DISP_MERGE1] = { "mm_disp_merge1", "disp_ck", 0x110, 15 },
	[CLK_MM_SMI_COMMON] = { "mm_smi_common", "disp_ck", 0x110, 19 },
	[CLK_MM_SMI_GALS] = { "mm_smi_gals", "disp_ck", 0x110, 23 },
	[CLK_MM_SMI_INFRA] = { "mm_smi_infra", "disp_ck", 0x110, 27 },
	[CLK_MM_SMI_IOMMU] = { "mm_smi_iommu", "disp_ck", 0x110, 31 },
	[CLK_MM_DSI0_INTF_CLK] = { "mm_dsi0_intf_clk", "disp_ck", 0x1a0, 0 },
	[CLK_MM_DSI1_INTF_CLK] = { "mm_dsi1_intf_clk", "disp_ck", 0x1a0, 8 },
	[CLK_MM_DP_INTF_INTF_CLK] = { "mm_dp_intf_intf_clk", "dp_ck", 0x1a0, 16 },
	[CLK_MM_CK_26_MHZ] = { "mm_26_mhz", "f26m_ck", 0x1a0, 24 },
	[CLK_MM_CK_32_KHZ] = { "mm_32_khz", "frtc_ck", 0x1a0, 25 },
};

static void mt6893_mm_release_parent(void *data)
{
	if (!IS_REACHABLE(CONFIG_ARM_PSCI_CPUIDLE) || ossi_disp_clock_unregister(data))
		clk_disable_unprepare(data);
	clk_put(data);
}

/*
 * The retained display uses live firmware clocks. Register them without
 * toggling gates at probe or letting disable_unused tear down the scanout.
 * Only a consumer holding the display power domain may switch its gate.
 */
static int mt6893_mm_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->parent->of_node;
	struct clk_hw_onecell_data *data;
	struct mtk_clk_gate *cg;
	struct clk *shared;
	struct regmap *map;
	unsigned int i;
	unsigned long disp_rate;
	int ret;

	if (!of_device_is_compatible(np, "mediatek,mt6893-mmsys"))
		return -ENODEV;
	map = syscon_node_to_regmap(np);
	if (IS_ERR(map))
		return dev_err_probe(dev, PTR_ERR(map), "syscon unavailable\n");
	data = devm_kzalloc(dev, struct_size(data, hws, ARRAY_SIZE(gates)), GFP_KERNEL);
	cg = devm_kcalloc(dev, ARRAY_SIZE(gates), sizeof(*cg), GFP_KERNEL);
	if (!data || !cg)
		return -ENOMEM;
	data->num = ARRAY_SIZE(gates);

	for (i = 0; i < data->num; i++) {
		const struct mm_gate *g = &gates[i];
		struct clk_init_data init = {
			.name = g->name,
			.ops = &mtk_clk_gate_ops_setclr,
			.parent_names = &g->parent,
			.num_parents = 1,
			.flags = CLK_IGNORE_UNUSED,
		};
		/* Stock 4.19 leaves the four shared SMI gates enabled on put.
		 * Their interconnect and IOMMU users have not migrated yet.
		 */
		if (i >= CLK_MM_SMI_COMMON && i <= CLK_MM_SMI_IOMMU)
			init.ops = &mtk_clk_gate_ops_setclr_dummy;
		if (!g->name || !g->parent || g->bit >= 32)
			return -EINVAL;
		cg[i].regmap = map;
		cg[i].sta_ofs = g->status;
		cg[i].set_ofs = g->status + 4;
		cg[i].clr_ofs = g->status + 8;
		cg[i].bit = g->bit;
		cg[i].hw.init = &init;
		ret = devm_clk_hw_register(dev, &cg[i].hw);
		if (ret)
			return dev_err_probe(dev, ret, "gate %s\n", g->name);
		data->hws[i] = &cg[i].hw;
		if (!clk_hw_get_parent(data->hws[i]))
			return dev_err_probe(dev, -EPROBE_DEFER, "parent %s\n", g->parent);
	}
	/*
	 * SMI gates above stay open even after the last runtime PM put.
	 * Keep their source while DISP is retained for multimedia users.
	 * Otherwise the last CRTC put would gate disp_sel underneath them.
	 */
	shared = clk_hw_get_clk(clk_hw_get_parent(data->hws[CLK_MM_SMI_COMMON]),
				"disp-smi");
	if (IS_ERR(shared))
		return dev_err_probe(dev, PTR_ERR(shared), "SMI parent unavailable\n");
	ret = clk_prepare_enable(shared);
	if (ret) {
		clk_put(shared);
		return dev_err_probe(dev, ret, "SMI parent enable\n");
	}
	if (IS_REACHABLE(CONFIG_ARM_PSCI_CPUIDLE)) {
		ret = ossi_disp_clock_register(shared);
		if (ret) {
			clk_disable_unprepare(shared);
			clk_put(shared);
			return ret;
		}
	}
	ret = devm_add_action_or_reset(dev, mt6893_mm_release_parent, shared);
	if (ret)
		return ret;

	disp_rate = clk_hw_get_rate(data->hws[CLK_MM_DISP_MUTEX]);
	dev_info(dev, "%u MMSYS gates, disp_ck=%lu Hz\n", data->num, disp_rate);
	return devm_of_clk_add_hw_provider(dev, of_clk_hw_onecell_get, data);
}

static struct platform_driver mt6893_mm_driver = {
	.probe = mt6893_mm_probe,
	.driver = {
		.name = "clk-mt6893-mm",
		.suppress_bind_attrs = true,
	},
};
module_platform_driver(mt6893_mm_driver);
MODULE_ALIAS("platform:clk-mt6893-mm");
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("MediaTek MT6893 MMSYS clock gates");
