// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2019 MediaTek Inc.
 * MediaTek PWM infrared transmitter.
 */

#include <linux/math.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/pinctrl/consumer.h>
#include <linux/platform_device.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>
#include <media/rc-core.h>

#include <mt-plat/mtk_pwm.h>

struct mtk_pwm_ir {
	struct mtk_pwm *pwm;
	struct regulator *supply;
	struct pinctrl *pinctrl;
	struct pinctrl_state *idle;
	struct pinctrl_state *active;
	u32 channel;
	u32 invert;
	u32 carrier;
	u32 duty;
};

static int mtk_pwm_ir_set_carrier(struct rc_dev *rcdev, u32 carrier)
{
	struct mtk_pwm_ir *ir = rcdev->priv;

	if (!carrier || carrier > MTK_PWM_CLK_HZ / 2)
		return -EINVAL;
	ir->carrier = carrier;
	return 0;
}

static int mtk_pwm_ir_set_duty(struct rc_dev *rcdev, u32 duty)
{
	struct mtk_pwm_ir *ir = rcdev->priv;

	if (!duty || duty >= 100)
		return -EINVAL;
	ir->duty = duty;
	return 0;
}

static unsigned int mtk_pwm_ir_cycles(unsigned int usecs, unsigned int period)
{
	/* LIRC limits the entire waveform to IR_MAX_DURATION (one second). */
	return DIV_ROUND_CLOSEST(usecs * (MTK_PWM_CLK_HZ / USEC_PER_SEC), period);
}

static int mtk_pwm_ir_tx(struct rc_dev *rcdev, unsigned int *txbuf, unsigned int count)
{
	struct mtk_pwm_ir *ir = rcdev->priv;
	unsigned int slots, high, ticks, period, bits = 0, words, pos = 0, i;
	u32 *data;
	int ret, err;

	/* Use the shortest pattern for this duty, e.g. one high and two low for 33%. */
	for (slots = 2; slots <= 100; slots++) {
		high = DIV_ROUND_CLOSEST(slots * ir->duty, 100U);
		if (DIV_ROUND_CLOSEST(high * 100U, slots) == ir->duty)
			break;
	}

	if (ir->carrier > MTK_PWM_CLK_HZ / slots)
		return -EINVAL;
	ticks = DIV_ROUND_CLOSEST(MTK_PWM_CLK_HZ, ir->carrier * slots);
	if (ticks - 1 > U16_MAX)
		return -EINVAL;
	period = ticks * slots;

	for (i = 0; i < count; i++)
		bits += mtk_pwm_ir_cycles(txbuf[i], period) * slots;
	words = DIV_ROUND_UP(bits, 32);
	if (!words || words > U16_MAX)
		return -EINVAL;

	data = kcalloc(words, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	/* LIRC alternates pulses and spaces. PWM consumes each word LSB first. */
	for (i = 0; i < count; i++) {
		unsigned int cycles = mtk_pwm_ir_cycles(txbuf[i], period);

		if (i & 1) {
			pos += cycles * slots;
			continue;
		}

		while (cycles--) {
			unsigned int j;

			for (j = 0; j < high; j++)
				data[(pos + j) / 32] |= BIT((pos + j) % 32);
			pos += slots;
		}
	}

	if (ir->invert)
		for (i = 0; i < words; i++)
			data[i] = ~data[i];

	ret = regulator_enable(ir->supply);
	if (ret)
		goto free_data;

	ret = pinctrl_select_state(ir->pinctrl, ir->active);
	if (!ret)
		ret = mtk_pwm_send(ir->pwm, ir->channel, data, words, ticks);

	err = pinctrl_select_state(ir->pinctrl, ir->idle);
	if (!ret)
		ret = err;
	err = regulator_disable(ir->supply);
	if (!ret)
		ret = err;

free_data:
	kfree(data);
	if (ret)
		return ret;
	return count;
}

static int mtk_pwm_ir_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mtk_pwm_ir *ir;
	struct rc_dev *rcdev;
	int ret;

	ir = devm_kzalloc(dev, sizeof(*ir), GFP_KERNEL);
	if (!ir)
		return -ENOMEM;

	if (of_property_read_u32(dev->of_node, "pwm_ch", &ir->channel) ||
	    ir->channel >= MTK_PWM_CHANNELS)
		return -EINVAL;
	of_property_read_u32(dev->of_node, "pwm_data_invert", &ir->invert);
	ir->carrier = 38000;
	ir->duty = 33;

	ir->pwm = mtk_pwm_get(dev);
	if (IS_ERR(ir->pwm))
		return dev_err_probe(dev, PTR_ERR(ir->pwm), "missing PWM controller\n");

	ir->supply = devm_regulator_get(dev, "pwm");
	if (IS_ERR(ir->supply))
		return dev_err_probe(dev, PTR_ERR(ir->supply), "missing LED supply\n");

	ir->pinctrl = devm_pinctrl_get(dev);
	if (IS_ERR(ir->pinctrl))
		return dev_err_probe(dev, PTR_ERR(ir->pinctrl), "missing LED pinctrl\n");
	ir->idle = pinctrl_lookup_state(ir->pinctrl, "irtx_gpio_led_default");
	if (IS_ERR(ir->idle))
		return PTR_ERR(ir->idle);
	ir->active = pinctrl_lookup_state(ir->pinctrl, "irtx_gpio_led_set");
	if (IS_ERR(ir->active))
		return PTR_ERR(ir->active);
	ret = pinctrl_select_state(ir->pinctrl, ir->idle);
	if (ret)
		return ret;

	rcdev = devm_rc_allocate_device(dev, RC_DRIVER_IR_RAW_TX);
	if (!rcdev)
		return -ENOMEM;

	rcdev->priv = ir;
	rcdev->driver_name = "mtk-pwm-ir-tx";
	rcdev->device_name = "MTK PWM IR Transmitter";
	rcdev->tx_ir = mtk_pwm_ir_tx;
	rcdev->s_tx_carrier = mtk_pwm_ir_set_carrier;
	rcdev->s_tx_duty_cycle = mtk_pwm_ir_set_duty;

	return devm_rc_register_device(dev, rcdev);
}

static const struct of_device_id mtk_pwm_ir_match[] = {
	{ .compatible = "mediatek,irtx-pwm" },
	{ }
};
MODULE_DEVICE_TABLE(of, mtk_pwm_ir_match);

static struct platform_driver mtk_pwm_ir_driver = {
	.probe = mtk_pwm_ir_probe,
	.driver = {
		.name = "mtk-pwm-ir-tx",
		.of_match_table = mtk_pwm_ir_match,
	},
};
module_platform_driver(mtk_pwm_ir_driver);

MODULE_DESCRIPTION("MediaTek PWM infrared transmitter");
MODULE_LICENSE("GPL");
