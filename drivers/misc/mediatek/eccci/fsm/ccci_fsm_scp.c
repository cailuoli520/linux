// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2016 MediaTek Inc.
 */

#ifdef CCCI_KMODULE_ENABLE
#include <linux/string.h>
#include <linux/device.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/of.h>
#endif
#include <linux/clk.h> /* for clk_prepare/un* */
#include <linux/io.h>  /* PEARL-CCIF2: ioremap/readl/writel */
#include <linux/random.h>
#include <linux/err.h>

#include "ccci_config.h"
#include "ccci_common_config.h"
#include "ccci_fsm_internal.h"
#include "md_sys1_platform.h"
#include "modem_sys.h"  /* PEARL-34: ccci_md_get_modem_by_id */

/* PEARL-25: in this tree the SCP driver (CONFIG_MTK_TINYSYS_SCP_SUPPORT) is a
 * standalone module scp.ko, while CCCI is built-in (CONFIG_MTK_CCCI_MAINLINE=y).
 * A built-in object must not reference symbols exported only by a module
 * (scp_A_register_notify / scp_ipidev), or the vmlinux link fails with
 * undefined reference. Only touch these two when SCP is built-in as well.
 */
#if defined(CONFIG_MTK_TINYSYS_SCP_SUPPORT) && \
	!defined(CONFIG_MTK_TINYSYS_SCP_SUPPORT_MODULE)
#define CCCI_SCP_DRIVER_BUILTIN
#endif

/* PEARL-28 stage 1: **the gate is open again**
 * The `#undef CCCI_SCP_DRIVER_BUILTIN` line from round 27 has been removed
 * (see WORKLOG §3.28). It is now exactly on par with #85: the whole chain
 * scp_A_register_notify -> SCP READY -> apsync_event() -> fsm_scp_init0()
 * runs. The only difference was moved into the single mtk_ipi_register()
 * inside fsm_scp_init0(): this round it is replaced with a print. Criteria in
 * the script header comment.
 */

#ifdef FEATURE_SCP_CCCI_SUPPORT
#include "scp_ipi.h"

#ifdef CCCI_KMODULE_ENABLE
void ccci_scp_md_state_sync(int md_state);

/* PEARL-28 stage 2: move the "register IPI_IN_APCCCI_0" action away from
 * "the moment SCP becomes READY", triggering it manually via sysfs (or
 * automatically after READY). The declaration lives here because
 * modem_sys1.c (the sysfs side) calls it, while its definition is near
 * fsm_scp_init0.
 */
int pearl_scp_ipi_register_now(const char *why);
/* PEARL-CCISM: SRAM-channel control message send (defined in ccci_hif_ccif.c) */
extern int md_ccif_send_sram_msg(unsigned char md_id, unsigned int msg);
void pearl_scp_ipi_register_info(int *registered, int *auto_registered,
				int *early_flag);
extern unsigned int pearl_scp_ipi_registered;

struct ccci_fsm_scp ccci_scp_ctl = {
	.md_id = 0,
	.md_state_sync = &ccci_scp_md_state_sync,
};

static struct ccci_clk_node scp_clk_table[] = {
	{ NULL, "infra-ccif2-ap"},
	{ NULL, "infra-ccif2-md"},
};

void ccci_scp_md_state_sync(int md_state)
{
	schedule_work(&ccci_scp_ctl.scp_md_state_sync_work);
}


/* PEARL-25: this used to define a second copy of ccci_debug_enable. The vendor
 * ccci_fsm_scp.o is a standalone module so there was no conflict; after this
 * tree merged it into the built-in ccci_md_all, it collided with the
 * same-named definition at ccci_core.c:37 during the vmlinux.o link:
 * "duplicate symbol: ccci_debug_enable". ccci_debug.h already has the extern
 * declaration, so use the copy in ccci_core.c. */
#endif

static atomic_t scp_state = ATOMIC_INIT(SCP_CCCI_STATE_INVALID);

/* PEARL-28: **deferred** implementation of IPI_IN_APCCCI_0 registration.
 *
 * Stage 1 proved that "this one registration" is the culprit that killed the
 * modem (see WORKLOG §3.28); stage 2 moves it out of fsm_scp_init0() (SCP
 * READY, ~4.15s, pressed right onto the modem's HS1 bring-up window) to a
 * moment **we choose**:
 *   * manual: echo 1 > /sys/kernel/ccci/mdsys1/scp_ipi_register
 *   * auto: with pearl_scp_ipi_autoreg=1, register after md_state syncs to READY
 * Idempotent: scp_register_done is monotonically set to 1; repeated triggers
 * only print.
 */
unsigned int pearl_scp_ipi_autoreg =
#ifdef PEARL28_AUTOREG_HS2
	2;   /* PEARL-28 stage 2c: this image enables auto-registration at build time
	      * (after HS2), because module parameters are not persistent -- a reboot
	      * resets them to 0 -- and SSH on the device only comes up at ~12.5s,
	      * so nothing in userspace can hit the 4.1~7.9s window. */
#else
	0;   /* default 0: no auto-registration (non-static: modem_sys1.c's sysfs reads it) */
#endif
static unsigned int scp_register_done;
static int scp_register_auto_path;
unsigned int pearl_scp_ipi_registered;
module_param(pearl_scp_ipi_registered, uint, 0444);
MODULE_PARM_DESC(pearl_scp_ipi_registered,
	"PEARL-28: 1 when IPI_IN_APCCCI_0 has really been registered");
/* PEARL-28 stage 2b: trigger point for auto-registration.
 *   0 = no auto (default)
 *   1 = register after READY (md_state 4)
 *   2 = register after HS2 (md_state 3, i.e. HS1 has passed)
 * The value 2 is the experimentally found key: registering **before** HS1
 * kills the modem in 0.13s, while registering **after** HS1 is harmless
 * (see WORKLOG §3.28); SSH on the device only comes up at ~12.5s, so the
 * 4.1~7.9s window can only be hit from the kernel itself.
 */
module_param(pearl_scp_ipi_autoreg, uint, 0644);
MODULE_PARM_DESC(pearl_scp_ipi_autoreg,
	"PEARL-28: 0=off 1=register after md READY 2=register after md HS2 "
	"3=register ASAP after SCP subsystem ready (PEARL-30 r121)");

/* PEARL-28 stage 2c: kernel-side delay (ms) of auto-registration, timed from
 * the pearl_scp_ipi_autoreg trigger point. Why it exists: module parameters
 * are **not persistent** (a reboot resets them to 0) and SSH on the device
 * only comes up at ~12.5s, so nothing in userspace can hit the 4.1~7.9s
 * window -- only this can.
 */
unsigned int pearl_scp_ipi_reg_delay_ms =
#ifdef PEARL28_AUTOREG_HS2
	PEARL28_AUTOREG_HS2;   /* delay in ms (build-time default, for landing-point experiments) */
#else
	0;
#endif
module_param(pearl_scp_ipi_reg_delay_ms, uint, 0644);

/* PEARL-CCISMPUB (r129): 1 = publish the CCISM_SCP shared memory to the SCP
 * as soon as it is ready (memset + CCIF2 SRAM key + IPI CCCI_OP_SHM_INIT),
 * and restore the vendor behavior of unconditionally sending 0x11B on SCP
 * RBREADY. 0 = back to the vendor timing of "wait for the MD's 0x11A". */
/* PEARL-SCPADDR (r135): override the smem address published to the SCP
 * (0 = use the real physical address). Purpose: the SCP itself prints
 * shm_addr=[0] (the address it read is 0), so A/B-test different views
 * (MD view 0x40020000 / SCP view 0xde020000 ...) to find the form it accepts. */
unsigned int pearl_scp_smem_addr;
module_param(pearl_scp_smem_addr, uint, 0644);
MODULE_PARM_DESC(pearl_scp_smem_addr,
	"PEARL-SCPADDR: override the smem address published to the SCP (0=real)");

/* PEARL-SCPMEM137 (r137): the smem base published to the SCP now uses the
 * DTS reserve-memory-scp_share (0x8F000000 / 0x6a2000). Rationale: right
 * before reading this address the SCP firmware prints
 * "PRINCIPAL.transceiver share memory config", meaning it wants the shared
 * memory base, not the CCISM_SCP (0x8e020000) that r129-r136 kept sending.
 * 0 = back to the real phy. */
unsigned int pearl_scp_smem_force;   /* r147: default 0, no longer forces the smem address */
module_param(pearl_scp_smem_force, uint, 0644);
MODULE_PARM_DESC(pearl_scp_smem_force,
	"PEARL-SCPMEM137: smem base published to SCP (0 = use real phy)");

/* PEARL-SCPVIEW138 (r138): address view. r137 proved the SCP's mapping table
 * is ap=0x10000000 -> scp=0x60000000 (delta +0x50000000), i.e. AP view
 * 0x8e020000 is 0xde020000 in SCP eyes. The SCP never got a usable address
 * (CCISM region all zero, shm_addr=[0]), suspected to be because we always
 * handed it AP-view addresses. 1 = convert to the SCP view when sending to
 * the SCP (default on); 0 = as-is (AP view). */
