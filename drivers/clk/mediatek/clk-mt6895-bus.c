// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2021 MediaTek Inc.
 * MT6895 infracfg_ao modem bus gates.
 */

#include <linux/clk-provider.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/platform_device.h>

#include <dt-bindings/clock/mt6895-clk.h>

#include "clk-gate.h"
#include "clk-mtk.h"

static const struct mtk_gate_regs ifrao_regs[] = {
	[1] = { .set_ofs = 0x88, .clr_ofs = 0x8c, .sta_ofs = 0x94 },
	[2] = { .set_ofs = 0xa4, .clr_ofs = 0xa8, .sta_ofs = 0xac },
	[3] = { .set_ofs = 0xc0, .clr_ofs = 0xc4, .sta_ofs = 0xc8 },
	[4] = { .set_ofs = 0xe0, .clr_ofs = 0xe4, .sta_ofs = 0xe8 },
};

#define GATE_IFRAO(_bank, _id, _name, _parent, _bit) \
	GATE_MTK(_id, _name, _parent, &ifrao_regs[_bank], _bit, \
		 &mtk_clk_gate_ops_setclr)

static const struct mtk_gate ifrao_clks[] = {
	GATE_IFRAO(1, CLK_IFRAO_CCIF1_AP, "ifrao_ccif1_ap", "axi_ck", 12),
	GATE_IFRAO(1, CLK_IFRAO_CCIF1_MD, "ifrao_ccif1_md", "axi_ck", 13),
	GATE_IFRAO(1, CLK_IFRAO_CCIF_AP, "ifrao_ccif_ap", "axi_ck", 23),
	GATE_IFRAO(1, CLK_IFRAO_CCIF_MD, "ifrao_ccif_md", "axi_ck", 26),
	GATE_IFRAO(2, CLK_IFRAO_CLDMA_BCLK, "ifrao_cldmabclk", "axi_ck", 3),
	GATE_IFRAO(3, CLK_IFRAO_CCIF5_MD, "ifrao_ccif5_md", "axi_ck", 10),
	GATE_IFRAO(3, CLK_IFRAO_CCIF2_AP, "ifrao_ccif2_ap", "axi_ck", 16),
	GATE_IFRAO(3, CLK_IFRAO_CCIF2_MD, "ifrao_ccif2_md", "axi_ck", 17),
	GATE_IFRAO(3, CLK_IFRAO_DPMAIF_MAIN, "ifrao_dpmaif_main", "dpmaif_main_ck", 26),
	GATE_IFRAO(3, CLK_IFRAO_CCIF4_MD, "ifrao_ccif4_md", "axi_ck", 29),
	GATE_IFRAO(4, CLK_IFRAO_RG_MMW_DPMAIF26M_CK, "ifrao_dpmaif_26m", "f26m_ck", 17),
};

static void mt6895_bus_unregister(void *data)
{
	mtk_clk_unregister_gates(ifrao_clks, ARRAY_SIZE(ifrao_clks), data);
}

static int mt6895_bus_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct clk_hw_onecell_data *data;
	int ret;

	/* Keep the binding IDs sparse and leave unrelated firmware gates alone. */
	data = mtk_devm_alloc_clk_data(dev, CLK_IFRAO_NR_CLK);
	if (!data)
		return -ENOMEM;

	ret = mtk_clk_register_gates(dev, dev->of_node, ifrao_clks,
				     ARRAY_SIZE(ifrao_clks), data);
	if (ret)
		return ret;

	ret = devm_add_action_or_reset(dev, mt6895_bus_unregister, data);
	if (ret)
		return ret;

	return devm_of_clk_add_hw_provider(dev, of_clk_hw_onecell_get, data);
}

static const struct of_device_id mt6895_bus_match[] = {
	{ .compatible = "mediatek,mt6895-infracfg-ao" },
	{ }
};
MODULE_DEVICE_TABLE(of, mt6895_bus_match);

static struct platform_driver mt6895_bus_driver = {
	.probe = mt6895_bus_probe,
	.driver = {
		.name = "clk-mt6895-bus",
		.of_match_table = mt6895_bus_match,
	},
};

static int __init mt6895_bus_init(void)
{
	return platform_driver_register(&mt6895_bus_driver);
}
arch_initcall(mt6895_bus_init);

MODULE_DESCRIPTION("MediaTek MT6895 modem bus clocks");
MODULE_LICENSE("GPL");
