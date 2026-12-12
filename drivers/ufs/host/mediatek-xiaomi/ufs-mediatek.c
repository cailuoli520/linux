// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2019 MediaTek Inc.
 * Authors:
 *	Stanley Chu <stanley.chu@mediatek.com>
 *	Peter Wang <peter.wang@mediatek.com>
 */

#include <linux/arm-smccc.h>
#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/phy/phy.h>
#include <linux/platform_device.h>
#include <linux/pm_qos.h>
#include <linux/regulator/consumer.h>
#include <linux/reset.h>
#include <linux/sched/clock.h>
#include <linux/soc/mediatek/mtk_sip_svc.h>

#include <ufs/ufshcd.h>
#include "ufshcd-pltfrm.h"
#include <ufs/ufs_quirks.h>
#include <ufs/unipro.h>
#include "ufs-mediatek.h"

#define CREATE_TRACE_POINTS
#include "ufs-mediatek-trace.h"
#undef CREATE_TRACE_POINTS

#define ufs_mtk_va09_pwr_ctrl(res, on) \
	ufs_mtk_smc(UFS_MTK_SIP_VA09_PWR_CTRL, res, on)

#define ufs_mtk_crypto_ctrl(res, enable) \
	ufs_mtk_smc(UFS_MTK_SIP_CRYPTO_CTRL, res, enable)

#define ufs_mtk_ref_clk_notify(on, res) \
	ufs_mtk_smc(UFS_MTK_SIP_REF_CLK_NOTIFICATION, res, on)

#define ufs_mtk_device_reset_ctrl(high, res) \
	ufs_mtk_smc(UFS_MTK_SIP_DEVICE_RESET, res, high)

#define ufs_mtk_host_pwr_ctrl(on, res) \
	ufs_mtk_smc(UFS_MTK_SIP_HOST_PWR_CTRL, res, on)

#define ufs_mtk_get_vcc_info(res) \
	ufs_mtk_smc(UFS_MTK_SIP_GET_VCC_INFO, res)

#define ufs_mtk_device_pwr_ctrl(on, ufs_version, res) \
	ufs_mtk_smc(UFS_MTK_SIP_DEVICE_PWR_CTRL, res, on, ufs_version)

static const struct ufs_dev_quirk ufs_mtk_dev_fixups[] = {
	{
		.wmanufacturerid = UFS_VENDOR_SKHYNIX,
		.model = "H9HQ21AFAMZDAR",
		.quirk = UFS_DEVICE_QUIRK_SUPPORT_EXTENDED_FEATURES,
	},
	{
		.wmanufacturerid = UFS_VENDOR_SKHYNIX,
		.model = "H9HQ15AFAMBDAR",
		.quirk = UFS_DEVICE_QUIRK_DELAY_BEFORE_LPM,
	},
	{}
};

static int ufs_mtk_init_vcc(struct ufs_hba *hba);
static void ufs_mtk_exit(struct ufs_hba *hba);

static const struct of_device_id ufs_mtk_of_match[] = {
	{ .compatible = "mediatek,mt8183-ufshci" },
	{},
};
MODULE_DEVICE_TABLE(of, ufs_mtk_of_match);

static bool ufs_mtk_is_boost_crypt_enabled(struct ufs_hba *hba)
{
	struct ufs_mtk_host *host = ufshcd_get_variant(hba);

	return !!(host->caps & UFS_MTK_CAP_BOOST_CRYPT_ENGINE);
}

static bool ufs_mtk_is_va09_supported(struct ufs_hba *hba)
{
	struct ufs_mtk_host *host = ufshcd_get_variant(hba);

	return !!(host->caps & UFS_MTK_CAP_VA09_PWR_CTRL);
}

static bool ufs_mtk_is_broken_vcc(struct ufs_hba *hba)
{
	struct ufs_mtk_host *host = ufshcd_get_variant(hba);

	return !!(host->caps & UFS_MTK_CAP_BROKEN_VCC);
}

static bool ufs_mtk_is_force_vsx_lpm(struct ufs_hba *hba)
{
	struct ufs_mtk_host *host = ufshcd_get_variant(hba);

	return !!(host->caps & UFS_MTK_CAP_FORCE_VSx_LPM);
}

static int ufs_mtk_cfg_unipro_cg(struct ufs_hba *hba, bool enable)
{
	u32 tmp;
	int ret;

	ret = ufshcd_dme_get(hba, UIC_ARG_MIB(VS_SAVEPOWERCONTROL), &tmp);
	if (ret)
		return ret;
	if (enable)
		tmp |= BIT(RX_SYMBOL_CLK_GATE_EN) | BIT(SYS_CLK_GATE_EN) |
		       BIT(TX_CLK_GATE_EN);
	else
		tmp &= ~(BIT(RX_SYMBOL_CLK_GATE_EN) | BIT(SYS_CLK_GATE_EN) |
			 BIT(TX_CLK_GATE_EN));
	ret = ufshcd_dme_set(hba, UIC_ARG_MIB(VS_SAVEPOWERCONTROL), tmp);
	if (ret)
		return ret;
	ret = ufshcd_dme_get(hba, UIC_ARG_MIB(VS_DEBUGCLOCKENABLE), &tmp);
	if (ret)
		return ret;
	if (enable)
		tmp &= ~BIT(TX_SYMBOL_CLK_REQ_FORCE);
	else
		tmp |= BIT(TX_SYMBOL_CLK_REQ_FORCE);
	return ufshcd_dme_set(hba, UIC_ARG_MIB(VS_DEBUGCLOCKENABLE), tmp);
}

static void ufs_mtk_crypto_enable(struct ufs_hba *hba)
{
	struct arm_smccc_res res;

	ufs_mtk_crypto_ctrl(res, 1);
	if (res.a0) {
		dev_info(hba->dev, "%s: crypto enable failed, err: %lu\n",
			 __func__, res.a0);
		hba->caps &= ~UFSHCD_CAP_CRYPTO;
	}
}

static int ufs_mtk_host_reset(struct ufs_hba *hba)
{
	struct ufs_mtk_host *host = ufshcd_get_variant(hba);
	int ret, err;

	ret = reset_control_assert(host->hci_reset);
	if (ret)
		return ret;
	ret = reset_control_assert(host->crypto_reset);
	if (ret)
		goto deassert_hci;
	ret = reset_control_assert(host->unipro_reset);
	if (ret)
		goto deassert_crypto;
	usleep_range(100, 110);
	ret = reset_control_deassert(host->unipro_reset);
deassert_crypto:
	err = reset_control_deassert(host->crypto_reset);
	if (!ret)
		ret = err;
deassert_hci:
	err = reset_control_deassert(host->hci_reset);
	if (!ret)
		ret = err;
	return ret;
}

