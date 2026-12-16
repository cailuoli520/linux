# SPDX-License-Identifier: GPL-2.0
# Keep the CCCI library, network device and modem on the same vendor ABI.
ccci_dir := $(srctree)/drivers/misc/mediatek
ccflags-y += -I$(ccci_dir)/ccci-include -I$(ccci_dir)/ccci_util -I$(ccci_dir)/ccmni
ccflags-y += -I$(ccci_dir)/eccci -I$(ccci_dir)/eccci/inc -I$(ccci_dir)/eccci/platform
ccflags-y += -I$(ccci_dir)/eccci/hif -I$(ccci_dir)/eccci/port -I$(ccci_dir)/eccci/fsm
ccflags-y += -I$(ccci_dir)/eccci/udc -I$(ccci_dir)/eccci/udc/udc_lib_inc

# The SCP bridge uses the vendor module registration API even when built in.
ccflags-y += -DCCCI_KMODULE_ENABLE -DCCCI_CCMNI_MODULE -DMET_USER_EVENT_SUPPORT
ccflags-y += -DCONFIG_MTK_ECCCI_DRIVER -DCONFIG_MTK_ECCCI_CLDMA
ccflags-y += -DCONFIG_MTK_NET_CCMNI -DCONFIG_MTK_CCCI_DEVICES
