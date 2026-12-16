// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2019 MediaTek Inc.
 * MT6895 PWM v2 memory mode for hardware-timed infrared waveforms.
 */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/math.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/slab.h>

#include <mt-plat/mtk_pwm.h>

#define PWM_ENABLE		0x00
#define PWM_CHANNEL(n)		(0x80 + (n) * 0x40)
#define PWM_CON			0x00
#define PWM_CON_MEMORY		BIT(5)
#define PWM_CON_STOP_BIT_31	GENMASK(13, 9)
#define PWM_HDURATION		0x04
#define PWM_LDURATION		0x08
#define PWM_GDURATION		0x0c
#define PWM_BUF0_BASE_ADDR	0x10
#define PWM_BUF0_SIZE		0x14
#define PWM_WAVE_NUM		0x28
#define PWM_BUF_BASE_ADDR2	0x3c

static const char * const pwm_clk_names[] = {
	"PWM-main", "PWM-HCLK-main",
	"PWM1-main", "PWM2-main", "PWM3-main", "PWM4-main",
};

struct mtk_pwm {
	struct device *dev;
	void __iomem *base;
	struct regmap *pericfg;
	struct clk_bulk_data clks[ARRAY_SIZE(pwm_clk_names)];
	struct mutex lock; /* shared clock mux and enable register */
	u32 mux_reg;
	u32 mux_sel[MTK_PWM_CHANNELS];
};

struct mtk_pwm *mtk_pwm_get(struct device *consumer)
{
	struct platform_device *pdev;
	struct device_node *np;
	struct mtk_pwm *pwm;

	np = of_parse_phandle(consumer->of_node, "mediatek,pwm", 0);
	if (!np || !of_device_is_compatible(np, "mediatek,pwm")) {
		of_node_put(np);
		return ERR_PTR(-EINVAL);
	}
	pdev = of_find_device_by_node(np);
	of_node_put(np);
	if (!pdev)
		return ERR_PTR(-EPROBE_DEFER);

	/* Keep the controller bound until its IR consumer has gone away. */
	device_lock(&pdev->dev);
	if (!device_is_bound(&pdev->dev))
		pwm = ERR_PTR(-EPROBE_DEFER);
	else if (!device_link_add(consumer, &pdev->dev, DL_FLAG_AUTOREMOVE_CONSUMER))
		pwm = ERR_PTR(-EINVAL);
	else
		pwm = platform_get_drvdata(pdev);
	device_unlock(&pdev->dev);

	put_device(&pdev->dev);
	return pwm;
}
EXPORT_SYMBOL_GPL(mtk_pwm_get);