static int ufs_mtk_init_reset_control(struct ufs_hba *hba,
				      struct reset_control **rc,
				      const char *name)
{
	*rc = devm_reset_control_get_optional_exclusive(hba->dev, name);
	if (IS_ERR(*rc))
		return dev_err_probe(hba->dev, PTR_ERR(*rc),
				     "failed to get %s reset\n", name);
	return 0;
}

static int ufs_mtk_init_reset(struct ufs_hba *hba)
{
	struct ufs_mtk_host *host = ufshcd_get_variant(hba);
	int ret;

	ret = ufs_mtk_init_reset_control(hba, &host->hci_reset, "hci_rst");
	if (ret)
		return ret;
	ret = ufs_mtk_init_reset_control(hba, &host->unipro_reset, "unipro_rst");
	if (ret)
		return ret;
	return ufs_mtk_init_reset_control(hba, &host->crypto_reset, "crypto_rst");
}

static int ufs_mtk_hce_enable_notify(struct ufs_hba *hba,
				     enum ufs_notify_change_status status)
{
	struct ufs_mtk_host *host = ufshcd_get_variant(hba);
	int ret;

	if (status != PRE_CHANGE)
		return 0;

	/* Failed manual Hibern8 entry gets no POST callback from current core. */
	mutex_lock(&hba->ahit_mutex);
	if (host->ahit_forced_off) {
		if (hba->ahit_disable_depth)
			hba->ahit_disable_depth--;
		host->ahit_forced_off = false;
	}
	mutex_unlock(&hba->ahit_mutex);

	if (host->unipro_lpm) {
		hba->vps->hba_enable_delay_us = 0;
	} else {
		hba->vps->hba_enable_delay_us = 600;
		ret = ufs_mtk_host_reset(hba);
		if (ret)
			return ret;
	}

	if (hba->caps & UFSHCD_CAP_CRYPTO)
		ufs_mtk_crypto_enable(hba);

	if (host->caps & UFS_MTK_CAP_DISABLE_AH8) {
		mutex_lock(&hba->ahit_mutex);
		hba->capabilities &= ~MASK_AUTO_HIBERN8_SUPPORT;
		WRITE_ONCE(hba->ahit, 0);
		ufshcd_writel(hba, 0, REG_AUTO_HIBERNATE_IDLE_TIMER);
		mutex_unlock(&hba->ahit_mutex);
	}

	ufshcd_writel(hba,
		      ufshcd_readl(hba, REG_UFS_XOUFS_CTRL) | 0x80,
		      REG_UFS_XOUFS_CTRL);

	return 0;
}

static int ufs_mtk_bind_mphy(struct ufs_hba *hba)
{
	struct ufs_mtk_host *host = ufshcd_get_variant(hba);
	struct device *dev = hba->dev;
	int ret;

	/* Only boards with no PHY binding may omit explicit PHY control. */
	if (!of_property_present(dev->of_node, "phys"))
		return 0;
	host->mphy = devm_of_phy_get_by_index(dev, dev->of_node, 0);
	if (!IS_ERR(host->mphy))
		return 0;
	ret = PTR_ERR(host->mphy);
	host->mphy = NULL;
	return dev_err_probe(dev, ret, "failed to get UFS PHY\n");
}

static int ufs_mtk_setup_ref_clk(struct ufs_hba *hba, bool on)
{
	struct ufs_mtk_host *host = ufshcd_get_variant(hba);
	struct arm_smccc_res res;
	ktime_t timeout, time_checked;
	u32 value;

	if (host->ref_clk_enabled == on)
		return 0;

	if (on) {
		ufs_mtk_ref_clk_notify(on, res);
		ufshcd_writel(hba, REFCLK_REQUEST, REG_UFS_REFCLK_CTRL);
	} else {
		ufshcd_delay_us(host->ref_clk_gating_wait_us, 10);
		ufshcd_writel(hba, REFCLK_RELEASE, REG_UFS_REFCLK_CTRL);
	}

	/* Wait for ack */
	timeout = ktime_add_us(ktime_get(), REFCLK_REQ_TIMEOUT_US);
	do {
		time_checked = ktime_get();
		value = ufshcd_readl(hba, REG_UFS_REFCLK_CTRL);

		/* Wait until ack bit equals to req bit */
		if (((value & REFCLK_ACK) >> 1) == (value & REFCLK_REQUEST))
			goto out;

		usleep_range(100, 200);
	} while (ktime_before(time_checked, timeout));

	dev_err(hba->dev, "missing ack of refclk req, reg: 0x%x\n", value);

	/* Restore the previous request as well as its firmware vote. */
	ufshcd_writel(hba, host->ref_clk_enabled ? REFCLK_REQUEST :
		      REFCLK_RELEASE, REG_UFS_REFCLK_CTRL);
	ufs_mtk_ref_clk_notify(host->ref_clk_enabled, res);

	return -ETIMEDOUT;

out:
	host->ref_clk_enabled = on;
	if (on)
		ufshcd_delay_us(host->ref_clk_ungating_wait_us, 10);
	else
		ufs_mtk_ref_clk_notify(on, res);

	return 0;
}

static void ufs_mtk_setup_ref_clk_wait_us(struct ufs_hba *hba,
					  u16 gating_us, u16 ungating_us)
{
	struct ufs_mtk_host *host = ufshcd_get_variant(hba);

	if (hba->dev_info.clk_gating_wait_us) {
		host->ref_clk_gating_wait_us =
			hba->dev_info.clk_gating_wait_us;
	} else {
		host->ref_clk_gating_wait_us = gating_us;
	}

	host->ref_clk_ungating_wait_us = ungating_us;
}

static void ufs_mtk_dbg_sel(struct ufs_hba *hba)
{
	static u32 hw_ver;

	if (!hw_ver)
		hw_ver = ufshcd_readl(hba, REG_UFS_MTK_HW_VER);

	if (((hw_ver >> 16) & 0xFF) >= 0x36) {
		ufshcd_writel(hba, 0x820820, REG_UFS_DEBUG_SEL);
		ufshcd_writel(hba, 0x0, REG_UFS_DEBUG_SEL_B0);
		ufshcd_writel(hba, 0x55555555, REG_UFS_DEBUG_SEL_B1);
		ufshcd_writel(hba, 0xaaaaaaaa, REG_UFS_DEBUG_SEL_B2);
		ufshcd_writel(hba, 0xffffffff, REG_UFS_DEBUG_SEL_B3);
	} else {
		ufshcd_writel(hba, 0x20, REG_UFS_DEBUG_SEL);
	}
}