unsigned int pearl_ccism_view = 1;
module_param(pearl_ccism_view, uint, 0644);
MODULE_PARM_DESC(pearl_ccism_view,
	"PEARL-SCPVIEW138: publish SCP-view smem addr (+0x50000000) to SCP (1=on)");

unsigned int pearl_ccism_publish = 1;
module_param(pearl_ccism_publish, uint, 0644);
MODULE_PARM_DESC(pearl_ccism_publish,
	"PEARL-CCISMPUB: 1=publish CCISM_SCP to SCP as soon as SCP is ready");
MODULE_PARM_DESC(pearl_scp_ipi_reg_delay_ms,
	"PEARL-28: delay in ms before the automatic IPI registration");

static void pearl_scp_ipi_reg_delay_fn(struct work_struct *work)
{
	CCCI_NORMAL_LOG(-1, FSM,
		"PEARL-28 register: delayed trigger fired (%u ms after md_state sync)\n",
		pearl_scp_ipi_reg_delay_ms);
	pearl_scp_ipi_register_now("auto:delayed");
}
static DECLARE_DELAYED_WORK(pearl_scp_ipi_reg_delay_work,
	pearl_scp_ipi_reg_delay_fn);

/* PEARL-30 (r121): autoreg=3 -- register **immediately** after the SCP
 * subsystem is ready (with retries). Goal: complete the AP<->SCP CCCI
 * handshake as soon as the SCP boots (~1.7s), restoring the vendor timing
 * and keeping the whole handshake out of the MD boot window (a collision
 * causes an MD ccismcore assert at 5.2s). */
static unsigned int pearl_scp_ipi_early_tries;
static void pearl_scp_ipi_early_fn(struct work_struct *work);
static DECLARE_DELAYED_WORK(pearl_scp_ipi_early_work, pearl_scp_ipi_early_fn);

static void pearl_scp_ipi_early_fn(struct work_struct *work)
{
	if (!scp_register_done) {
		pearl_scp_ipi_early_tries++;
		pearl_scp_ipi_register_now("auto:early");
	}
	if (!scp_register_done && pearl_scp_ipi_early_tries < 40)
		schedule_delayed_work(&pearl_scp_ipi_early_work,
			msecs_to_jiffies(250));
}
static struct ccci_ipi_msg scp_ipi_tx_msg;
static struct mutex scp_ipi_tx_mutex;
static struct work_struct scp_ipi_rx_work;
static wait_queue_head_t scp_ipi_rx_wq __maybe_unused;
static struct ccci_skb_queue scp_ipi_rx_skb_list;
static unsigned int init_work_done __maybe_unused;
static unsigned int scp_clk_last_state;
#if (MD_GENERATION >= 6297)
static struct ccci_ipi_msg scp_ipi_rx_msg __maybe_unused;
#endif

static int ccci_scp_ipi_send(int md_id, int op_id, void *data)
{
	int ret = 0;
#if (MD_GENERATION >= 6297) && defined(CCCI_SCP_DRIVER_BUILTIN)
	int ipi_status = 0;
	unsigned int cnt = 0;
#endif
	if (atomic_read(&scp_state) == SCP_CCCI_STATE_INVALID) {
		CCCI_ERROR_LOG(md_id, FSM,
			"ignore IPI %d, SCP state %d!\n",
			op_id, atomic_read(&scp_state));
		return -CCCI_ERR_MD_NOT_READY;
	}

	mutex_lock(&scp_ipi_tx_mutex);
	memset(&scp_ipi_tx_msg, 0, sizeof(scp_ipi_tx_msg));
	scp_ipi_tx_msg.md_id = md_id;
	scp_ipi_tx_msg.op_id = op_id;
	scp_ipi_tx_msg.data[0] = *((u32 *)data);
	CCCI_NORMAL_LOG(scp_ipi_tx_msg.md_id, FSM,
		"IPI send op_id=%d/data=0x%x, size=%d\n",
		scp_ipi_tx_msg.op_id, scp_ipi_tx_msg.data[0],
		(int)sizeof(struct ccci_ipi_msg));
#if (MD_GENERATION >= 6297)
#ifdef CCCI_SCP_DRIVER_BUILTIN
	while (1) {
		ipi_status = mtk_ipi_send(&scp_ipidev, IPI_OUT_APCCCI_0,
		0, &scp_ipi_tx_msg, (sizeof(scp_ipi_tx_msg) / 4), 1);
		if (ipi_status != IPI_PIN_BUSY)
			break;
		cnt++;
		if (cnt > 10) {
			CCCI_ERROR_LOG(md_id, FSM, "IPI send 10 times!\n");
			/* aee_kernel_warning("ccci", "ipi:tx busy");*/
			break;
		}
	}
	if (ipi_status != IPI_ACTION_DONE) {
		CCCI_ERROR_LOG(md_id, FSM, "IPI send fail!\n");
		ret = -CCCI_ERR_MD_NOT_READY;
	}
#else
	/* PEARL-25: scp_ipidev is provided by scp.ko and built-in CCCI cannot
	 * reference it; also, with scp.ko not loaded nobody answers this IPI
	 * (scp_state stays INVALID and the check above already returned). Same
	 * semantics as before: MD not ready. */
	CCCI_NORMAL_LOG(md_id, FSM,
		"PEARL-25 skip SCP IPI %d, SCP driver is a module\n", op_id);
	ret = -CCCI_ERR_MD_NOT_READY;
#endif
#else
	if (mtk_tinysys_scp_ipi_send(IPI_APCCCI, &scp_ipi_tx_msg,
			sizeof(scp_ipi_tx_msg), 1, SCP_A_ID) != SCP_IPI_DONE) {
		CCCI_ERROR_LOG(md_id, FSM, "IPI send fail!\n");
		ret = -CCCI_ERR_MD_NOT_READY;
	}
#endif
	mutex_unlock(&scp_ipi_tx_mutex);
	return ret;
}

static int scp_set_clk_cg(unsigned int on)
{
	int idx, ret;

	if (!(on == 0 || on == 1)) {
		CCCI_ERROR_LOG(MD_SYS1, FSM,
			"%s:on=%u is invalid\n", __func__, on);
		return -1;
	}

	if (on == scp_clk_last_state) {
		CCCI_NORMAL_LOG(MD_SYS1, FSM, "%s:on=%u skip set scp clk!\n",
			__func__, on);
		return 0;
	}

	for (idx = 0; idx < ARRAY_SIZE(scp_clk_table); idx++) {
		if (scp_clk_table[idx].clk_ref == NULL) {
			/* PEARL-25: without platform-device probe the clk was never
			 * filled by devm_clk_get, and clk_prepare_enable(NULL) crashes
			 * on a NULL pointer. */
			CCCI_ERROR_LOG(MD_SYS1, FSM,
				"%s: clk %s not available\n", __func__,
				scp_clk_table[idx].clk_name);
			return -1;
		}
		if (on) {
			ret = clk_prepare_enable(scp_clk_table[idx].clk_ref);
			if (ret) {
				CCCI_ERROR_LOG(MD_SYS1, FSM,
					"open scp clk fail:%s,ret=%d\n",
					scp_clk_table[idx].clk_name, ret);
				return -1;
			}
		} else
			clk_disable_unprepare(scp_clk_table[idx].clk_ref);
	}

	CCCI_NORMAL_LOG(MD_SYS1, FSM, "%s:on=%u set done!\n",
		__func__, on);
	scp_clk_last_state = on;

	return 0;
}

extern int pearl_ccism_force_init(void); /* PEARL-SCPDT-80 fwd */

static unsigned int pearl_ccism_11b_sent;
/* PEARL-CCISMPUB130: whether the SCP has reported RBREADY (it may do so before the MD powers on) */
static unsigned int pearl_scp_rbready;
static void pearl_ccism_11b_port_fn(struct work_struct *work);
static DECLARE_DELAYED_WORK(pearl_ccism_11b_port_work, pearl_ccism_11b_port_fn);
/* Republish the window during boot in case the SCP reset cleared it. */
static void pearl_scp_repub_fn(struct work_struct *work);
static DECLARE_DELAYED_WORK(pearl_scp_repub_work, pearl_scp_repub_fn);
static void pearl_scp_smem_publish(u32 smem_phy);
static unsigned int pearl_scp_repub_cnt;
static int pearl_ccism_force_inited; /* PEARL-SCPDT-80 */

