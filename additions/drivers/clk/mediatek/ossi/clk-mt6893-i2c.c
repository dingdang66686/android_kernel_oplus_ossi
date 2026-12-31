// SPDX-License-Identifier: GPL-2.0-only
/* AP I2C gates for the MT6893 board peripherals. */
#include <linux/module.h>
#include <linux/of.h>
#include "clk-mtk.h"
#include "clk-gate.h"
#include "mt6893-clk.h"

static const struct mtk_gate_regs imp_regs = {
	.set_ofs = 0xe08, .clr_ofs = 0xe04, .sta_ofs = 0xe00,
};

static const struct mtk_gate impc_gates[] = {
	GATE_MTK(CLK_IMPC_AP_I2C0_RO, "impc_ap_i2c0_ro", "i2c_ck",
		 &imp_regs, 0, &mtk_clk_gate_ops_setclr),
};

static const struct mtk_gate impn_gates[] = {
	GATE_MTK(CLK_IMPN_AP_I2C5_RO, "impn_ap_i2c5_ro", "i2c_ck",
		 &imp_regs, 0, &mtk_clk_gate_ops_setclr),
};

static const struct mtk_gate imps_gates[] = {
	GATE_MTK(CLK_IMPS_AP_I2C1_RO, "imps_ap_i2c1_ro", "i2c_ck",
		 &imp_regs, 0, &mtk_clk_gate_ops_setclr),
	GATE_MTK(CLK_IMPS_AP_I2C7_RO, "imps_ap_i2c7_ro", "i2c_ck",
		 &imp_regs, 3, &mtk_clk_gate_ops_setclr),
	GATE_MTK(CLK_IMPS_AP_I2C2_RO, "imps_ap_i2c2_ro", "i2c_ck",
		 &imp_regs, 1, &mtk_clk_gate_ops_setclr),
	GATE_MTK(CLK_IMPS_AP_I2C4_RO, "imps_ap_i2c4_ro", "i2c_ck",
		 &imp_regs, 2, &mtk_clk_gate_ops_setclr),
	GATE_MTK(CLK_IMPS_AP_I2C8_RO, "imps_ap_i2c8_ro", "i2c_ck",
		 &imp_regs, 4, &mtk_clk_gate_ops_setclr),
};

static const struct mtk_gate impe_gates[] = {
	GATE_MTK(CLK_IMPE_AP_I2C3_RO, "impe_ap_i2c3_ro", "i2c_ck",
		 &imp_regs, 0, &mtk_clk_gate_ops_setclr),
	GATE_MTK(CLK_IMPE_AP_I2C9_RO, "impe_ap_i2c9_ro", "i2c_ck",
		 &imp_regs, 1, &mtk_clk_gate_ops_setclr),
};

struct mt6893_i2c_clk_desc {
	const struct mtk_gate *gates;
	int num;
};

static const struct mt6893_i2c_clk_desc impc = {
	.gates = impc_gates, .num = ARRAY_SIZE(impc_gates),
};
static const struct mt6893_i2c_clk_desc impn = {
	.gates = impn_gates, .num = ARRAY_SIZE(impn_gates),
};
static const struct mt6893_i2c_clk_desc imps = {
	.gates = imps_gates, .num = ARRAY_SIZE(imps_gates),
};
static const struct mt6893_i2c_clk_desc impe = {
	.gates = impe_gates, .num = ARRAY_SIZE(impe_gates),
};

static int mt6893_i2c_clk_probe(struct platform_device *pdev)
{
	const struct mt6893_i2c_clk_desc *desc =
		of_device_get_match_data(&pdev->dev);
	struct device_node *np = pdev->dev.of_node;
	struct clk_onecell_data *clks;
	unsigned int max_id = 0;
	int i, ret;

	for (i = 0; i < desc->num; i++) {
		if (desc->gates[i].id > max_id)
			max_id = desc->gates[i].id;
	}
	clks = mtk_alloc_clk_data(max_id + 1);
	if (!clks)
		return -ENOMEM;
	ret = mtk_clk_register_gates(np, desc->gates, desc->num, clks);
	if (ret)
		return ret;
	for (i = 0; i < desc->num; i++) {
		if (IS_ERR_OR_NULL(clks->clks[desc->gates[i].id]))
			return -ENODEV;
	}

	return of_clk_add_provider(np, of_clk_src_onecell_get, clks);
}

static const struct of_device_id mt6893_i2c_clk_match[] = {
	{ .compatible = "mediatek,mt6893-imp_iic_wrap_c", .data = &impc },
	{ .compatible = "mediatek,mt6893-imp_iic_wrap_n", .data = &impn },
	{ .compatible = "mediatek,mt6893-imp_iic_wrap_s", .data = &imps },
	{ .compatible = "mediatek,mt6893-imp_iic_wrap_e", .data = &impe },
	{ }
};

static struct platform_driver mt6893_i2c_clk_driver = {
	.probe = mt6893_i2c_clk_probe,
	.driver = {
		.name = "clk-mt6893-i2c",
		.of_match_table = mt6893_i2c_clk_match,
		.suppress_bind_attrs = true,
	},
};
builtin_platform_driver(mt6893_i2c_clk_driver);

MODULE_DESCRIPTION("MediaTek MT6893 AP I2C wrapper clocks");
MODULE_LICENSE("GPL");