static void ufs_mtk_wait_idle_state(struct ufs_hba *hba,
			    unsigned long retry_ms)
{
	u64 timeout, time_checked;
	u32 val, sm;
	bool wait_idle;

	timeout = sched_clock() + retry_ms * 1000000UL;

	/* wait a specific time after check base */
	udelay(10);
	wait_idle = false;

	do {
		time_checked = sched_clock();
		ufs_mtk_dbg_sel(hba);
		val = ufshcd_readl(hba, REG_UFS_PROBE);

		sm = val & 0x1f;

		/*
		 * if state is in H8 enter and H8 enter confirm
		 * wait until return to idle state.
		 */
		if ((sm >= VS_HIB_ENTER) && (sm <= VS_HIB_EXIT)) {
			wait_idle = true;
			udelay(50);
			continue;
		} else if (!wait_idle)
			break;

		if (wait_idle && (sm == VS_HCE_BASE))
			break;
	} while (time_checked < timeout);

	if (wait_idle && sm != VS_HCE_BASE)
		dev_info(hba->dev, "wait idle tmo: 0x%x\n", val);
}

static int ufs_mtk_wait_link_state(struct ufs_hba *hba, u32 state,
				   unsigned long max_wait_ms)
{
	ktime_t timeout, time_checked;
	u32 val;

	timeout = ktime_add_ms(ktime_get(), max_wait_ms);
	do {
		time_checked = ktime_get();
		ufs_mtk_dbg_sel(hba);
		val = ufshcd_readl(hba, REG_UFS_PROBE);
		val = val >> 28;

		if (val == state)
			return 0;

		/* Sleep for max. 200us */
		usleep_range(100, 200);
	} while (ktime_before(time_checked, timeout));

	if (val == state)
		return 0;

	return -ETIMEDOUT;
}

static void ufs_mtk_pm_qos(struct ufs_hba *hba, bool qos_en)
{
	struct ufs_mtk_host *host = ufshcd_get_variant(hba);

	if (host && host->pm_qos_init) {
		if (qos_en)
			cpu_latency_qos_update_request(
				&host->pm_qos_req, 0);
		else
			cpu_latency_qos_update_request(
				&host->pm_qos_req,
				PM_QOS_DEFAULT_VALUE);
	}
}

static int ufs_mtk_mphy_power_on(struct ufs_hba *hba, bool on)
{
	struct ufs_mtk_host *host = ufshcd_get_variant(hba);
	struct arm_smccc_res res;
	int ret, err;

	if (!host->mphy || on == host->mphy_powered_on)
		return 0;

	if (on) {
		if (ufs_mtk_is_va09_supported(hba)) {
			ret = regulator_enable(host->reg_va09);
			if (ret)
				return ret;
			usleep_range(200, 210);
			ufs_mtk_va09_pwr_ctrl(res, 1);
		}
		ret = phy_power_on(host->mphy);
		if (ret) {
			if (ufs_mtk_is_va09_supported(hba)) {
				ufs_mtk_va09_pwr_ctrl(res, 0);
				err = regulator_disable(host->reg_va09);
				if (err)
					dev_err(hba->dev, "VA09 unwind failed: %d\n", err);
			}
			return ret;
		}
	} else {
		ret = phy_power_off(host->mphy);
		if (ret)
			return ret;
		if (ufs_mtk_is_va09_supported(hba)) {
			ufs_mtk_va09_pwr_ctrl(res, 0);
			ret = regulator_disable(host->reg_va09);
			if (ret) {
				/* Restore the PHY vote if its supply could not be dropped. */
				ufs_mtk_va09_pwr_ctrl(res, 1);
				err = phy_power_on(host->mphy);
				if (err) {
					host->mphy_powered_on = false;
					dev_err(hba->dev, "PHY restore failed: %d\n", err);
				}
				return ret;
			}
		}
	}
	host->mphy_powered_on = on;
	return 0;
}

static int ufs_mtk_get_host_clk(struct device *dev, const char *name,
				struct clk **clk_out)
{
	struct clk *clk;
	int err = 0;

	clk = devm_clk_get(dev, name);
	if (IS_ERR(clk))
		err = PTR_ERR(clk);
	else
		*clk_out = clk;

	return err;
}

static int ufs_mtk_boost_crypt(struct ufs_hba *hba, bool boost)
{
	struct ufs_mtk_host *host = ufshcd_get_variant(hba);
	struct ufs_mtk_crypt_cfg *cfg = host->crypt;
	int ret, err;

	if (!ufs_mtk_is_boost_crypt_enabled(hba) || host->crypt_boosted == boost)
		return 0;
	ret = clk_prepare_enable(cfg->clk_crypt_mux);
	if (ret)
		return ret;
	if (boost) {
		ret = regulator_set_voltage(cfg->reg_vcore, cfg->vcore_volt, INT_MAX);
		if (ret)
			goto out;
		ret = clk_set_parent(cfg->clk_crypt_mux, cfg->clk_crypt_perf);
		if (ret) {
			err = regulator_set_voltage(cfg->reg_vcore, 0, INT_MAX);
			if (err)
				dev_err(hba->dev, "crypto voltage unwind failed: %d\n", err);
			goto out;
		}
	} else {
		ret = clk_set_parent(cfg->clk_crypt_mux, cfg->clk_crypt_lp);
		if (ret)
			goto out;
		ret = regulator_set_voltage(cfg->reg_vcore, 0, INT_MAX);
		if (ret) {
			err = clk_set_parent(cfg->clk_crypt_mux, cfg->clk_crypt_perf);
			if (err)
				dev_err(hba->dev, "crypto clock restore failed: %d\n", err);
			goto out;
		}
	}
	host->crypt_boosted = boost;
out:
	clk_disable_unprepare(cfg->clk_crypt_mux);
	return ret;
}

static int ufs_mtk_init_host_clk(struct ufs_hba *hba, const char *name,
				 struct clk **clk)
{
	int ret;

	ret = ufs_mtk_get_host_clk(hba->dev, name, clk);
	if (ret) {
		dev_info(hba->dev, "%s: failed to get %s: %d", __func__,
			 name, ret);
	}

	return ret;
}

static int ufs_mtk_init_boost_crypt(struct ufs_hba *hba)
{
	struct ufs_mtk_host *host = ufshcd_get_variant(hba);
	struct ufs_mtk_crypt_cfg *cfg;
	struct device *dev = hba->dev;
	u32 volt;
	int ret;

	cfg = devm_kzalloc(dev, sizeof(*cfg), GFP_KERNEL);
	if (!cfg)
		return -ENOMEM;
	cfg->reg_vcore = devm_regulator_get(dev, "dvfsrc-vcore");
	if (IS_ERR(cfg->reg_vcore))
		return PTR_ERR(cfg->reg_vcore);
	ret = of_property_read_u32(dev->of_node, "boost-crypt-vcore-min", &volt);
	if (ret)
		return ret;
	ret = ufs_mtk_init_host_clk(hba, "crypt_mux", &cfg->clk_crypt_mux);
	if (ret)
		return ret;
	ret = ufs_mtk_init_host_clk(hba, "crypt_lp", &cfg->clk_crypt_lp);
	if (ret)
		return ret;
	ret = ufs_mtk_init_host_clk(hba, "crypt_perf", &cfg->clk_crypt_perf);
	if (ret)
		return ret;
	cfg->vcore_volt = volt;
	host->crypt = cfg;
	host->caps |= UFS_MTK_CAP_BOOST_CRYPT_ENGINE;
	return 0;
}