static void pearl_scp_repub_fn(struct work_struct *work)
{
	struct ccci_smem_region *r;
	u32 phy = 0;

	if (pearl_scp_repub_cnt >= 120)
		return;
	pearl_scp_repub_cnt++;
	r = ccci_md_get_smem_by_user_id(MD_SYS1, SMEM_USER_CCISM_SCP);
	if (r)
		phy = (u32)r->base_ap_view_phy;
	if (phy) {
		/* PEARL-SCPADDR: runtime-overridable */
		u32 val = pearl_scp_smem_addr ? pearl_scp_smem_addr :
			  (pearl_scp_smem_force ? pearl_scp_smem_force : phy);

		pearl_scp_smem_publish(val);
	}
	if (pearl_scp_repub_cnt < 120)
		schedule_delayed_work(&pearl_scp_repub_work,
			msecs_to_jiffies(500));
}

/* PEARL-CCISMPUB130: delay sending 0x11B until the MD reaches HS2 (idempotent) */
static void pearl_ccism_11b_port_fn(struct work_struct *work)
{
	int ret;

	if (pearl_ccism_11b_sent)
		return;
	ret = ccci_port_send_msg_to_md(MD_SYS1, CCCI_SYSTEM_TX,
		CCISM_SHM_INIT_DONE, 0, 1);
	CCCI_NORMAL_LOG(-1, FSM,
		"PEARL-CCISMPUB130: delayed 0x11B ret=%d md_state=%d\n",
		ret, ccci_fsm_get_md_state(MD_SYS1));
	if (ret >= 0)
		pearl_ccism_11b_sent = 1;
}

static void ccci_scp_md_state_sync_work(struct work_struct *work)
{
	struct ccci_fsm_scp *scp_ctl = container_of(work,
		struct ccci_fsm_scp, scp_md_state_sync_work);
	struct ccci_fsm_ctl *ctl = fsm_get_entity_by_md_id(scp_ctl->md_id);
	enum MD_STATE_FOR_USER state;
	int ret = 0;
	int count = 0;

	if (!ctl) {
		CCCI_ERROR_LOG(ctl->md_id, FSM, "%s ctl is NULL !\n", __func__);
		return;
	}

	switch (ctl->md_state) {
	case READY:
		/* PEARL-28 stage 2b: READY means HS1/HS2 are both done, so
		 * registering here never fights for the bring-up window. */
		if ((pearl_scp_ipi_autoreg == 1 || pearl_scp_ipi_autoreg == 2) &&
			!scp_register_done && scp_ctl->md_id == MD_SYS1) {
			scp_register_auto_path = 1;
			pearl_scp_ipi_register_now("auto:md_ready");
		}
		if (scp_ctl->md_id == MD_SYS1) {
			while (count < SCP_BOOT_TIMEOUT/EVENT_POLL_INTEVAL) {
				if (atomic_read(&scp_state) ==
					SCP_CCCI_STATE_BOOTING
					|| atomic_read(&scp_state)
					== SCP_CCCI_STATE_RBREADY
					|| atomic_read(&scp_state)
					== SCP_CCCI_STATE_STOP)
					break;
				count++;
				msleep(EVENT_POLL_INTEVAL);
			}
			if (count == SCP_BOOT_TIMEOUT/EVENT_POLL_INTEVAL)
				CCCI_ERROR_LOG(scp_ctl->md_id, FSM,
					"SCP init not ready!\n");
			else {
				ret = scp_set_clk_cg(1);
				if (ret) {
					CCCI_ERROR_LOG(scp_ctl->md_id, FSM,
						"fail to set scp clk, ret = %d\n", ret);
					break;
				}

				ret = ccci_port_send_msg_to_md(scp_ctl->md_id,
					CCCI_SYSTEM_TX, CCISM_SHM_INIT, 0, 1);
				if (ret < 0)
					CCCI_ERROR_LOG(scp_ctl->md_id, FSM,
						"fail to send CCISM_SHM_INIT %d\n",
						ret);
			}
		} else
			break;
		break;
	case INVALID:
	case GATED:
		state = MD_STATE_INVALID;
		ccci_scp_ipi_send(scp_ctl->md_id,
			CCCI_OP_MD_STATE, &state);
		break;
	case BOOT_WAITING_FOR_HS1:
	case BOOT_WAITING_FOR_HS2:
		/* PEARL-SCPMDSTATE (r131): sync the MD's boot state to the SCP.
		 * The vendor syncs only INVALID/READY/EXCEPTION; on this machine the
		 * SCP reports RBREADY before the MD powers on (~3.6s) and is told
		 * "MD INVALID" then, after which it knows nothing of the MD's
		 * 0->2->3 transitions and naturally cannot set up CCISM/CCIF2 with
		 * the MD. */
		if (scp_ctl->md_id == MD_SYS1) {
			enum MD_STATE_FOR_USER st131 =
				ccci_fsm_get_md_state_for_user(scp_ctl->md_id);

			ccci_scp_ipi_send(scp_ctl->md_id,
				CCCI_OP_MD_STATE, &st131);
			CCCI_NORMAL_LOG(-1, FSM,
				"PEARL-SCPMDSTATE: md_state sync to SCP = %d (md_state=%d)\n",
				st131, ctl->md_state);
		}
		/* PEARL-28 stage 2b: HS1 has passed (2->3 is receiving HS1). With
		 * autoreg=2, register here, to determine whether "before vs after
		 * HS1" is really the dividing line. */
		if (pearl_scp_ipi_autoreg == 2 && !scp_register_done &&
			scp_ctl->md_id == MD_SYS1) {
			scp_register_auto_path = 2;
			if (pearl_scp_ipi_reg_delay_ms) {
				CCCI_NORMAL_LOG(-1, FSM,
					"PEARL-28 register: schedule delayed registration +%u ms\n",
					pearl_scp_ipi_reg_delay_ms);
				schedule_delayed_work(&pearl_scp_ipi_reg_delay_work,
					msecs_to_jiffies(pearl_scp_ipi_reg_delay_ms));
			} else {
				pearl_scp_ipi_register_now("auto:md_hs2");
			}
		}
		/* PEARL-CCISMPUB130: when the SCP has reported RBREADY, re-send the
		 * vendor step (0x11B INIT_DONE) in the HS2 window after the MD really
		 * powers on. The gating allows it by then (the PEARL-CCISM exception
		 * in port_proxy.c). */
		if (scp_ctl->md_id == MD_SYS1 && pearl_scp_rbready &&
		    !pearl_ccism_11b_sent) {
			int r130 = ccci_port_send_msg_to_md(MD_SYS1,
				CCCI_SYSTEM_TX, CCISM_SHM_INIT, 0, 1);

			CCCI_NORMAL_LOG(-1, FSM,
				"PEARL-CCISMPUB130: sending 0x119 in the HS2 window ret=%d\n", r130);
			/* re-send 0x11B 800ms later (give the MD a chance to reply 0x11A) */
			schedule_delayed_work(&pearl_ccism_11b_port_work,
				msecs_to_jiffies(800));
		}
		break;
	case EXCEPTION:
		state = MD_STATE_EXCEPTION;
		ccci_scp_ipi_send(scp_ctl->md_id,
			CCCI_OP_MD_STATE, &state);
		break;
	default:
		break;
	};
}

