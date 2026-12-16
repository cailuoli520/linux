/* SPDX-License-Identifier: GPL-2.0 */
/* Copyright (c) 2019 MediaTek Inc. */

#ifndef _MTK_PWM_H
#define _MTK_PWM_H

#include <linux/types.h>

#define MTK_PWM_CHANNELS	4
#define MTK_PWM_CLK_HZ		26000000U

struct device;
struct mtk_pwm;

struct mtk_pwm *mtk_pwm_get(struct device *consumer);
int mtk_pwm_send(struct mtk_pwm *pwm, unsigned int channel, u32 *data,
		 unsigned int words, unsigned int ticks);

#endif