static int ufs_mtk_init_va09_pwr_ctrl(struct ufs_hba *hba)
{
	struct ufs_mtk_host *host = ufshcd_get_variant(hba);

	host->reg_va09 = devm_regulator_get(hba->dev, "va09");
	if (IS_ERR(host->reg_va09))
		return PTR_ERR(host->reg_va09);
	host->caps |= UFS_MTK_CAP_VA09_PWR_CTRL;
	return 0;
}

static int ufs_mtk_init_host_caps(struct ufs_hba *hba)
{
	struct ufs_mtk_host *host = ufshcd_get_variant(hba);
	struct device_node *np = hba->dev->of_node;
	int ret;

	if (of_property_read_bool(np, "mediatek,ufs-boost-crypt")) {
		ret = ufs_mtk_init_boost_crypt(hba);
		if (ret)
			return ret;
	}
	if (of_property_read_bool(np, "mediatek,ufs-support-va09")) {
		ret = ufs_mtk_init_va09_pwr_ctrl(hba);
		if (ret)
			return ret;
	}
	if (of_property_read_bool(np, "mediatek,ufs-disable-ah8"))
		host->caps |= UFS_MTK_CAP_DISABLE_AH8;
	if (of_property_read_bool(np, "mediatek,ufs-broken-vcc"))
		host->caps |= UFS_MTK_CAP_BROKEN_VCC;
	if (of_property_read_bool(np, "mediatek,ufs-delay-after-vcc-off"))
		host->caps |= UFS_MTK_CAP_DEALY_AFTER_VCC_OFF;
	dev_dbg(hba->dev, "Xiaomi host caps: %#x\n", host->caps);
	return 0;
}

/**
 * ufs_mtk_setup_clocks - enables/disable clocks
 * @hba: host controller instance
 * @on: If true, enable clocks else disable them.
 * @status: PRE_CHANGE or POST_CHANGE notify
 *
 * Returns 0 on success, non-zero on failure.
 */
static int ufs_mtk_setup_clocks(struct ufs_hba *hba, bool on,
				enum ufs_notify_change_status status)
{
	struct ufs_mtk_host *host = ufshcd_get_variant(hba);
	bool clk_pwr_off = false, phy_acquired = false, ref_acquired;
	int ret, err;

	/* The generic core enables host clocks before variant init. */
	if (!host)
		return 0;
	if (!on && status == PRE_CHANGE) {
		if (ufshcd_is_link_off(hba)) {
			clk_pwr_off = true;
		} else if (ufshcd_is_link_hibern8(hba) ||
			   (!ufshcd_can_hibern8_during_gating(hba) &&
			    ufshcd_is_auto_hibern8_enabled(hba))) {
			ret = ufs_mtk_wait_link_state(hba, VS_LINK_HIBERN8, 15);
			if (ret)
				return ret;
			clk_pwr_off = true;
		}
		if (!clk_pwr_off)
			return 0;
		ret = ufs_mtk_boost_crypt(hba, false);
		if (ret)
			return ret;
		ret = ufs_mtk_setup_ref_clk(hba, false);
		if (ret)
			goto restore_boost;
		if (host->phy_clk_on) {
			ret = phy_power_off(host->mphy);
			if (ret) {
				err = ufs_mtk_setup_ref_clk(hba, true);
				if (err)
					dev_err(hba->dev, "refclk restore failed: %d\n", err);
				goto restore_boost;
			}
			host->phy_clk_on = false;
		}
		ufs_mtk_pm_qos(hba, false);
	} else if (on && status == POST_CHANGE) {
		/* Separate PHY votes mirror the vendor power/clock phases. */
		if (!host->phy_clk_on) {
			ret = phy_power_on(host->mphy);
			if (ret)
				return ret;
			host->phy_clk_on = true;
			phy_acquired = true;
		}
		ref_acquired = !host->ref_clk_enabled;
		ret = ufs_mtk_setup_ref_clk(hba, true);
		if (ret)
			goto release_phy;
		ret = ufs_mtk_boost_crypt(hba, true);
		if (ret) {
			if (ref_acquired) {
				err = ufs_mtk_setup_ref_clk(hba, false);
				if (err)
					dev_err(hba->dev, "refclk unwind failed: %d\n", err);
			}
			goto release_phy;
		}
		ufs_mtk_pm_qos(hba, true);
	}
	return 0;

restore_boost:
	err = ufs_mtk_boost_crypt(hba, true);
	if (err)
		dev_err(hba->dev, "crypto boost restore failed: %d\n", err);
	return ret;
release_phy:
	if (phy_acquired) {
		err = phy_power_off(host->mphy);
		if (!err)
			host->phy_clk_on = false;
		else
			dev_err(hba->dev, "PHY clock unwind failed: %d\n", err);
	}
	return ret;
}

static void ufs_mtk_exit(struct ufs_hba *hba)
{
	struct ufs_mtk_host *host = ufshcd_get_variant(hba);
	int ret;

	if (!host)
		return;
	if (host->pm_qos_init) {
		cpu_latency_qos_remove_request(&host->pm_qos_req);
		host->pm_qos_init = false;
	}
	ret = ufs_mtk_boost_crypt(hba, false);
	if (ret)
		dev_err(hba->dev, "crypto boost release failed: %d\n", ret);
	ret = ufs_mtk_setup_ref_clk(hba, false);
	if (ret)
		dev_err(hba->dev, "refclk disable failed: %d\n", ret);
	if (host->phy_clk_on) {
		ret = phy_power_off(host->mphy);
		if (ret)
			dev_err(hba->dev, "PHY clock release failed: %d\n", ret);
		else
			host->phy_clk_on = false;
	}
	ret = ufs_mtk_mphy_power_on(hba, false);
	if (ret)
		dev_err(hba->dev, "PHY power release failed: %d\n", ret);
	ufshcd_set_variant(hba, NULL);
}

static void ufs_mtk_get_controller_version(struct ufs_hba *hba)
{
	struct ufs_mtk_host *host = ufshcd_get_variant(hba);
	int ret, ver = 0;

	if (host->hw_ver.major)
		return;

	/* Set default (minimum) version anyway */
	host->hw_ver.major = 2;

	ret = ufshcd_dme_get(hba, UIC_ARG_MIB(PA_LOCALVERINFO), &ver);
	if (!ret) {
		if (ver >= UFS_UNIPRO_VER_1_8)
			host->hw_ver.major = 3;
	}
}

static u32 ufs_mtk_get_ufs_hci_version(struct ufs_hba *hba)
{
	return hba->ufs_version;
}