static void __maybe_unused ccci_scp_ipi_rx_work(struct work_struct *work)
{
	struct ccci_ipi_msg *ipi_msg_ptr = NULL;
	struct sk_buff *skb = NULL;
	int data, ret;

	while (!skb_queue_empty(&scp_ipi_rx_skb_list.skb_list)) {
		skb = ccci_skb_dequeue(&scp_ipi_rx_skb_list);
		if (skb == NULL) {
			CCCI_ERROR_LOG(-1, CORE,
				"ccci_skb_dequeue fail\n");
			return;
		}
		ipi_msg_ptr = (struct ccci_ipi_msg *)skb->data;
		if (!get_modem_is_enabled(ipi_msg_ptr->md_id)) {
			CCCI_ERROR_LOG(ipi_msg_ptr->md_id,
				CORE, "MD not exist\n");
			return;
		}
		CCCI_NORMAL_LOG(-1, FSM,
			"PEARL-SCPIPI: op=0x%x data0=0x%x md=%d scp_state=%d\n",
			ipi_msg_ptr->op_id, ipi_msg_ptr->data[0],
			ipi_msg_ptr->md_id, atomic_read(&scp_state));
		switch (ipi_msg_ptr->op_id) {
		case CCCI_OP_SCP_STATE:
			switch (ipi_msg_ptr->data[0]) {
			case SCP_CCCI_STATE_BOOTING:
				if (atomic_read(&scp_state) ==
					SCP_CCCI_STATE_RBREADY) {
					CCCI_NORMAL_LOG(ipi_msg_ptr->md_id, FSM,
						"SCP reset detected\n");
					/* PEARL-CCISMOFF: this boot-time 0x119
					 * permanently blocks ch0 (r118 hard
					 * evidence at 7.799s), so not sent by
					 * default. */
					if (pearl_ccism_publish) {
						/* PEARL-CCISM-SRAM1: 0x119 must go
						 * over the SRAM channel. The vendor
						 * gating (port_proxy.c) requires
						 * md_state==READY to let CCCI_SYSTEM_TX
						 * through, but 0x119 must reach the MD
						 * during HS2 -- via the normal port it
						 * would be gated, leaving only the
						 * experimental port_proxy exception;
						 * that path makes the MD skip necessary
						 * CCISM handshake steps and the
						 * security module asserts -1001 after
						 * READY. Going over SRAM (the channel
						 * the MD really consumes during boot)
						 * lets the vendor gating stay intact. */
						md_ccif_send_sram_msg(MD_SYS1,
							CCISM_SHM_INIT);
						md_ccif_send_sram_msg(MD_SYS3,
							C2K_CCISM_SHM_INIT);
					}
				} else {
					CCCI_NORMAL_LOG(ipi_msg_ptr->md_id, FSM,
						"SCP boot up\n");
				}
				/* too early to init share memory here,
				 * EMI MPU may not be ready yet
				 */
				break;
			case SCP_CCCI_STATE_RBREADY:
				pearl_scp_rbready = 1;
				CCCI_NORMAL_LOG(-1, FSM,
					"PEARL-CCISMPUB130: SCP RBREADY seen, md_state=%d\n",
					ccci_fsm_get_md_state(ipi_msg_ptr->md_id));
				/* PEARL-SCPDT-80: proactively publish CCISM_SCP shared
				 * memory to SCP the moment SCP is up, so MD can complete
				 * its 0x119 CCISM_SHM_INIT (SCP side) instead of stalling
				 * forever and asserting at ccismcore_ccci.c:1317. */
				if (!pearl_ccism_force_inited) {
					int __fi;

					/* PEARL-30: like register_now, subject to the gate */
					if (!pearl_ccism_publish) {
						CCCI_NORMAL_LOG(-1, FSM,
							"PEARL-30: rx force_init skipped (inject=0)\n");
					} else {
						__fi = pearl_ccism_force_init();
						CCCI_NORMAL_LOG(-1, FSM,
							"PEARL-SCPDT-80: force_init (publish CCISM smem to SCP) ret=%d\n",
							__fi);
						if (__fi == 0)
							pearl_ccism_force_inited = 1;
					}
				}
				/* PEARL-CCISMPUB (r129/r130): the vendor sends
				 * 0x11B unconditionally here, but that assumes "MD
				 * already READY"; on this machine the SCP reports
				 * RBREADY before the MD powers on (3.5s), and a send
				 * then is necessarily lost -> send only when the MD is
				 * already READY, otherwise leave it to the re-send in
				 * the MD's HS2 window (see md_state_sync_work). */
				if (pearl_ccism_publish &&
				    ccci_fsm_get_md_state(ipi_msg_ptr->md_id) == READY) {
					switch (ipi_msg_ptr->md_id) {
					case MD_SYS1:
						/* PEARL-CCISM-SRAM1: same as 0x119, go over SRAM */
						md_ccif_send_sram_msg(MD_SYS1,
							CCISM_SHM_INIT_DONE);
						break;
					case MD_SYS3:
						md_ccif_send_sram_msg(MD_SYS3,
							C2K_CCISM_SHM_INIT_DONE);
						break;
					};
				}
				data =
				ccci_fsm_get_md_state_for_user(
					ipi_msg_ptr->md_id);
				ccci_scp_ipi_send(ipi_msg_ptr->md_id,
					CCCI_OP_MD_STATE, &data);
				break;
			case SCP_CCCI_STATE_STOP:
				CCCI_NORMAL_LOG(ipi_msg_ptr->md_id, FSM,
						"MD INVALID,scp send ack to ap\n");
				ret = scp_set_clk_cg(0);
				if (ret)
					CCCI_ERROR_LOG(ipi_msg_ptr->md_id, FSM,
						"fail to set scp clk, ret = %d\n", ret);
				break;
			default:
				break;
			};
			atomic_set(&scp_state, ipi_msg_ptr->data[0]);
			break;
		default:
			break;
		};
		ccci_free_skb(skb);
	}
}

#if (MD_GENERATION >= 6297)
/*
 * IPI for logger init
 * @param id:   IPI id
 * @param prdata: callback function parameter
 * @param data:  IPI data
 * @param len: IPI data length
 */
static int __maybe_unused ccci_scp_ipi_handler(unsigned int id, void *prdata,
			void *data,
			unsigned int len)
{
	struct sk_buff *skb = NULL;

	if (len != sizeof(struct ccci_ipi_msg)) {
		CCCI_ERROR_LOG(-1, CORE,
		"IPI handler, data length wrong %d vs. %d\n",
		len, (int)sizeof(struct ccci_ipi_msg));
		return -1;
	}

	skb = ccci_alloc_skb(len, 0, 0);
	if (!skb)
		return -1;

	memcpy(skb_put(skb, len), data, len);
	ccci_skb_enqueue(&scp_ipi_rx_skb_list, skb);
	/* ipi_send use mutex, can not be called from ISR context */
	schedule_work(&scp_ipi_rx_work);

	return 0;
}
#else
static void ccci_scp_ipi_handler(int id, void *data, unsigned int len)
{
	struct ccci_ipi_msg *ipi_msg_ptr = (struct ccci_ipi_msg *)data;
	struct sk_buff *skb = NULL;

	if (len != sizeof(struct ccci_ipi_msg)) {
		CCCI_ERROR_LOG(-1, CORE,
		"IPI handler, data length wrong %d vs. %d\n",
		len, (int)sizeof(struct ccci_ipi_msg));
		return;
	}
	CCCI_NORMAL_LOG(ipi_msg_ptr->md_id, CORE,
		"IPI handler %d/0x%x, %d\n",
		ipi_msg_ptr->op_id,
		ipi_msg_ptr->data[0], len);

	skb = ccci_alloc_skb(len, 0, 0);
	if (!skb)
		return;
	memcpy(skb_put(skb, len), data, len);
	ccci_skb_enqueue(&scp_ipi_rx_skb_list, skb);
	/* ipi_send use mutex, can not be called from ISR context */
	schedule_work(&scp_ipi_rx_work);
}
#endif
#endif

/* ===================== PEARL-CCIF2: SCP smem handshake words =====================
 *
 * Hard facts from disassembling the SCP firmware scp_a.img (code.bin):
 *   the op==2 (CCCI_OP_SHM_INIT) branch of ccci_ipi_task:
 *     dc5a: lui a0,0x6023c ; addi a0,a0,0x104 ; lw s1,(a0)   <- key_hi
 *     dc6e: lui a0,0x6023c ; addi a0,a0,0x100 ; lw s3,(a0)   <- key_lo
 *     dc8c: expects key_hi == 0x5343505F , key_lo == 0x534D454D
 *     dca8: bnez -> 0xdd16 = "[CCCI%d/SCP][%s] no support smem !"
 *     dcaa: lui a0,0x6023c ; addi a0,a0,0x108 ; lw a3,(a0)   <- smem physical address
 *
 * Through the SCP's AP->SCP translation table (0x12266, table at 0x6C304,
 * 1->6), 0x6023C100 maps to AP physical 0x1023C100 =
 * ap_ccif2(0x1023C000) + APCCIF_CHDATA(0x100) = the CCIF2 SRAM. All 5
 * `lui 0x6023c` sites in the SCP firmware are lw, never writes; the magic
 * numbers do not exist in the SCP/MD/LK images either => only the AP can
 * write them at runtime.
 *
 * The vendor ccci_scp node reg = <0x1023c000 0x1000>, <0x1023d000 0x1000>
 *   (AP_CCIF2_BASE / MD_CCIF2_BASE), consistent with this file's hardcoding.
 */
#define PEARL_CCIF2_AP_PA	0x1023C000UL
#define PEARL_CCIF2_MD_PA	0x1023D000UL
#define PEARL_CCIF2_CHDATA	0x100

/* LK provides AP 0x8e020000, MD 0x40020000 and a 32 KiB window. */
unsigned int pearl_ccism_ipi_mode = 1;
module_param(pearl_ccism_ipi_mode, uint, 0644);
MODULE_PARM_DESC(pearl_ccism_ipi_mode, "0=u32 ap 1=u32 scp 2=u64 ap 3=u64 scp 4={ap,md,size}");

unsigned int pearl_ccism_layout = 1;
module_param(pearl_ccism_layout, uint, 0644);
MODULE_PARM_DESC(pearl_ccism_layout, "1=write {ap,md,size} triple, 0=dup ap addr");

unsigned int pearl_ccism_md_base = 0x40020000;
module_param(pearl_ccism_md_base, uint, 0644);
MODULE_PARM_DESC(pearl_ccism_md_base, "MD-side base of the SCP/CCISM smem (LK said 0x40020000)");

unsigned int pearl_ccism_size = 0x8000;
module_param(pearl_ccism_size, uint, 0644);
MODULE_PARM_DESC(pearl_ccism_size, "size of the SCP/CCISM smem window (LK said 0x8000)");


static void __iomem *pearl_ccif2_ap_base;
static void __iomem *pearl_ccif2_md_base;