int mtk_pwm_send(struct mtk_pwm *pwm, unsigned int channel, u32 *data,
		 unsigned int words, unsigned int ticks)
{
	void __iomem *base;
	dma_addr_t addr;
	unsigned long usecs;
	u32 sel, enable, hi;
	size_t size;
	int ret;

	if (channel >= MTK_PWM_CHANNELS || !words || words > U16_MAX ||
	    !ticks || ticks - 1 > U16_MAX)
		return -EINVAL;

	size = words * sizeof(*data);
	addr = dma_map_single(pwm->dev, data, size, DMA_TO_DEVICE);
	if (dma_mapping_error(pwm->dev, addr))
		return -EIO;

	mutex_lock(&pwm->lock);
	/* MT6895 gates the four feedback clocks as a group. */
	ret = clk_bulk_prepare_enable(ARRAY_SIZE(pwm->clks), pwm->clks);
	if (ret)
		goto unmap;

	enable = readl(pwm->base + PWM_ENABLE);
	if (enable & BIT(channel)) {
		ret = -EBUSY;
		goto disable_clks;
	}

	/* Select source 1 (26 MHz) for both BCLK and the channel. */
	sel = pwm->mux_sel[channel];
	ret = regmap_update_bits(pwm->pericfg, pwm->mux_reg, sel | (sel << 1), sel);
	if (ret)
		goto disable_clks;

	base = pwm->base + PWM_CHANNEL(channel);
	writel(PWM_CON_MEMORY | PWM_CON_STOP_BIT_31, base + PWM_CON);
	writel(ticks - 1, base + PWM_HDURATION);
	writel(ticks - 1, base + PWM_LDURATION);
	writel(0, base + PWM_GDURATION);
	writel(lower_32_bits(addr), base + PWM_BUF0_BASE_ADDR);
	hi = readl(base + PWM_BUF_BASE_ADDR2) & ~GENMASK(3, 0);
	writel(hi | upper_32_bits(addr), base + PWM_BUF_BASE_ADDR2);
	writel(words, base + PWM_BUF0_SIZE);
	writel(1, base + PWM_WAVE_NUM);
	writel(enable | BIT(channel), pwm->base + PWM_ENABLE);

	/* Include the last padded word and allow outstanding DMA to drain. */
	usecs = DIV_ROUND_UP_ULL((u64)words * 32 * ticks, MTK_PWM_CLK_HZ / USEC_PER_SEC);
	usleep_range(usecs, usecs + 100);
	writel(enable, pwm->base + PWM_ENABLE);
	usleep_range(1000, 1100);

disable_clks:
	clk_bulk_disable_unprepare(ARRAY_SIZE(pwm->clks), pwm->clks);
unmap:
	mutex_unlock(&pwm->lock);
	dma_unmap_single(pwm->dev, addr, size, DMA_TO_DEVICE);
	return ret;
}
EXPORT_SYMBOL_GPL(mtk_pwm_send);

static int mtk_pwm_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	struct mtk_pwm *pwm;
	u32 version, bclk, shift;
	unsigned int i;
	int ret;

	if (of_property_read_u32(np, "mediatek,pwm-version", &version) || version != 2)
		return -ENODEV;

	pwm = devm_kzalloc(dev, sizeof(*pwm), GFP_KERNEL);
	if (!pwm)
		return -ENOMEM;
	pwm->dev = dev;
	mutex_init(&pwm->lock);

	pwm->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(pwm->base))
		return PTR_ERR(pwm->base);

	pwm->pericfg = syscon_regmap_lookup_by_phandle(np, "pwmsrcclk");
	if (IS_ERR(pwm->pericfg))
		return dev_err_probe(dev, PTR_ERR(pwm->pericfg), "missing PWM mux\n");

	if (of_property_read_u32(np, "mediatek,pwm-topclk-ctl-reg", &pwm->mux_reg) ||
	    of_property_read_u32(np, "mediatek,pwm-bclk-sw-ctrl-offset", &bclk) ||
	    bclk > 30)
		return -EINVAL;

	for (i = 0; i < MTK_PWM_CHANNELS; i++) {
		char prop[48];

		snprintf(prop, sizeof(prop), "mediatek,pwm%u-bclk-sw-ctrl-offset", i + 1);
		if (of_property_read_u32(np, prop, &shift) || shift > 30)
			return -EINVAL;
		pwm->mux_sel[i] = BIT(bclk) | BIT(shift);
	}

	for (i = 0; i < ARRAY_SIZE(pwm->clks); i++)
		pwm->clks[i].id = pwm_clk_names[i];
	ret = devm_clk_bulk_get(dev, ARRAY_SIZE(pwm->clks), pwm->clks);
	if (ret)
		return dev_err_probe(dev, ret, "missing PWM clocks\n");

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(36));
	if (ret)
		return ret;

	platform_set_drvdata(pdev, pwm);
	return 0;
}

static const struct of_device_id mtk_pwm_of_match[] = {
	{ .compatible = "mediatek,pwm" },
	{ }
};
MODULE_DEVICE_TABLE(of, mtk_pwm_of_match);

static struct platform_driver mtk_pwm_driver = {
	.probe = mtk_pwm_probe,
	.driver = {
		.name = "mt-pwm",
		.of_match_table = mtk_pwm_of_match,
	},
};
module_platform_driver(mtk_pwm_driver);

MODULE_DESCRIPTION("MediaTek MT6895 memory-mode PWM");
MODULE_LICENSE("GPL");