/* Core enables standard vcc-supply before variant init.  Never replace it. */
static int ufs_mtk_enable_vcc(struct ufs_hba *hba, const char *name)
{
	struct ufs_vreg *vcc;
	struct device *dev = hba->dev;
	int ret, err;

	ret = ufshcd_populate_vreg(dev, name, &vcc, false);
	if (ret)
		return ret;
	if (!vcc)
		return -ENODEV;
	ret = ufshcd_get_vreg(dev, vcc);
	if (ret)
		return ret;
	ret = regulator_set_load(vcc->reg, vcc->max_uA);
	if (ret)
		return ret;
	ret = regulator_enable(vcc->reg);
	if (ret) {
		err = regulator_set_load(vcc->reg, 0);
		if (err)
			dev_err(dev, "VCC load unwind failed: %d\n", err);
		return ret;
	}
	/* One enable reference; subsequent PM/exit belongs to generic core. */
	vcc->enabled = true;
	hba->vreg_info.vcc = vcc;
	return 0;
}

static void ufs_mtk_ctrl_dev_pwr(struct ufs_hba *hba, bool vcc_on, bool is_init)
{
	struct arm_smccc_res res;
	u64 ufs_version;

	/* prevent entering lpm when device is still active */
	if (!vcc_on && ufshcd_is_ufs_dev_active(hba))
		return;

	/* Transfer the ufs version to tf-a */
	ufs_version = (u64)hba->dev_info.wspecversion;

	/*
	 * If VCC kept always-on, we do not use smc call to avoid
	 * non-essential time consumption.
	 *
	 * We don't need to control VS buck (the upper layer of VCCQ/VCCQ2)
	 * to enter LPM, because UFS device may be active when VCC
	 * is always-on. We also introduce UFS_MTK_CAP_FORCE_VSx_LPM to
	 * allow overriding such protection to save power.
	 */
	if (ufs_mtk_is_force_vsx_lpm(hba) || !ufs_mtk_is_broken_vcc(hba) || is_init)
		ufs_mtk_device_pwr_ctrl(vcc_on, ufs_version, res);
}

/**
 * ufs_mtk_init - find other essential mmio bases
 * @hba: host controller instance
 *
 * Binds PHY with controller and powers up PHY enabling clocks
 * and regulators.
 *
 * Returns -EPROBE_DEFER if binding fails, returns negative error
 * on phy power up failure and returns zero on success.
 */
static int ufs_mtk_init(struct ufs_hba *hba)
{
	struct device *dev = hba->dev;
	struct ufs_mtk_host *host;
	int ret;

	host = devm_kzalloc(dev, sizeof(*host), GFP_KERNEL);
	if (!host)
		return -ENOMEM;
	host->hba = hba;
	ufshcd_set_variant(hba, host);

	ret = ufs_mtk_init_host_caps(hba);
	if (ret)
		goto clear_variant;
	ret = ufs_mtk_bind_mphy(hba);
	if (ret)
		goto clear_variant;
	ret = ufs_mtk_init_reset(hba);
	if (ret)
		goto clear_variant;

	hba->caps |= UFSHCD_CAP_RPM_AUTOSUSPEND | UFSHCD_CAP_CLK_GATING |
		     UFSHCD_CAP_CRYPTO | UFSHCD_CAP_WB_EN;
	hba->quirks |= UFSHCI_QUIRK_SKIP_MANUAL_WB_FLUSH_CTRL;
	/* Match the MediaTek host's SDB capability fixup on non-MCQ boards. */
	if (of_property_read_bool(dev->of_node, "mediatek,ufs-disable-mcq"))
		hba->quirks |= UFSHCD_QUIRK_BROKEN_LSDBS_CAP;
	hba->vps->wb_flush_threshold = UFS_WB_BUF_REMAIN_PERCENT(80);
	if (host->caps & UFS_MTK_CAP_DISABLE_AH8)
		hba->caps |= UFSHCD_CAP_HIBERN8_WITH_CLK_GATING;

	ufs_mtk_setup_ref_clk_wait_us(hba, 30, 30);
	ret = ufs_mtk_mphy_power_on(hba, true);
	if (ret)
		goto clear_variant;
	ret = ufs_mtk_setup_clocks(hba, true, POST_CHANGE);
	if (ret)
		goto power_off;
	ret = ufs_mtk_init_vcc(hba);
	if (ret)
		goto power_off;

	cpu_latency_qos_add_request(&host->pm_qos_req, 0);
	host->pm_qos_init = true;
	return 0;

power_off:
	ufs_mtk_exit(hba);
	return ret;
clear_variant:
	ufshcd_set_variant(hba, NULL);
	return ret;
}

static int ufs_mtk_negotiate_pwr_mode(struct ufs_hba *hba,
				      const struct ufs_pa_layer_attr *dev_max_params,
				      struct ufs_pa_layer_attr *final_params)
{
	struct ufs_host_params host_params;

	ufshcd_init_host_params(&host_params);
	host_params.tx_lanes = UFS_MTK_LIMIT_NUM_LANES_TX;
	host_params.rx_lanes = UFS_MTK_LIMIT_NUM_LANES_RX;
	host_params.hs_rx_gear = UFS_MTK_LIMIT_HSGEAR_RX;
	host_params.hs_tx_gear = UFS_MTK_LIMIT_HSGEAR_TX;
	host_params.pwm_rx_gear = UFS_MTK_LIMIT_PWMGEAR_RX;
	host_params.pwm_tx_gear = UFS_MTK_LIMIT_PWMGEAR_TX;
	host_params.rx_pwr_pwm = UFS_MTK_LIMIT_RX_PWR_PWM;
	host_params.tx_pwr_pwm = UFS_MTK_LIMIT_TX_PWR_PWM;
	host_params.rx_pwr_hs = UFS_MTK_LIMIT_RX_PWR_HS;
	host_params.tx_pwr_hs = UFS_MTK_LIMIT_TX_PWR_HS;
	host_params.hs_rate = UFS_MTK_LIMIT_HS_RATE;
	host_params.desired_working_mode = UFS_MTK_LIMIT_DESIRED_MODE;

	/* Keep board RX-lane restrictions out of generic quirk bits. */
	if (hba->dev_info.wmanufacturerid == UFS_VENDOR_WDC &&
	    STR_PRFX_EQUAL("SDINDDK4-64G", hba->dev_info.model) &&
	    of_property_read_bool(hba->dev->of_node, "ufs_limit_num_lanes_rx_1"))
		host_params.rx_lanes = 1;

	if (dev_max_params->pwr_rx == SLOW_MODE ||
	    dev_max_params->pwr_tx == SLOW_MODE)
		host_params.desired_working_mode = UFS_PWM_MODE;

	return ufshcd_negotiate_pwr_params(&host_params, dev_max_params,
					   final_params);
}

static int ufs_mtk_pre_pwr_change(struct ufs_hba *hba,
				  struct ufs_pa_layer_attr *final_params)
{
	struct ufs_mtk_host *host = ufshcd_get_variant(hba);
	u32 adapt_val;