/* The SCP connectivity channel uses pins 33 and 34 on Pearl. */
struct pearl168_msg_cmd {
	u16 drv_type;
	u16 msg_id;
	u16 total_sz;
	u16 this_sz;
	u32 param0;
	u32 param1;
};

#define PEARL168_DRV_TYPE_CORE		0
#define PEARL168_MSG_INIT		0
#define PEARL168_MSG_DRV_QRY		2
#define PEARL168_MSG_DRV_QRY_ACK	3
#define PEARL168_MSG_TX_ACCEP		5

/* the SCP's shm: EMI base 0x8e500000 + 0x7E0000 (vendor conap's mt6895 table) */
unsigned int pearl168_shm_addr = 0x8ece0000;
module_param(pearl168_shm_addr, uint, 0644);
unsigned int pearl168_shm_size = 0x20000;
module_param(pearl168_shm_size, uint, 0644);
unsigned int pearl168_conap_auto = 1;
module_param(pearl168_conap_auto, uint, 0644);
MODULE_PARM_DESC(pearl168_conap_auto, "1=auto-send conap INIT after SCP ready");

static int pearl168_conap_send(u16 msg_id, u32 p0, u32 p1)
{
	struct pearl168_msg_cmd cmd;
	unsigned int retry;
	int ret = -1;

	cmd.drv_type = PEARL168_DRV_TYPE_CORE;
	cmd.msg_id = msg_id;
	cmd.total_sz = 8;
	cmd.this_sz = 8;
	cmd.param0 = p0;
	cmd.param1 = p1;
	for (retry = 0; retry < 500; retry++) {
		ret = mtk_ipi_send(&scp_ipidev, IPI_OUT_SCP_CONNSYS, 0, &cmd,
				   sizeof(cmd) / 4, 0);
		if (ret == IPI_ACTION_DONE)
			break;
		mdelay(1);
	}
	CCCI_NORMAL_LOG(MD_SYS1, FSM,
		"PEARL-168: conap send msg_id=%u p0=0x%x p1=0x%x ret=%d(0x%x)\n",
		msg_id, p0, p1, ret, IPI_ACTION_DONE);
	return ret;
}

/* receive callback for pin 34 (IPI_IN_SCP_CONNSYS): print the SCP's conap messages */
static int pearl168_conap_recv(unsigned int id, void *prdata, void *data,
			       unsigned int len)
{
	struct pearl168_msg_cmd *c = (struct pearl168_msg_cmd *)data;

	CCCI_NORMAL_LOG(MD_SYS1, FSM,
		"PEARL-168: **SCP conap message** id=%u drv=%u msg=%u tot=%u this=%u p0=0x%x p1=0x%x\n",
		id, c->drv_type, c->msg_id, c->total_sz, c->this_sz,
		c->param0, c->param1);
	/* the SCP queries whether the driver is ready -> reply ACK (vendor behavior) */
	if (c->msg_id == PEARL168_MSG_DRV_QRY) {
		CCCI_NORMAL_LOG(MD_SYS1, FSM,
			"PEARL-168: got drv query(drv=%u) -> replying ACK(1)\n",
			c->param0);
		pearl168_conap_send(PEARL168_MSG_DRV_QRY_ACK, c->param0, 1);
	}
	return 0;
}

static u32 pearl168_conap_rxbuf[8];
static int pearl168_registered;

static int pearl168_conap_register(void)
{
	int ret;

	ret = mtk_ipi_register(&scp_ipidev, IPI_IN_SCP_CONNSYS,
			       (void *)pearl168_conap_recv, NULL,
			       &pearl168_conap_rxbuf[0]);
	CCCI_NORMAL_LOG(MD_SYS1, FSM,
		"PEARL-168: register IPI_IN_SCP_CONNSYS(34) ret=%d (0=%d)\n",
		ret, IPI_ACTION_DONE);
	return ret;
}

unsigned int pearl169_randkey = 1;
unsigned int pearl170_early_reg = 1;
/* ===== PEARL-172: adjustable CCISM smem base for publish/use =====
 * yuechu normal-device AP log: [ccci1/shm] smem_port->addr_phy=8e02c000
 *   => the normal device uses 0x8e02c000 (region base + 0xC000), while we
 *   always sent 0x8e020000. Make both the "ap base to publish" and the
 * "local base to use" switches here; default them to 0x8e02c000.
 */
unsigned long pearl172_pub_base = 0x8e020000;   /* PEARL-174: use the AP-view address like the normal device */
module_param(pearl172_pub_base, ulong, 0644);
MODULE_PARM_DESC(pearl172_pub_base, "CCISM ap base published to the SCP/MD (0x8e02c000 on the normal device)");

module_param(pearl170_early_reg, uint, 0644);
MODULE_PARM_DESC(pearl170_early_reg, "1=register IPI_IN_APCCCI_0 already in fsm_scp_init0 (ahead of the SCP's CCCI IPI)");
module_param(pearl169_randkey, uint, 0644);
MODULE_PARM_DESC(pearl169_randkey, "1=use a random 64-bit smem key on every publish (normal-device behavior)");

u32 pearl169_key_lo(void)
{
	static u32 lo;

	if (!pearl169_randkey)
		return 0x534d454d;      /* original constant */
	if (!lo)
		lo = get_random_u32();
	return lo;
}

u32 pearl169_key_hi(void)
{
	static u32 hi;

	if (!pearl169_randkey)
		return 0x5343505f;
	if (!hi)
		hi = get_random_u32();
	return hi;
}

/* ===== PEARL-173/177: open CCB and FS ports in the kernel for rootfs without a userspace owner ===== */
extern int mtk_ccci_request_port(char *name);
extern int mtk_ccci_open_port(int index);

/* 1 = kernel opens the CCB/raw/FS ports before MD START (default 1 because the
 * Arch Minimal rootfs has no mtk-ccci-userspace owner; set 0 with an owner). */
unsigned int pearl173_open_ccb = 1;
module_param(pearl173_open_ccb, uint, 0644);
MODULE_PARM_DESC(pearl173_open_ccb, "1=kernel opens the CCB/raw ports (ccb_ctrl/dhl/md_monitor/meta/raw_dhl/fs)");

static const char *pearl173_ports[] = {
	"ccci_ccb_ctrl",
	"ccci_ccb_dhl",
	"ccci_ccb_md_monitor",
	"ccci_ccb_meta",
	"ccci_raw_dhl",
	"ccci_fs",
};

static void pearl173_open_ports(void)
{
	int i;

	if (!pearl173_open_ccb)
		return;
	for (i = 0; i < (int)ARRAY_SIZE(pearl173_ports); i++) {
		int idx = mtk_ccci_request_port((char *)pearl173_ports[i]);
		int ret = -1;

		if (idx >= 0)
			ret = mtk_ccci_open_port(idx);
		CCCI_NORMAL_LOG(MD_SYS1, FSM,
			"PEARL-173: open %s idx=%d ret=%d\n",
			pearl173_ports[i], idx, ret);
	}
}

/* PEARL-177: open the ports early, before MD START. */
void pearl177_open_ports_early(void)
{
	pearl173_open_ports();
}

/* ===== PEARL-180: re-send CCISM SHM_INIT after the MD comes up (address/timing/mode all runtime-tunable) =====
 *
 * Compared with the normal device (yuechu):
 *   [9.255] [ccci1/fsm] IPI send op_id=2/data=0x8e020000, size=8   <- AP-view address, and after the MD is ready
 * pearl currently sends once at 3.7s (MD not up) with the SCP view 0xde020000.
 * Here: re-send automatically when the MD enters state 3; address and mode are
 * controlled by module parameters (sysfs-writable, no rebuild needed).
 */
unsigned int pearl180_auto = 1;
module_param(pearl180_auto, uint, 0644);
MODULE_PARM_DESC(pearl180_auto, "1=auto re-send CCISM SHM_INIT when the MD enters state 3");
unsigned int pearl180_data = 0x8e020000;   /* the normal device uses the AP-view address */
module_param(pearl180_data, uint, 0644);
MODULE_PARM_DESC(pearl180_data, "address value used for the re-send (0x8e020000 on the normal device)");
unsigned int pearl180_delay_ms = 0;
module_param(pearl180_delay_ms, uint, 0644);
MODULE_PARM_DESC(pearl180_delay_ms, "delay before the re-send (ms)");

static void pearl180_resend(void)
{
	u32 v = pearl180_data;
	int ret;

	if (pearl180_delay_ms)
		msleep(pearl180_delay_ms);
	ret = ccci_scp_ipi_send(MD_SYS1, CCCI_OP_SHM_INIT, &v);
	CCCI_NORMAL_LOG(MD_SYS1, FSM,
		"PEARL-180: re-sent SHM_INIT data=0x%x ret=%d\n", v, ret);
}

