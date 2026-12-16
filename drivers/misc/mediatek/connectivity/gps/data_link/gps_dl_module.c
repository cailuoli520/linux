/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (c) 2019 - 2021 MediaTek Inc.
 */

#include <linux/module.h>

#include "gps_drv_init.h"
#include "gps_data_link_devices.h"

int mtk_wcn_gpsdl_drv_init(void)
{
	return mtk_gps_data_link_devices_init();
}

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Hua Fu");