	if (!final_params || host->hw_ver.major < 3)
		return 0;

	adapt_val = final_params->gear_tx == UFS_HS_G4 ?
		    PA_INITIAL_ADAPT : PA_NO_ADAPT;
	return ufshcd_dme_set(hba, UIC_ARG_MIB(PA_TXHSADAPTTYPE), adapt_val);
}

static int ufs_mtk_pwr_change_notify(struct ufs_hba *hba,
				     enum ufs_notify_change_status status,
				     struct ufs_pa_layer_attr *final_params)
{
	if (status != PRE_CHANGE)
		return 0;

	return ufs_mtk_pre_pwr_change(hba, final_params);
}

static int ufs_mtk_unipro_set_lpm(struct ufs_hba *hba, bool lpm)
{
	int ret;
	struct ufs_mtk_host *host = ufshcd_get_variant(hba);

	ret = ufshcd_dme_set(hba,
			     UIC_ARG_MIB_SEL(VS_UNIPROPOWERDOWNCONTROL, 0),
			     lpm ? 1 : 0);
	if (!ret || !lpm) {
		/*
		 * Forcibly set as non-LPM mode if UIC commands is failed
		 * to use default hba_enable_delay_us value for re-enabling
		 * the host.
		 */
		host->unipro_lpm = lpm;
	}

	return ret;
}

static int ufs_mtk_pre_link(struct ufs_hba *hba)
{
	int ret;
	u32 tmp;

	ufs_mtk_get_controller_version(hba);

	ret = ufs_mtk_unipro_set_lpm(hba, false);
	if (ret)
		return ret;

	/*
	 * Setting PA_Local_TX_LCC_Enable to 0 before link startup
	 * to make sure that both host and device TX LCC are disabled
	 * once link startup is completed.
	 */
	ret = ufshcd_disable_host_tx_lcc(hba);
	if (ret)
		return ret;

	/* disable deep stall */
	ret = ufshcd_dme_get(hba, UIC_ARG_MIB(VS_SAVEPOWERCONTROL), &tmp);
	if (ret)
		return ret;

	tmp &= ~(1 << 6);

	ret = ufshcd_dme_set(hba, UIC_ARG_MIB(VS_SAVEPOWERCONTROL), tmp);

	return ret;
}

static void ufs_mtk_setup_clk_gating(struct ufs_hba *hba)
{
	u32 ah_ms;

	if (!ufshcd_is_clkgating_allowed(hba))
		return;

	if (ufshcd_is_auto_hibern8_supported(hba) && hba->ahit)
		ah_ms = FIELD_GET(UFSHCI_AHIBERN8_TIMER_MASK, hba->ahit);
	else
		ah_ms = 10;

	ufshcd_clkgate_delay_set(hba->dev, ah_ms + 5);
}

static int ufs_mtk_post_link(struct ufs_hba *hba)
{
	struct ufs_mtk_host *host = ufshcd_get_variant(hba);
	int ret;

	ret = ufs_mtk_cfg_unipro_cg(hba, true);
	if (ret)
		return ret;
	if (ufshcd_is_auto_hibern8_supported(hba)) {
		mutex_lock(&hba->ahit_mutex);
		/* Do not overwrite a later sysfs setting during error recovery. */
		if (!host->ahit_initialized) {
			WRITE_ONCE(hba->ahit,
				   FIELD_PREP(UFSHCI_AHIBERN8_TIMER_MASK, 5) |
				   FIELD_PREP(UFSHCI_AHIBERN8_SCALE_MASK, 3));
			host->ahit_initialized = true;
		}
		mutex_unlock(&hba->ahit_mutex);
	}
	ufs_mtk_setup_clk_gating(hba);
	device_enable_async_suspend(hba->dev);
	return 0;
}

static int ufs_mtk_link_startup_notify(struct ufs_hba *hba,
				       enum ufs_notify_change_status stage)
{
	int ret = 0;

	switch (stage) {
	case PRE_CHANGE:
		ret = ufs_mtk_pre_link(hba);
		break;
	case POST_CHANGE:
		ret = ufs_mtk_post_link(hba);
		break;
	default:
		ret = -EINVAL;
		break;
	}

	return ret;
}

static int ufs_mtk_device_reset(struct ufs_hba *hba)
{
	struct arm_smccc_res res;

	/* disable hba before device reset */
	ufshcd_hba_stop(hba);

	ufs_mtk_device_reset_ctrl(0, res);

	/*
	 * The reset signal is active low. UFS devices shall detect
	 * more than or equal to 1us of positive or negative RST_n
	 * pulse width.
	 *
	 * To be on safe side, keep the reset low for at least 10us.
	 */
	usleep_range(10, 15);

	ufs_mtk_device_reset_ctrl(1, res);

	/* Some devices may need time to respond to rst_n */
	usleep_range(10000, 15000);

	dev_info(hba->dev, "device reset done\n");

	return 0;
}

static int ufs_mtk_link_set_hpm(struct ufs_hba *hba)
{
	int err;
	u32 val;

	err = ufshcd_hba_enable(hba);
	if (err)
		return err;

	err = ufs_mtk_unipro_set_lpm(hba, false);
	if (err) {
		ufs_mtk_dbg_sel(hba);
		val = ufshcd_readl(hba, REG_UFS_PROBE);
		ufshcd_update_evt_hist(hba, UFS_EVT_RESUME_ERR, (u32)val);
		val = ufshcd_readl(hba, REG_INTERRUPT_STATUS);
		ufshcd_update_evt_hist(hba, UFS_EVT_RESUME_ERR, (u32)val);
		return err;
	}

	err = ufshcd_uic_hibern8_exit(hba);
	if (!err)
		ufshcd_set_link_active(hba);
	else
		return err;

	err = ufshcd_make_hba_operational(hba);
	if (err)
		return err;

	return 0;
}

static int ufs_mtk_link_set_lpm(struct ufs_hba *hba)
{
	int err;

	/* not wait unipro resetCnf */
	ufshcd_writel(hba,
		(ufshcd_readl(hba, REG_UFS_XOUFS_CTRL) & ~0x100),
		REG_UFS_XOUFS_CTRL);

	err = ufs_mtk_unipro_set_lpm(hba, true);
	if (err) {
		/* Resume UniPro state for following error recovery */
		ufs_mtk_unipro_set_lpm(hba, false);
		return err;
	}

	return 0;
}

static int ufs_mtk_vreg_set_lpm(struct ufs_hba *hba, bool lpm)
{
	if (!hba->vreg_info.vccq2 || !hba->vreg_info.vcc)
		return 0;
	if (lpm && ufshcd_is_ufs_dev_active(hba))
		return 0;
	if (lpm && !hba->vreg_info.vcc->enabled)
		return regulator_set_mode(hba->vreg_info.vccq2->reg,
					  REGULATOR_MODE_IDLE);
	if (!lpm)
		return regulator_set_mode(hba->vreg_info.vccq2->reg,
					  REGULATOR_MODE_NORMAL);
	return 0;
}