static void pearl180_work_fn(struct work_struct *w)
{
	pearl180_resend();
	/* re-send twice more, to cover the 0x11A window */
	msleep(300); pearl180_resend();
	msleep(500); pearl180_resend();
}
static DECLARE_DELAYED_WORK(pearl180_work, pearl180_work_fn);

void pearl180_on_md_state(int state)
{
	if (!pearl180_auto || state != 3)
		return;
	CCCI_NORMAL_LOG(MD_SYS1, FSM,
		"PEARL-180: MD entered state 3 -> scheduling SHM_INIT re-send (data=0x%x)\n",
		pearl180_data);
	schedule_delayed_work(&pearl180_work, msecs_to_jiffies(50));
}

/* Initialize the CCISM region before starting the modem. */
unsigned int pearl182_enable = 1;
module_param(pearl182_enable, uint, 0644);
MODULE_PARM_DESC(pearl182_enable, "1=initialize ccism_scp before MD START");
unsigned int pearl182_off = 0;          /* start offset (bytes) */
module_param(pearl182_off, uint, 0644);
unsigned int pearl182_pat = 0;          /* 0=fill by offset number; anything else=write that value everywhere */
module_param(pearl182_pat, uint, 0644);
unsigned int pearl182_len = 0x8000;     /* coverage length */
module_param(pearl182_len, uint, 0644);

void pearl182_init_ccism(void)
{
	struct ccci_smem_region *r;
	u32 *p;
	u32 i, n;

	if (!pearl182_enable)
		return;
	r = ccci_md_get_smem_by_user_id(MD_SYS1, SMEM_USER_CCISM_SCP);
	if (!r || !r->base_ap_view_vir) {
		CCCI_ERROR_LOG(MD_SYS1, FSM, "PEARL-182: ccism_scp region not available\n");
		return;
	}
	p = (u32 *)r->base_ap_view_vir;
	n = r->size / 4;
	if (pearl182_len / 4 < n)
		n = pearl182_len / 4;
	for (i = 0; i < n; i++)
		p[i] = pearl182_pat ? pearl182_pat
				    : (0xcc150000 | ((i * 4) & 0xffff));
	mb();
	CCCI_NORMAL_LOG(MD_SYS1, FSM,
		"PEARL-182: ccism_scp filled off=0x%x len=0x%x pat=0x%x (first word=0x%x)\n",
		pearl182_off, pearl182_len, pearl182_pat, p[0]);
}

/* ===== PEARL-191: after READY, re-send MD_STATE=2 to the SCP like the normal device =====
 *
 * yuechu (normal device) right after md_state 3->4 (READY):
 *   [9.256] [ccci1/fsm] IPI send op_id=1/data=0x2, size=8
 * pearl has only ever sent data=0x1 (during boot) and 0x3 (on exception),
 * never 0x2. Enumeration: op 1 = CCCI_OP_MD_STATE. Guessed that the SCP
 * needs this 2 to consider the MD ready and activate the MD<->SCP CCISM
 * path; otherwise the MD crashes on its own about 2 seconds after coming up.
 */
unsigned int pearl191_auto = 1;
module_param(pearl191_auto, uint, 0644);
MODULE_PARM_DESC(pearl191_auto, "1=re-send MD_STATE=2 to the SCP after MD READY");
unsigned int pearl191_val = 2;
module_param(pearl191_val, uint, 0644);
MODULE_PARM_DESC(pearl191_val, "MD_STATE value to re-send (2 on the normal device)");

static void pearl191_work_fn(struct work_struct *w)
{
	u32 v = pearl191_val;
	int ret;
	int i;

	for (i = 0; i < 3; i++) {
		ret = ccci_scp_ipi_send(MD_SYS1, CCCI_OP_MD_STATE, &v);
		CCCI_NORMAL_LOG(MD_SYS1, FSM,
			"PEARL-191: IPI MD_STATE=%u ret=%d (attempt %d)\n",
			v, ret, i + 1);
		msleep(300);
	}
}
static DECLARE_DELAYED_WORK(pearl191_work, pearl191_work_fn);

void pearl191_on_md_state(int state)
{
	if (!pearl191_auto || state != 4)   /* READY */
		return;
	CCCI_NORMAL_LOG(MD_SYS1, FSM,
		"PEARL-191: MD READY -> re-sending MD_STATE=%u to the SCP\n", pearl191_val);
	schedule_delayed_work(&pearl191_work, msecs_to_jiffies(20));
}

/* ===== PEARL-194: after READY, re-send system message 0x110 like the normal device =====
 *
 * The normal device (yuechu) sent after READY (9.254s):
 *   [9.257] system message (ffffffff 11b 2 0)   <- 0x11B, we have it
 *   [10.082] system message (ffffffff 110 2 0)  <- **0x110**, we never sent it
 * 0x110 appears about 0.83s after READY, while pearl's MD crashes about 2.1s
 * after READY -- the timing fits "the MD is waiting for 0x110" perfectly.
 * Re-send it over the same path as 0x11B.
 */
unsigned int pearl194_auto = 1;
module_param(pearl194_auto, uint, 0644);
MODULE_PARM_DESC(pearl194_auto, "1=re-send system message 0x110 after MD READY");
unsigned int pearl194_msg = 0x110;
module_param(pearl194_msg, uint, 0644);
MODULE_PARM_DESC(pearl194_msg, "message number to re-send (0x110 on the normal device)");
unsigned int pearl194_delay_ms = 830;
module_param(pearl194_delay_ms, uint, 0644);
MODULE_PARM_DESC(pearl194_delay_ms, "re-send delay (about 830ms after READY on the normal device)");

static void pearl194_work_fn(struct work_struct *w)
{
	int ret;

	ret = ccci_port_send_msg_to_md(MD_SYS1, CCCI_SYSTEM_TX,
				       pearl194_msg, 0, 1);
	CCCI_NORMAL_LOG(MD_SYS1, FSM,
		"PEARL-194: re-sent system message 0x%x ret=%d\n",
		pearl194_msg, ret);
	/* re-send twice more, in case the first lands outside the window */
	msleep(400);
	ret = ccci_port_send_msg_to_md(MD_SYS1, CCCI_SYSTEM_TX,
				       pearl194_msg, 0, 1);
	CCCI_NORMAL_LOG(MD_SYS1, FSM,
		"PEARL-194: second send 0x%x ret=%d\n", pearl194_msg, ret);
}
static DECLARE_DELAYED_WORK(pearl194_work, pearl194_work_fn);

void pearl194_on_md_state(int state)
{
	if (!pearl194_auto || state != 4)
		return;
	CCCI_NORMAL_LOG(MD_SYS1, FSM,
		"PEARL-194: MD READY -> re-send 0x%x in %u ms\n",
		pearl194_delay_ms, pearl194_msg);
	schedule_delayed_work(&pearl194_work,
			      msecs_to_jiffies(pearl194_delay_ms));
}

static void pearl_ccif2_map(void)
{
	if (!pearl_ccif2_ap_base)
		pearl_ccif2_ap_base = ioremap(PEARL_CCIF2_AP_PA, 0x1000);
	if (!pearl_ccif2_md_base)
		pearl_ccif2_md_base = ioremap(PEARL_CCIF2_MD_PA, 0x1000);
}

/* The SCP reads the same layout in both AP and modem SRAM windows. */
static void pearl_ccif2_write_smem(void __iomem *base, u32 key_lo, u32 key_hi,
				   u32 smem_phy)
{
	void __iomem *data = base + PEARL_CCIF2_CHDATA;

	writel(key_lo, data);
	writel(key_hi, data + 4);
	writel(smem_phy, data + 8);
	writel(pearl_ccism_layout ? pearl_ccism_md_base : smem_phy, data + 12);
	writel(pearl_ccism_layout ? pearl_ccism_size : smem_phy, data + 16);
}

static void pearl_scp_smem_publish(u32 smem_phy)
{
	u32 key_lo = pearl169_key_lo();
	u32 key_hi = pearl169_key_hi();

	if (pearl_scp_smem_force)
		smem_phy = pearl_scp_smem_force;
	if (pearl_ccism_view)
		smem_phy += 0x50000000;

	scp_set_clk_cg(1);
	pearl_ccif2_map();
	if (!pearl_ccif2_ap_base) {
		CCCI_ERROR_LOG(MD_SYS1, FSM, "cannot map CCIF2 AP window\n");
		return;
	}

	if (pearl_ccif2_md_base)
		pearl_ccif2_write_smem(pearl_ccif2_md_base, key_lo, key_hi, smem_phy);
	pearl_ccif2_write_smem(pearl_ccif2_ap_base, key_lo, key_hi, smem_phy);
	/* Make both writes visible to SCP before sending CCCI_OP_SHM_INIT. */
	mb();
}

/* PEARL-30: proactively push the CCISM shared memory to the SCP, without waiting for the MD's 0x11A.
 *
 * The vendor does memset(smem) + IPI(CCCI_OP_SHM_INIT) only after the MD
 * replies 0x11A; but measured, the MD never replied 0x11A at all (the 0x11A
 * handler registered fine and was never called once), so the SCP never gets
 * the CCISM smem address -> never RBREADY -> 0x11B never sent -> the MD's
 * ccismcore gets stuck in GPD submission -> 40s timeout -> assert at
 * ccismcore_ccci.c:2004. This entry lets the chain skip "waiting for 0x11A"
 * and have the AP push it along. */
