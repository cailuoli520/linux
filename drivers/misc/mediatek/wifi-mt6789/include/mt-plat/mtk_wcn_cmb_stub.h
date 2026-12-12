/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _MTK_WCN_CMB_STUB_H_
#define _MTK_WCN_CMB_STUB_H_

#include <linux/pm.h>

enum CMB_STUB_AIF_X { CMB_STUB_AIF_0, CMB_STUB_AIF_1, CMB_STUB_AIF_2, CMB_STUB_AIF_3, CMB_STUB_AIF_4, CMB_STUB_AIF_MAX };
enum CMB_STUB_AIF_CTRL { CMB_STUB_AIF_CTRL_DIS, CMB_STUB_AIF_CTRL_EN, CMB_STUB_AIF_CTRL_MAX };
enum COMBO_FUNC_TYPE { COMBO_FUNC_TYPE_BT, COMBO_FUNC_TYPE_FM, COMBO_FUNC_TYPE_GPS, COMBO_FUNC_TYPE_WIFI, COMBO_FUNC_TYPE_WMT, COMBO_FUNC_TYPE_STP, COMBO_FUNC_TYPE_NUM };
enum COMBO_IF { COMBO_IF_UART, COMBO_IF_MSDC, COMBO_IF_BTIF, COMBO_IF_MAX };

typedef void (*wmt_bgf_eirq_cb)(void);
typedef int (*wmt_aif_ctrl_cb)(enum CMB_STUB_AIF_X, enum CMB_STUB_AIF_CTRL);
typedef void (*wmt_func_ctrl_cb)(unsigned int, unsigned int);
typedef signed long (*wmt_thermal_query_cb)(void);
typedef int (*wmt_trigger_assert_cb)(void);
typedef int (*wmt_deep_idle_ctrl_cb)(unsigned int);
typedef int (*wmt_func_do_reset)(unsigned int);
typedef void (*wmt_clock_fail_dump_cb)(void);
typedef void (*msdc_sdio_irq_handler_t)(void *);
typedef void (*pm_callback_t)(pm_message_t, void *);

struct sdio_ops { void (*sdio_request_eirq)(msdc_sdio_irq_handler_t, void *); void (*sdio_enable_eirq)(void); void (*sdio_disable_eirq)(void); void (*sdio_register_pm)(pm_callback_t, void *); };
struct _CMB_STUB_CB_ { unsigned int size; wmt_aif_ctrl_cb aif_ctrl_cb; wmt_func_ctrl_cb func_ctrl_cb; wmt_thermal_query_cb thermal_query_cb; wmt_trigger_assert_cb trigger_assert_cb; wmt_deep_idle_ctrl_cb deep_idle_ctrl_cb; wmt_func_do_reset wmt_do_reset_cb; wmt_clock_fail_dump_cb clock_fail_dump_cb; };

extern struct sdio_ops mt_sdio_ops[4];
extern int mtk_wcn_cmb_stub_reg(struct _CMB_STUB_CB_ *);
extern int mtk_wcn_cmb_stub_unreg(void);
extern int mtk_wcn_cmb_stub_aif_ctrl(enum CMB_STUB_AIF_X, enum CMB_STUB_AIF_CTRL);
static inline int mtk_wcn_cmb_stub_audio_ctrl(enum CMB_STUB_AIF_X state) { return 0; }
extern int mt_combo_plt_enter_deep_idle(enum COMBO_IF);
extern int mt_combo_plt_exit_deep_idle(enum COMBO_IF);
extern void mtk_wcn_cmb_stub_func_ctrl(unsigned int, unsigned int);
extern int mtk_wcn_cmb_stub_query_ctrl(void);
extern int mtk_wcn_cmb_stub_trigger_assert(void);
extern void mtk_wcn_cmb_stub_clock_fail_dump(void);
extern int board_sdio_ctrl(unsigned int, unsigned int);
extern int mtk_wcn_sdio_irq_flag_set(int);
extern int mtk_wcn_wmt_chipid_query(void);
extern void mtk_wcn_wmt_set_chipid(int);
extern unsigned int mtk_uart_pdn_enable(char *, int);

#endif