static int ufs_mtk_suspend(struct ufs_hba *hba, enum ufs_pm_op pm_op,
			   enum ufs_notify_change_status status)
{
	int err;
	struct arm_smccc_res res;

	(void)pm_op;
	if (status != POST_CHANGE)
		return 0;

	if (ufshcd_is_link_hibern8(hba)) {
		err = ufs_mtk_link_set_lpm(hba);
		if (err)
			goto fail;
	}

	if (!ufshcd_is_link_active(hba)) {
		err = ufs_mtk_vreg_set_lpm(hba, true);
		if (err)
			goto fail;
		err = ufs_mtk_mphy_power_on(hba, false);
		if (err)
			goto fail;
	}

	if (ufshcd_is_link_off(hba))
		ufs_mtk_device_reset_ctrl(0, res);

	ufs_mtk_host_pwr_ctrl(false, res);

	ufs_mtk_ctrl_dev_pwr(hba, false, false);

	return 0;
fail:
	if (ufs_mtk_vreg_set_lpm(hba, false))
		dev_err(hba->dev, "regulator HPM restore failed\n");
	/*
	 * Set link as off state enforcedly to trigger
	 * ufshcd_host_reset_and_restore() in ufshcd_suspend()
	 * for completed host reset.
	 */
	ufshcd_set_link_off(hba);
	return -EAGAIN;
}

static int ufs_mtk_resume(struct ufs_hba *hba, enum ufs_pm_op pm_op)
{
	struct arm_smccc_res res;
	int ret;

	ufs_mtk_host_pwr_ctrl(true, res);
	ufs_mtk_ctrl_dev_pwr(hba, true, false);
	ret = ufs_mtk_mphy_power_on(hba, true);
	if (ret)
		return ret;
	ret = ufs_mtk_vreg_set_lpm(hba, false);
	if (ret)
		return ret;
	if (ufshcd_is_link_hibern8(hba)) {
		ret = ufs_mtk_link_set_hpm(hba);
		if (ret)
			return ufshcd_link_recovery(hba);
	}
	return 0;
}

static void ufs_mtk_dbg_register_dump(struct ufs_hba *hba)
{
	ufshcd_dump_regs(hba, REG_UFS_REFCLK_CTRL, 0x4, "Ref-Clk Ctrl ");

	ufshcd_dump_regs(hba, REG_UFS_EXTREG, 0x4, "Ext Reg ");

	ufshcd_dump_regs(hba, REG_UFS_MPHYCTRL,
			 REG_UFS_REJECT_MON - REG_UFS_MPHYCTRL + 4,
			 "MPHY Ctrl ");

	/* Direct debugging information to REG_MTK_PROBE */
	ufs_mtk_dbg_sel(hba);
	ufshcd_dump_regs(hba, REG_UFS_PROBE, 0x4, "Debug Probe ");
}

static int ufs_mtk_init_vcc(struct ufs_hba *hba)
{
	struct device_node *np = hba->dev->of_node;
	struct arm_smccc_res res;
	const char *name;

	if (hba->vreg_info.vcc)
		return 0;
	if (!of_property_present(np, "vcc-opt1-supply") &&
	    !of_property_present(np, "vcc-opt2-supply"))
		return 0;

	ufs_mtk_get_vcc_info(res);
	if (res.a0)
		return dev_err_probe(hba->dev, -EIO, "VCC selection SMC failed\n");
	if (res.a1 == VCC_1)
		name = "vcc-opt1";
	else if (res.a1 == VCC_2)
		name = "vcc-opt2";
	else
		return dev_err_probe(hba->dev, -EINVAL, "invalid VCC selection\n");
	return ufs_mtk_enable_vcc(hba, name);
}

static int ufs_mtk_fix_regulators(struct ufs_hba *hba)
{
	struct ufs_vreg_info *info = &hba->vreg_info;
	struct ufs_vreg **unused, *used;
	int ret;

	if (hba->dev_info.wspecversion >= 0x0300) {
		unused = &info->vccq2;
		used = info->vccq;
	} else {
		unused = &info->vccq;
		used = info->vccq2;
	}
	if (*unused && !(*unused)->always_on) {
		if ((*unused)->enabled) {
			ret = regulator_disable((*unused)->reg);
			if (ret)
				return ret;
			(*unused)->enabled = false;
		}
		/* Keep the devm allocation; detach only after successful disable. */
		*unused = NULL;
	}
	if (used)
		used->always_on = true;
	return 0;
}

static int ufs_mtk_fixup_vcc_regulator(struct ufs_hba *hba)
{
	char name[16], prop[32];
	u16 version = (hba->dev_info.wspecversion & 0xf00) >> 8;

	if (hba->vreg_info.vcc)
		return 0;
	snprintf(name, sizeof(name), "vcc_ufs%u", version);
	snprintf(prop, sizeof(prop), "%s-supply", name);
	/* No declared supply means firmware/board-managed VCC, as in core. */
	if (!of_property_present(hba->dev->of_node, prop))
		return 0;
	return ufs_mtk_enable_vcc(hba, name);
}

static int ufs_mtk_apply_dev_quirks(struct ufs_hba *hba)
{
	struct ufs_dev_info *dev_info = &hba->dev_info;
	u16 mid = dev_info->wmanufacturerid;
	int ret;

	ret = ufs_mtk_fixup_vcc_regulator(hba);
	if (ret)
		return ret;
	if (ufs_mtk_is_broken_vcc(hba) && hba->vreg_info.vcc)
		hba->vreg_info.vcc->always_on = true;

	if (mid == UFS_VENDOR_SAMSUNG) {
		ret = ufshcd_dme_set(hba, UIC_ARG_MIB(PA_TACTIVATE), 6);
		if (ret)
			return ret;
		ret = ufshcd_dme_set(hba, UIC_ARG_MIB(PA_HIBERN8TIME), 10);
		if (ret)
			return ret;
	}

	/*
	 * Decide waiting time before gating reference clock and
	 * after ungating reference clock according to vendors'
	 * requirements. Default 30, 30.
	 */
	if (mid == UFS_VENDOR_SAMSUNG)
		ufs_mtk_setup_ref_clk_wait_us(hba, 1, 32);
	else if (mid == UFS_VENDOR_SKHYNIX)
		ufs_mtk_setup_ref_clk_wait_us(hba, 30, 30);
	else if (mid == UFS_VENDOR_TOSHIBA)
		ufs_mtk_setup_ref_clk_wait_us(hba, 100, 32);
	else
		ufs_mtk_setup_ref_clk_wait_us(hba, 30, 30);

	return ufs_mtk_fix_regulators(hba);
}