int pearl_ccism_force_init(void)
{
	struct ccci_smem_region *ccism_scp;
	u32 phy;
	int ret;

	ccism_scp = ccci_md_get_smem_by_user_id(MD_SYS1, SMEM_USER_CCISM_SCP);
	if (!ccism_scp || !ccism_scp->base_ap_view_vir) {
		CCCI_ERROR_LOG(MD_SYS1, FSM,
			"PEARL-CCISM force_init: ccism_scp(%px) not ready\n",
			ccism_scp);
		return -1;
	}

	memset_io(ccism_scp->base_ap_view_vir, 0, ccism_scp->size);
	CCCI_NORMAL_LOG(MD_SYS1, FSM,
		"PEARL-CCISM force_init: memset va=%px sz=0x%x pa=0x%llx scp_state=%d\n",
		ccism_scp->base_ap_view_vir, ccism_scp->size,
		(unsigned long long)ccism_scp->base_ap_view_phy,
		atomic_read(&scp_state));

	phy = (u32)ccism_scp->base_ap_view_phy;
	/* PEARL-CCIF2: the SCP reads key+addr from CCIF2 SRAM, not from the IPI
	 * payload; these two words must be in place before the IPI, or the SCP
	 * prints no support smem ! */
	pearl_scp_smem_publish(phy);
	/* PEARL-SCPVIEW138: the IPI payload also uses the SCP view (consistent with the CCIF2 publish) */
	{
		u32 phy_v = phy + 0x50000000;
		u64 phy64 = (u64)phy;
		u64 phy64v = (u64)phy_v;
		u32 trip[3] = { phy, pearl_ccism_md_base, pearl_ccism_size };

		switch (pearl_ccism_ipi_mode) {
		case 0:
			/* PEARL-172: use the adjustable base (0x8e02c000 on the normal device) */
		phy = pearl172_pub_base;
		ret = ccci_scp_ipi_send(MD_SYS1, CCCI_OP_SHM_INIT, &phy);
			break;
		case 1:
			ret = ccci_scp_ipi_send(MD_SYS1, CCCI_OP_SHM_INIT, &phy_v);
			break;
		case 2:
			ret = ccci_scp_ipi_send(MD_SYS1, CCCI_OP_SHM_INIT, &phy64);
			break;
		case 3:
			ret = ccci_scp_ipi_send(MD_SYS1, CCCI_OP_SHM_INIT, &phy64v);
			break;
		default:
			ret = ccci_scp_ipi_send(MD_SYS1, CCCI_OP_SHM_INIT, trip);
			break;
		}
		CCCI_NORMAL_LOG(MD_SYS1, FSM,
			"PEARL-162: IPI SHM_INIT mode=%u ap=0x%x scp=0x%x ret=%d\n",
			pearl_ccism_ipi_mode, phy, phy_v, ret);
	}
	return ret;
}
EXPORT_SYMBOL(pearl_ccism_force_init);

int fsm_ccism_init_ack_handler(int md_id, int data)
{
#ifdef FEATURE_SCP_CCCI_SUPPORT
	struct ccci_smem_region *ccism_scp;

	/* PEARL-29: this line is the golden evidence that "the MD really
	 * replied 0x11A". Earlier rounds could never distinguish "the MD did not
	 * receive 0x119" from "received but did not reply"; with this, injection
	 * experiment results become decidable. */
	CCCI_NORMAL_LOG(md_id, FSM,
		"PEARL-CCISM: got CCISM_SHM_INIT_ACK(0x11A) data=0x%x\n", data);

	ccism_scp = ccci_md_get_smem_by_user_id(md_id, SMEM_USER_CCISM_SCP);

	/* PEARL-25: there used to be no NULL check here; a misconfigured region
	 * crashed on a NULL pointer. Measured "md1 get scp-sys-md1-main failed"
	 * shows the resource really can be missing. */
	if (ccism_scp == NULL || ccism_scp->base_ap_view_vir == NULL) {
		CCCI_ERROR_LOG(md_id, FSM,
			"CCISM_SHM_INIT_ACK: ccism_scp(%px) not ready\n",
			ccism_scp);
		return 0;
	}
	memset_io(ccism_scp->base_ap_view_vir, 0, ccism_scp->size);
	/* PEARL-CCIF2: same as force_init, the key must land in CCIF2 SRAM first */
	pearl_scp_smem_publish((u32)ccism_scp->base_ap_view_phy);
	ccci_scp_ipi_send(md_id, CCCI_OP_SHM_INIT,
		&ccism_scp->base_ap_view_phy);
#endif
	return 0;
}

static int fsm_sim_type_handler(int md_id, int data)
{
	struct ccci_per_md *per_md_data = ccci_get_per_md_data(md_id);

	per_md_data->sim_type = data;
	return 0;
}

#ifdef CCCI_KMODULE_ENABLE
#ifdef FEATURE_SCP_CCCI_SUPPORT
#ifdef CCCI_SCP_DRIVER_BUILTIN
void fsm_scp_init0(void)
{
	enum MD_STATE_FOR_USER state =
		ccci_fsm_get_md_state_for_user(ccci_scp_ctl.md_id);
	mutex_init(&scp_ipi_tx_mutex);

	if (!init_work_done) {
		INIT_WORK(&scp_ipi_rx_work, ccci_scp_ipi_rx_work);
		init_work_done = 1;
	}
	init_waitqueue_head(&scp_ipi_rx_wq);
	ccci_skb_queue_init(&scp_ipi_rx_skb_list, 16, 16, 0);

	CCCI_NORMAL_LOG(-1, FSM, "register IPI\n");
	/* PEARL-170: register IPI_IN_APCCCI_0 immediately.
	 * On the normal device (yuechu) the SCP sends a CCCI IPI already at
	 * t≈3.13s ("IPI send 0/0x2"), while we deferred registration to
	 * scp_ready (t≈3.85s) => that message was lost. Now that the SCP-side
	 * conap/CCCI smem/key/READY are all fine, registering early is safe. */
	if (pearl170_early_reg && !pearl_scp_ipi_registered)
		pearl_scp_ipi_register_now("PEARL-170:early");

#if (MD_GENERATION >= 6297)
	/* The vendor registers IPI_IN_APCCCI_0 when SCP is ready. */
	pearl_scp_ipi_register_now("scp_ready");
#else
	if (scp_ipi_registration(IPI_APCCCI, ccci_scp_ipi_handler,
		"AP CCCI") != SCP_IPI_DONE)
		CCCI_ERROR_LOG(-1, FSM, "register IPI fail!\n");
#endif
	atomic_set(&scp_state, SCP_CCCI_STATE_BOOTING);

	/* PEARL-CCISMPUB (r129): hand the CCISM_SCP shared memory to the SCP as
	 * soon as it is ready. The vendor publishes only after the MD replies
	 * 0x11A; with the MD stuck in early boot the SCP would never get it ->
	 * no CCISM service on the SCP side -> no CCCI_OP_SCP_STATE -> AP/MD/SCP
	 * all wait forever.
	 */
	if (pearl_ccism_publish && !pearl_ccism_force_inited) {
		int __fi129 = pearl_ccism_force_init();

		CCCI_NORMAL_LOG(-1, FSM,
			"PEARL-CCISMPUB: publish CCISM_SCP at %s ret=%d\n",
			"scp_init0", __fi129);
		if (__fi129 == 0)
			pearl_ccism_force_inited = 1;
		/* PEARL-SCPREPUB: periodic re-send during boot (30 x 500ms, covering the MD boot window) */
		if (!pearl_scp_repub_cnt)
			schedule_delayed_work(&pearl_scp_repub_work,
				msecs_to_jiffies(500));
	}

	if (state != MD_STATE_INVALID)
		ccci_scp_md_state_sync(state);
}

/* PEARL-28 stage 2: where IPI_IN_APCCCI_0 is really registered (idempotent).
 * Return value: >0 = registered this time; 0 = already registered earlier
 * (skipped); <0 = registration failed.
 */