static void ufs_mtk_fixup_dev_quirks(struct ufs_hba *hba)
{
	struct ufs_dev_info *dev_info = &hba->dev_info;
	struct ufs_mtk_host *host = ufshcd_get_variant(hba);

	ufshcd_fixup_dev_quirks(hba, ufs_mtk_dev_fixups);

	if (dev_info->wmanufacturerid == UFS_VENDOR_MICRON)
		host->caps |= UFS_MTK_CAP_BROKEN_VCC;

	if (STR_PRFX_EQUAL("H9HQ15AFAMBDAR", dev_info->model))
		host->caps |= UFS_MTK_CAP_BROKEN_VCC | UFS_MTK_CAP_FORCE_VSx_LPM;

	/* Current core delays only after VCC is actually powered off. */
	if (host->caps & UFS_MTK_CAP_DEALY_AFTER_VCC_OFF)
		hba->vcc_off_delay_us = 5000;

	if (ufs_mtk_is_broken_vcc(hba) && hba->vreg_info.vcc) {
		hba->vreg_info.vcc->always_on = true;
		hba->dev_quirks &= ~UFS_DEVICE_QUIRK_DELAY_BEFORE_LPM;
	}

}

static void ufs_mtk_event_notify(struct ufs_hba *hba,
				 enum ufs_event_type evt, void *data)
{
	unsigned int val = *(u32 *)data;

	trace_ufs_mtk_xiaomi_event(evt, val);

}

static void ufs_mtk_auto_hibern8_disable(struct ufs_hba *hba)
{
	struct ufs_mtk_host *host = ufshcd_get_variant(hba);
	int ret;

	mutex_lock(&hba->ahit_mutex);
	if (!host->ahit_forced_off) {
		hba->ahit_disable_depth++;
		host->ahit_forced_off = true;
	}
	ufshcd_writel(hba, 0, REG_AUTO_HIBERNATE_IDLE_TIMER);
	mutex_unlock(&hba->ahit_mutex);
	ufs_mtk_wait_idle_state(hba, 5);
	ret = ufs_mtk_wait_link_state(hba, VS_LINK_UP, 100);
	if (ret)
		dev_warn(hba->dev, "exit h8 state failed: %d\n", ret);
}

static void ufs_mtk_auto_hibern8_enable(struct ufs_hba *hba)
{
	struct ufs_mtk_host *host = ufshcd_get_variant(hba);

	mutex_lock(&hba->ahit_mutex);
	if (host->ahit_forced_off) {
		host->ahit_forced_off = false;
		if (hba->ahit_disable_depth && !--hba->ahit_disable_depth)
			ufshcd_writel(hba, hba->ahit, REG_AUTO_HIBERNATE_IDLE_TIMER);
	}
	mutex_unlock(&hba->ahit_mutex);
}

static void ufs_mtk_hibern8_notify(struct ufs_hba *hba, enum uic_cmd_dme cmd,
				    enum ufs_notify_change_status status)
{
	if (!ufshcd_is_auto_hibern8_supported(hba))
		return;

	if (status == PRE_CHANGE && cmd == UIC_CMD_DME_HIBER_ENTER)
		ufs_mtk_auto_hibern8_disable(hba);
	else if (status == POST_CHANGE && cmd == UIC_CMD_DME_HIBER_ENTER)
		ufs_mtk_auto_hibern8_enable(hba);

	if (status == POST_CHANGE && cmd == UIC_CMD_DME_HIBER_ENTER &&
		hba->dev_info.wmanufacturerid == UFS_VENDOR_MICRON)
		usleep_range(5000, 5100);
}

/*
 * struct ufs_hba_mtk_vops - UFS MTK specific variant operations
 *
 * The variant operations configure the necessary controller and PHY
 * handshake during initialization.
 */
static const struct ufs_hba_variant_ops ufs_hba_mtk_vops = {
	.name                = "mediatek-xiaomi.ufshci",
	.init                = ufs_mtk_init,
	.exit                = ufs_mtk_exit,
	.get_ufs_hci_version = ufs_mtk_get_ufs_hci_version,
	.setup_clocks        = ufs_mtk_setup_clocks,
	.hce_enable_notify   = ufs_mtk_hce_enable_notify,
	.link_startup_notify = ufs_mtk_link_startup_notify,
	.negotiate_pwr_mode  = ufs_mtk_negotiate_pwr_mode,
	.pwr_change_notify   = ufs_mtk_pwr_change_notify,
	.hibern8_notify      = ufs_mtk_hibern8_notify,
	.apply_dev_quirks    = ufs_mtk_apply_dev_quirks,
	.fixup_dev_quirks    = ufs_mtk_fixup_dev_quirks,
	.suspend             = ufs_mtk_suspend,
	.resume              = ufs_mtk_resume,
	.dbg_register_dump   = ufs_mtk_dbg_register_dump,
	.device_reset        = ufs_mtk_device_reset,
	.event_notify        = ufs_mtk_event_notify,
};

/**
 * ufs_mtk_probe - probe routine of the driver
 * @pdev: pointer to Platform device handle
 *
 * Return zero for success and non-zero for failure
 */
static int ufs_mtk_probe(struct platform_device *pdev)
{
	int ret;

	/* Reset and PHY providers defer through their normal consumer APIs. */
	ret = ufshcd_pltfrm_init(pdev, &ufs_hba_mtk_vops);
	if (ret)
		return ret;
	ufs_mtk_ctrl_dev_pwr(platform_get_drvdata(pdev), true, true);
	return 0;
}

/**
 * ufs_mtk_remove - set driver_data of the device to NULL
 * @pdev: pointer to platform device handle
 */
static void ufs_mtk_remove(struct platform_device *pdev)
{
	ufshcd_pltfrm_remove(pdev);
}

static const struct dev_pm_ops ufs_mtk_pm_ops = {
	SYSTEM_SLEEP_PM_OPS(ufshcd_system_suspend, ufshcd_system_resume)
	RUNTIME_PM_OPS(ufshcd_runtime_suspend, ufshcd_runtime_resume, NULL)
	.prepare = ufshcd_suspend_prepare,
	.complete = ufshcd_resume_complete,
};

static struct platform_driver ufs_mtk_pltform = {
	.probe      = ufs_mtk_probe,
	.remove     = ufs_mtk_remove,
	.driver = {
		.name   = "ufshcd-mtk-xiaomi",
		.pm     = &ufs_mtk_pm_ops,
		.of_match_table = ufs_mtk_of_match,
	},
};

MODULE_AUTHOR("Stanley Chu <stanley.chu@mediatek.com>");
MODULE_AUTHOR("Peter Wang <peter.wang@mediatek.com>");
MODULE_DESCRIPTION("Xiaomi baseline MediaTek UFS host (current UFS core)");
MODULE_LICENSE("GPL v2");

module_platform_driver(ufs_mtk_pltform);