int pearl_scp_ipi_register_now(const char *why)
{
	enum MD_STATE_FOR_USER state;
	int ret;

	if (scp_register_done) {
		CCCI_NORMAL_LOG(-1, FSM,
			"PEARL-28 register: already done, skip (%s)\n", why);
		return 0;
	}

#if (MD_GENERATION >= 6297)
	ret = mtk_ipi_register(&scp_ipidev, IPI_IN_APCCCI_0,
		(void *)ccci_scp_ipi_handler, NULL, &scp_ipi_rx_msg);
	if (ret != IPI_ACTION_DONE) {
		CCCI_ERROR_LOG(-1, FSM,
			"PEARL-28 register: mtk_ipi_register failed ret=%d (%s)\n",
			ret, why);
		return -1;
	}
#else
	if (scp_ipi_registration(IPI_APCCCI, ccci_scp_ipi_handler,
		"AP CCCI") != SCP_IPI_DONE) {
		CCCI_ERROR_LOG(-1, FSM,
			"PEARL-28 register: scp_ipi_registration failed (%s)\n",
			why);
		return -1;
	}
#endif
	scp_register_done = 1;
	pearl_scp_ipi_registered = 1;
	atomic_set(&scp_state, SCP_CCCI_STATE_BOOTING);

	/* PEARL-CCISMPUB (r129): hand the CCISM_SCP shared memory to the SCP as
	 * soon as it is ready. The vendor publishes only after the MD replies
	 * 0x11A; with the MD stuck in early boot the SCP would never get it ->
	 * no CCISM service on the SCP side -> no CCCI_OP_SCP_STATE -> AP/MD/SCP
	 * all wait forever.
	 */
	if (pearl_ccism_publish && !pearl_ccism_force_inited) {
		int __fi129 = pearl_ccism_force_init();

		CCCI_NORMAL_LOG(-1, FSM,
			"PEARL-CCISMPUB: publish CCISM_SCP at %s ret=%d\n",
			why, __fi129);
		if (__fi129 == 0)
			pearl_ccism_force_inited = 1;
		/* PEARL-SCPREPUB: periodic re-send during boot (30 x 500ms, covering the MD boot window) */
		if (!pearl_scp_repub_cnt)
			schedule_delayed_work(&pearl_scp_repub_work,
				msecs_to_jiffies(500));
	}

	if (!pearl_ccism_force_inited)
		return 0;
	/* PEARL-168: after the SCP is ready, register conap receive and
	 * (optionally) send INIT */
	if (pearl168_conap_auto && !pearl168_registered) {
		pearl168_registered = 1;
		pearl168_conap_register();
		pearl168_conap_send(PEARL168_MSG_INIT, pearl168_shm_addr,
				    pearl168_shm_size);
	}
	atomic_set(&scp_state, SCP_CCCI_STATE_RBREADY);
	state = ccci_fsm_get_md_state_for_user(ccci_scp_ctl.md_id);
	CCCI_NORMAL_LOG(-1, FSM,
		"PEARL-28 register: IPI_IN_APCCCI_0 registered OK (%s), md_state=%d\n",
		why, state);
	if (state != MD_STATE_INVALID)
		ccci_scp_md_state_sync(state);
	return 1;
}

void pearl_scp_ipi_register_info(int *registered, int *auto_registered,
				int *early_flag)
{
	if (registered)
		*registered = (int)pearl_scp_ipi_registered;
	if (auto_registered)
		*auto_registered = scp_register_auto_path;
#ifdef PEARL28_EARLY_IPI_REG
	if (early_flag)
		*early_flag = 1;
#else
	if (early_flag)
		*early_flag = 0;
#endif
}

static int apsync_event(struct notifier_block *this,
	unsigned long event, void *ptr)
{
	switch (event) {
	case SCP_EVENT_READY:
		fsm_scp_init0();
		break;
	}

	return NOTIFY_DONE;
}

static struct notifier_block apsync_notifier = {
	.notifier_call = apsync_event,
};
#endif	/* CCCI_SCP_DRIVER_BUILTIN */
#endif
#endif
int fsm_scp_init(struct ccci_fsm_scp *scp_ctl)
{
#ifndef CCCI_KMODULE_ENABLE
	struct ccci_fsm_ctl *ctl =
		container_of(scp_ctl, struct ccci_fsm_ctl, scp_ctl);
#endif
	int ret = 0;

#ifdef FEATURE_SCP_CCCI_SUPPORT
#ifdef CCCI_SCP_DRIVER_BUILTIN
	scp_A_register_notify(&apsync_notifier);
#else
	/* PEARL-25: scp_A_register_notify is exported by scp.ko and built-in CCCI
	 * cannot reference it. Its only job is to hook SCP_EVENT_READY to
	 * fsm_scp_init0() (IPI registration), and with scp.ko not loaded that
	 * event never comes. What really decides HS2 is the two
	 * register_ccci_sys_call_back() calls below, which run as usual. */
	CCCI_NORMAL_LOG(-1, FSM,
		"PEARL-27 gate-off: skip scp_A_register_notify (SCP builtin, glue isolated)\n");
#endif
#endif
#ifndef CCCI_KMODULE_ENABLE
	scp_ctl->md_id = ctl->md_id;
#endif
#ifdef FEATURE_SCP_CCCI_SUPPORT
	INIT_WORK(&scp_ctl->scp_md_state_sync_work,
		ccci_scp_md_state_sync_work);
	register_ccci_sys_call_back(scp_ctl->md_id, CCISM_SHM_INIT_ACK,
		fsm_ccism_init_ack_handler);
#endif

	register_ccci_sys_call_back(scp_ctl->md_id, MD_SIM_TYPE,
		fsm_sim_type_handler);

	/* PEARL-30 (r121): autoreg=3 -> registration starts at builtin start
	 * (~2.2s); scp_ipidev is ready at 1.697s and retries cover the rest.
	 * Far ahead of MD power-on (7.2s). */
	if (pearl_scp_ipi_autoreg == 3 && scp_ctl->md_id == MD_SYS1)
		schedule_delayed_work(&pearl_scp_ipi_early_work, 0);

	return ret;
}

#ifdef CCCI_KMODULE_ENABLE
/* PEARL-25: this tree folds the SCP glue into the built-in ccci_md_all
 * instead of using the vendor "mediatek,ccci_md_scp" platform device (this
 * machine's DTS has no such node, and scp.ko hangs the moment it is
 * insmod'ed). So ccci_fsm_init() calls this entry directly to install
 * fsm_scp_init()'s two register_ccci_sys_call_back() hooks -- exactly what
 * the modem's HS2 stage is missing (CCISM_SHM_INIT_ACK / MD_SIM_TYPE).
 */
void ccci_fsm_scp_builtin_start(void)
{
	int ret;

	if (ccci_scp_ctl.md_id != MD_SYS1)
		return;

	ret = fsm_scp_init(&ccci_scp_ctl);
	CCCI_NORMAL_LOG(-1, FSM,
		"PEARL-25 %s: fsm_scp_init ret=%d md_id=%d sync=%ps\n",
		__func__, ret, ccci_scp_ctl.md_id,
		(void *)ccci_scp_ctl.md_state_sync);
	ccci_fsm_scp_register(ccci_scp_ctl.md_id, &ccci_scp_ctl);
}
#endif

static int ccif_scp_clk_init(struct device *dev)
{
	int idx;

	for (idx = 0; idx < ARRAY_SIZE(scp_clk_table); idx++) {
		scp_clk_table[idx].clk_ref = devm_clk_get(dev,
			scp_clk_table[idx].clk_name);
		if (IS_ERR(scp_clk_table[idx].clk_ref)) {
			CCCI_ERROR_LOG(-1, FSM,
				"%s: scp get %s failed\n",
				__func__, scp_clk_table[idx].clk_name);
			scp_clk_table[idx].clk_ref = NULL;
			return -1;
		}
	}

	return 0;
}

#ifdef CCCI_KMODULE_ENABLE
#ifdef FEATURE_SCP_CCCI_SUPPORT
static int ccci_scp_probe(struct platform_device *pdev)
{
	int ret;

	ret = ccif_scp_clk_init(&pdev->dev);
	if (ret < 0) {
		CCCI_ERROR_LOG(-1, FSM, "ccif scp clk init fail");
		return ret;
	}

	ret = fsm_scp_init(&ccci_scp_ctl);
	if (ret < 0) {
		CCCI_ERROR_LOG(-1, FSM, "ccci get scp info fail");
		return ret;
	}
	ccci_fsm_scp_register(0, &ccci_scp_ctl);
	return 0;
}


static const struct of_device_id ccci_scp_of_ids[] = {
	{.compatible = "mediatek,ccci_md_scp"},
	{}
};

static struct platform_driver ccci_scp_driver = {

	.driver = {
		.name = "ccci_md_scp",
		.of_match_table = ccci_scp_of_ids,
	},

	.probe = ccci_scp_probe,
};

static int __init ccci_scp_init(void)
{
	int ret;

	CCCI_NORMAL_LOG(-1, FSM, "ccci scp driver init start\n");

	ret = platform_driver_register(&ccci_scp_driver);
	if (ret) {
		CCCI_ERROR_LOG(-1, FSM, "ccci scp driver init fail %d", ret);
		return ret;
	}
	CCCI_NORMAL_LOG(-1, FSM, "ccci scp driver init end\n");
	return 0;
}

module_init(ccci_scp_init);
#endif
MODULE_AUTHOR("ccci");
MODULE_DESCRIPTION("ccci scp driver");
MODULE_LICENSE("GPL");

#endif
