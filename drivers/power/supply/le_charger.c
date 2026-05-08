/* Copyright © 2020, The Lenovo. All rights reserved.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 and
 * only version 2 as published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 */

#include <linux/debugfs.h>
#include <linux/d42a_stage.h>
#include <linux/device.h>
#include <linux/module.h>
#include <linux/interrupt.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/of.h>
#include <linux/gpio.h>
#include <linux/of_gpio.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/of_regulator.h>
#include <linux/extcon.h>
#include <linux/usb/tcpm.h>
#include <linux/iio/consumer.h>

#include <linux/power/le_charger.h>

enum {
	LE_CHG_SWITCH_NONE,
	LE_CHG_SWITCH_USB,
	LE_CHG_SWITCH_POGO,
};

static const unsigned int le_charger_extcon_cable[] = {
	EXTCON_USB,
	EXTCON_USB_HOST,
	EXTCON_NONE,
};
struct le_charger {
	struct device *dev;

	/* usb ovp protect */
	int gpio_usb_ovp_int;
	int gpio_usb_ovp_en;
	int gpio_usb_ovp_sel;

	/* charger switch */
	int gpio_usb_en;
	int gpio_usb_int;
	int gpio_pogo_en;
	int gpio_pogo_int;
	int gpio_otg_en;

	/* protect */
	int gpio_typec_protect;
	int gpio_pogo_protect;

	struct pinctrl *pctrl;
	struct pinctrl_state *ps_default;

	int usb_in;
	int pogo_in;
	int otg_in;

	int typec_hot;
	int pogo_hot;

	int typec_state;
	int pd_active;
	int sink_mv;
	int sink_ma;
	int pd_target_mv;
	int pd_target_ua;
	int pd_target_active;
	int pd_recover_stage;
	bool pd_transition_pending;

	struct regulator *vbus_reg;
	struct extcon_dev	*extcon;
	struct tcpc_device *tcpc_dev;
	struct notifier_block		nb;
	bool tcpc_notifier_registered;

	struct power_supply *batt_psy;
	struct power_supply *usb_psy;
	struct power_supply *main_psy;

	struct delayed_work	monitor_work;
	struct delayed_work	pd_ramp_work;
	struct delayed_work	pd_recover_work;
	struct iio_channel *typec_temp_channel;
	struct iio_channel *pogo_temp_channel;
};

static struct le_charger *the_lechg;
static bool le_charger_pending_device_mode_valid;
static bool le_charger_pending_device_mode;
static bool le_charger_irq_wake_forced_off = true;

ATOMIC_NOTIFIER_HEAD(le_chg_notifier);
//EXPORT_SYMBOL_GPL(le_chg_notifier);

#define MONITOR_DELAY_MS 10000

static int le_charger_switch_update(struct le_charger *lechg);
static int le_charger_otg_en_set(struct le_charger *lechg, int enable);
static int le_charger_update_real_type(struct le_charger *lechg);
static int le_charger_update_pd_active(struct le_charger *lechg, int active);

int le_charger_reg_notifier(struct notifier_block *nb)
{
	return atomic_notifier_chain_register(&le_chg_notifier, nb);
}
EXPORT_SYMBOL_GPL(le_charger_reg_notifier);

void le_charger_unreg_notifier(struct notifier_block *nb)
{
	atomic_notifier_chain_unregister(&le_chg_notifier, nb);
}
EXPORT_SYMBOL_GPL(le_charger_unreg_notifier);

static uint32_t otg_en;
static int otg_en_set(const char *val, const struct kernel_param *kp)
{
	struct le_charger *lechg = the_lechg;
	unsigned long value = 0;
	int rc = 0;

	if (!lechg) {
		pr_err("lechg not initilized!\n");
		return 0;
	}

	rc = kstrtoul(val, 10, &value);
	if (rc) {
		pr_err("%s: invalid value\n", __func__);
		return -EINVAL;
	}

	pr_info("set otg_en to %s\n", value ? "enable":"disable");

	le_charger_otg_en_set(lechg, value);

	return rc;
}

static int otg_en_get(char *buffer, const struct kernel_param *kp)
{
	struct le_charger *lechg = the_lechg;
	unsigned long value = 0;

	if (!lechg) {
		pr_err("lechg not initilized!\n");
		return 0;
	}

	value = gpio_get_value(lechg->gpio_otg_en);

	return sprintf(buffer, "%d\n", value);
}
module_param_call(otg_en, otg_en_set, otg_en_get, &otg_en, 0644);

static uint32_t pogo_en;
static int pogo_en_set(const char *val, const struct kernel_param *kp)
{
	struct le_charger *lechg = the_lechg;
	unsigned long value = 0;
	int rc = 0;

	if (!lechg) {
		pr_err("lechg not initilized!\n");
		return 0;
	}

	rc = kstrtoul(val, 10, &value);
	if (rc) {
		pr_err("%s: invalid value\n", __func__);
		return -EINVAL;
	}

	pr_info("set pogo_en to %s\n", value ? "enable":"disable");

	le_charger_pogo_en_set(value);

	return rc;
}

static int pogo_en_get(char *buffer, const struct kernel_param *kp)
{
	struct le_charger *lechg = the_lechg;
	unsigned long value = 0;

	if (!lechg) {
		pr_err("lechg not initilized!\n");
		return 0;
	}

	value = gpio_get_value(lechg->gpio_pogo_en);

	return sprintf(buffer, "%d\n", value);
}
module_param_call(pogo_en, pogo_en_set, pogo_en_get, &pogo_en, 0644);

/*
 * value: 1 disable vbus out to in
 *        0 enable vbus out to in
 */
static int le_charger_otg_en_set(struct le_charger *lechg, int enable)
{
	pr_info("%s: set otg_en to %s\n", __func__, enable?"enable":"disable");
	if (enable) {
		gpio_direction_output(lechg->gpio_otg_en, 1);
	} else {
		gpio_direction_output(lechg->gpio_otg_en, 0);
	}

	return 0;
}

int le_charger_pogo_en_set(int enable)
{
	struct le_charger *lechg = the_lechg;

	if (!lechg) {
		pr_err("lechg not initilized!\n");
		return 0;
	}

	pr_info("%s: pogo_en %d\n", __func__, enable);

	/* pogo_en gpio, 0 is enable */
	if (enable)
		gpio_direction_output(lechg->gpio_pogo_en, 0);
	else
		gpio_direction_output(lechg->gpio_pogo_en, 1);

	return 0;
}
EXPORT_SYMBOL_GPL(le_charger_pogo_en_set);

int le_charger_is_pogo_charging(void)
{
	struct le_charger *lechg = the_lechg;
	int pogo_enabled = 0;

	if (!lechg) {
		pr_err("lechg not initilized!\n");
		return 0;
	}

	/* pogo en gpio, 0 is enable, 1 is disable */
	pogo_enabled = !gpio_get_value(lechg->gpio_pogo_en);
	if (lechg->pogo_in && pogo_enabled) {
		pr_debug("%s: pogo charging was enabled\n", __func__);
		return 1;
	}

	return 0;
}

int le_charger_get_typec_cc_orientation(void)
{
	struct le_charger *lechg = the_lechg;

	if (!lechg) {
		pr_err("lechg not initilized!\n");
		return 0;
	}

	if (!lechg->usb_in)
		return 0;

	if (!lechg->tcpc_dev)
		return 0;

	return tcpm_inquire_cc_polarity(lechg->tcpc_dev) + 1;
}

int le_charger_get_typec_mode(void)
{
	struct le_charger *lechg = the_lechg;
	int power_role = 0;
	int mode = POWER_SUPPLY_TYPEC_NONE;
	uint8_t cc, cc1, cc2;

	if (!lechg) {
		pr_err("lechg not initilized!\n");
		return POWER_SUPPLY_TYPEC_NONE;
	}

	if (!lechg->tcpc_dev)
		return POWER_SUPPLY_TYPEC_NONE;

	power_role = tcpm_inquire_pd_power_role(lechg->tcpc_dev);

	if (lechg->usb_in) {
		tcpm_inquire_remote_cc(lechg->tcpc_dev, &cc1, &cc2, 0);
		pr_debug("%s: cc1 = %d, cc2 = %d\n", __func__, cc1, cc2);
	}

	if (lechg->otg_in && !lechg->usb_in) {
		mode = POWER_SUPPLY_TYPEC_SINK;
	} else if (lechg->typec_state == TYPEC_ATTACHED_CUSTOM_SRC ||
			lechg->typec_state == TYPEC_ATTACHED_DBGACC_SNK) {
		pr_debug("%s: attached non custom/dbgacc cable\n", __func__);
		mode = POWER_SUPPLY_TYPEC_SINK_DEBUG_ACCESSORY;
	} else if (lechg->usb_in && power_role == PD_ROLE_SINK) {
		/* check cc1 & cc2 */
		if (cc1 == TYPEC_CC_VOLT_OPEN ||
			cc2 == TYPEC_CC_VOLT_OPEN) {
			if (cc1 == TYPEC_CC_VOLT_OPEN)
				cc = cc2;
			else
				cc = cc1;

			switch (cc) {
			case TYPEC_CC_VOLT_SNK_DFT:
				mode = POWER_SUPPLY_TYPEC_SOURCE_DEFAULT;
				break;
			case TYPEC_CC_VOLT_SNK_1_5:
				mode = POWER_SUPPLY_TYPEC_SOURCE_MEDIUM;
				break;
			case TYPEC_CC_VOLT_SNK_3_0:
				mode = POWER_SUPPLY_TYPEC_SOURCE_HIGH;
				break;
			default:
				mode = POWER_SUPPLY_TYPEC_NON_COMPLIANT;
			}
		} else {
			mode = POWER_SUPPLY_TYPEC_SINK_DEBUG_ACCESSORY;
		}
	}

	pr_debug("%s: typec mode is %d\n", __func__, mode);

	return mode;
}

int le_charger_get_typec_power_role(void)
{
	return POWER_SUPPLY_TYPEC_PR_DUAL;
}

static bool le_charger_extcon_publish_enabled(struct le_charger *lechg)
{
	if (!lechg || !lechg->extcon)
		return false;

	if (IS_ENABLED(CONFIG_MACH_LENOVO_D42A)) {
		return true;
	}

	if (!lechg->vbus_reg) {
		return false;
	}

	return true;
}

static void le_charger_apply_device_mode(struct le_charger *lechg, bool enable)
{
	int ret;

	if (!le_charger_extcon_publish_enabled(lechg))
		return;

	ret = extcon_set_state_sync(lechg->extcon, EXTCON_USB, enable);
	d42a_diag_cache("lechg.apply en=%d ret=%d usb=%d pogo=%d typec=%d tcpc=%d",
			enable, ret, lechg->usb_in, lechg->pogo_in,
			lechg->typec_state, !!lechg->tcpc_dev);
}

void le_charger_notify_device_mode(bool enable)
{
	struct le_charger *lechg = the_lechg;

	if (!lechg) {
		le_charger_pending_device_mode_valid = true;
		le_charger_pending_device_mode = enable;
		d42a_diag_cache("lechg.defer en=%d why=no_lechg", enable);
		return;
	}

	pr_debug("%s: notify EXTCON_USB %d\n", __func__, enable);
	if (!lechg->extcon) {
		le_charger_pending_device_mode_valid = true;
		le_charger_pending_device_mode = enable;
		d42a_diag_cache("lechg.defer en=%d why=no_extcon", enable);
		return;
	}

	le_charger_apply_device_mode(lechg, enable);
}

int le_charger_force_vbus_voltage(int voltage_mv)
{
	int is_supported = 0;
	int ret = 0;
	int i = 0;
	struct tcpm_remote_power_cap cap;

	struct le_charger *lechg = the_lechg;

	if (!lechg) {
		pr_err("lechg not initilized!\n");
		return -EAGAIN;
	}

	if (!lechg->pd_active) {
		pr_err("%s: pd not active\n", __func__);
		return -EINVAL;
	}

	if (!voltage_mv) {
		/* recovery pd voltage */
		if (lechg->pd_active) {
			pr_debug("%s: recovery pd voltage\n", __func__);
			le_charger_update_pd_active(lechg, lechg->pd_active);
		}

		return 0;
	}

	ret = tcpm_get_remote_power_cap(lechg->tcpc_dev, &cap);
	if (ret != TCPM_SUCCESS) {
		pr_err("%s: failed to get the source cap\n", __func__);
		return -1;
	}
	for (i = 0; i < cap.nr; i++) {
		if (voltage_mv == cap.max_mv[i]) {
			pr_debug("%s: set voltage to %d\n",
							__func__, voltage_mv);

			ret = tcpm_set_pd_charging_policy(lechg->tcpc_dev,
				DPM_CHARGING_POLICY_MAX_POWER_LV, NULL);
			if (ret != TCPM_SUCCESS && ret != -TCPM_ALERT) {
				pr_err("%s: failed to set pd charging policy, ret = %d\n",
								__func__, ret);
				return -EPERM;
			}

			ret = tcpm_dpm_pd_request(lechg->tcpc_dev,
						cap.max_mv[i], cap.ma[i], NULL);
			if (ret != TCPM_SUCCESS && ret != -TCPM_ALERT) {
				pr_err("%s: failed to set the power cap 7v, ret = %d\n",
								__func__, ret);
				return -EPERM;
			}

			is_supported = 1;
			break;
		}
	}

	if (!is_supported) {
		pr_err("%s: unsupported voltage %d\n", __func__, voltage_mv);
		return -EINVAL;
	}

	return 0;
}

int le_charger_get_charger_health(void)
{
	struct le_charger *lechg = the_lechg;

	if (!lechg) {
		pr_err("lechg not initilized!\n");
		return POWER_SUPPLY_HEALTH_UNKNOWN;
	}

	if (lechg->typec_hot)
		return POWER_SUPPLY_HEALTH_TYPEC_HOT;
	else if (lechg->pogo_hot)
		return POWER_SUPPLY_HEALTH_POGO_HOT;

	return POWER_SUPPLY_HEALTH_GOOD;
}

static int le_charger_switch_update(struct le_charger *lechg)
{
	pr_info("%s: otg_in %d, usb_in %d, pogo_in %d\n",
		__func__, lechg->otg_in, lechg->usb_in, lechg->pogo_in);
	d42a_diag_cache("lechg.switch otg=%d usb=%d pogo=%d typec=%d pd=%d tcpc=%d",
			lechg->otg_in, lechg->usb_in, lechg->pogo_in,
			lechg->typec_state, lechg->pd_active, !!lechg->tcpc_dev);
	if (lechg->otg_in) {
		gpio_direction_output(lechg->gpio_pogo_en, 1);
		gpio_direction_output(lechg->gpio_usb_en, 0);
		le_charger_otg_en_set(lechg, true);
	} else {
		if (lechg->usb_in == 1 && lechg->pogo_in == 0) {
			// only usb insert
			gpio_direction_output(lechg->gpio_pogo_en, 1);
			gpio_direction_output(lechg->gpio_usb_en, 0);
		} else if (lechg->usb_in == 0 && lechg->pogo_in == 1) {
			// only pogo insert
			gpio_direction_output(lechg->gpio_usb_en, 1);
			gpio_direction_output(lechg->gpio_pogo_en, 0);
		} else if (lechg->usb_in == 1 && lechg->pogo_in == 1) {
			// usb priority
			gpio_direction_output(lechg->gpio_pogo_en, 1);
			gpio_direction_output(lechg->gpio_usb_en, 0);
		} else {
			gpio_direction_output(lechg->gpio_pogo_en, 1);
			gpio_direction_output(lechg->gpio_usb_en, 0);
			if (le_charger_extcon_publish_enabled(lechg)) {
				extcon_set_state_sync(lechg->extcon,
						EXTCON_USB, false);
				extcon_set_state_sync(lechg->extcon,
						EXTCON_USB_HOST, false);
			}
		}
		le_charger_otg_en_set(lechg, false);
	}

	if (lechg->usb_in || lechg->pogo_in) {
		pr_debug("%s: charger exist, monitor without suspend lockout\n", __func__);
		pm_relax(lechg->dev);

		if (!delayed_work_pending(&lechg->monitor_work))
			schedule_delayed_work(&lechg->monitor_work,
				msecs_to_jiffies(MONITOR_DELAY_MS));
	} else {
		pr_debug("%s: charger remove, relax\n", __func__);
		pm_relax(lechg->dev);
	}

	/* Handle no tcpc */
	if (!lechg->tcpc_dev && le_charger_extcon_publish_enabled(lechg)) {
		if (lechg->otg_in) {
			extcon_set_state_sync(lechg->extcon,
					EXTCON_USB_HOST, true);
		} else if (lechg->usb_in) {
			extcon_set_state_sync(lechg->extcon,
					EXTCON_USB, true);
		} else {
			extcon_set_state_sync(lechg->extcon,
					EXTCON_USB, false);
			extcon_set_state_sync(lechg->extcon,
					EXTCON_USB_HOST, false);
		}
	}

	/* update usb psy real type */
	le_charger_update_real_type(lechg);

	return 0;
}

static int le_charger_set_batt_prop(struct le_charger *lechg,
			enum power_supply_property psp, int value)
{
	union power_supply_propval val = {0, };

	if (!lechg->batt_psy) {
		lechg->batt_psy = power_supply_get_by_name("battery");
		if (!lechg->batt_psy) {
			pr_err("%s: failed to get battery psy\n", __func__);
			return -1;
		}
	}

	val.intval = value;
	return power_supply_set_property(lechg->batt_psy, psp, &val);
}

static int le_charger_get_batt_prop(struct le_charger *lechg,
			enum power_supply_property psp, int *value_p)
{
	union power_supply_propval val = {0, };
	int rc = 0;

	if (!lechg->batt_psy) {
		lechg->batt_psy = power_supply_get_by_name("battery");
		if (!lechg->batt_psy) {
			pr_err("%s: failed to get battery psy\n", __func__);
			return -1;
		}
	}

	rc = power_supply_get_property(lechg->batt_psy, psp, &val);
	if (!rc)
		*value_p = val.intval;
	return rc;
}

static int le_charger_get_main_prop(struct le_charger *lechg,
			enum power_supply_property psp, int *value_p)
{
	union power_supply_propval val = {0, };
	int rc = 0;

	if (!lechg->main_psy) {
		lechg->main_psy = power_supply_get_by_name("main");
		if (!lechg->main_psy) {
			pr_err("%s: failed to get main psy\n", __func__);
			return -1;
		}
	}

	rc = power_supply_get_property(lechg->main_psy, psp, &val);
	if (!rc)
		*value_p = val.intval;
	return rc;
}

static int le_charger_set_main_prop(struct le_charger *lechg,
			enum power_supply_property psp, int value,
			const char *name)
{
	union power_supply_propval val = { .intval = value };
	int rc = 0;

	if (!lechg->main_psy) {
		lechg->main_psy = power_supply_get_by_name("main");
		if (!lechg->main_psy) {
			pr_err("%s: failed to get main psy\n", __func__);
			return -1;
		}
	}

	rc = power_supply_set_property(lechg->main_psy, psp, &val);
	if (rc < 0)
		pr_err("%s: failed to set %s=%d ret=%d\n",
			__func__, name, value, rc);

	return rc;
}

static int le_charger_update_real_type(struct le_charger *lechg)
{
	union power_supply_propval val = {0, };

	if (!lechg->usb_psy) {
		lechg->usb_psy = power_supply_get_by_name("usb");
		if (!lechg->usb_psy) {
			pr_err("%s: failed to get usb psy\n", __func__);
			return -1;
		}
	}

	/* force usb psy update real type */
	val.intval = 1;
	power_supply_set_property(lechg->usb_psy,
			POWER_SUPPLY_PROP_REAL_TYPE, &val);
	power_supply_changed(lechg->usb_psy);

	return 0;
}

static int le_charger_rerun_apsd(struct le_charger *lechg)
{
	union power_supply_propval val = {0, };

	if (!lechg->usb_psy) {
		lechg->usb_psy = power_supply_get_by_name("usb");
		if (!lechg->usb_psy) {
			pr_err("%s: failed to get usb psy\n", __func__);
			return -1;
		}
	}

	val.intval = 1;
	power_supply_set_property(lechg->usb_psy,
			POWER_SUPPLY_PROP_APSD_RERUN, &val);

	return 0;
}

#define POWER_CAP_5000MV    5000
#define POWER_CAP_7000MV    7000
#define POWER_CAP_9000MV    9000
#define POWER_CAP_1800MA    1800
#define PD_TRANSITION_READY_MARGIN_MV 500
#define D42A_PD_CONSERVATIVE_UA 500000
#define D42A_PD_RECOVERY_DELAY_MS 600
#define D42A_PD_RECOVERY_STAGE2_DELAY_MS 1500
#define D42A_PD_RAMP_DELAY_MS 4000

static int le_charger_set_usb_prop(struct le_charger *lechg,
		enum power_supply_property prop, int intval, const char *name)
{
	union power_supply_propval val = { .intval = intval };
	int ret;

	ret = power_supply_set_property(lechg->usb_psy, prop, &val);
	if (ret < 0)
		pr_err("%s: failed to set %s=%d ret=%d\n",
			__func__, name, intval, ret);

	return ret;
}

static void le_charger_pd_ramp_work(struct work_struct *work)
{
	struct le_charger *lechg = container_of(work,
			struct le_charger, pd_ramp_work.work);

	if (lechg->pd_transition_pending || lechg->pd_active != lechg->pd_target_active)
		return;

	if (lechg->pd_target_ua <= D42A_PD_CONSERVATIVE_UA)
		return;

	pr_info("%s: ramping pd current to %duA active=%d sink=%dmV/%dmA\n",
		__func__, lechg->pd_target_ua, lechg->pd_active,
		lechg->sink_mv, lechg->sink_ma);
	le_charger_set_main_prop(lechg, POWER_SUPPLY_PROP_CURRENT_MAX,
			INT_MAX, "main_current_max_auto");
	le_charger_set_usb_prop(lechg, POWER_SUPPLY_PROP_SDP_CURRENT_MAX,
			lechg->pd_target_ua, "sdp_current_max_ramp");
	le_charger_set_usb_prop(lechg, POWER_SUPPLY_PROP_PD_CURRENT_MAX,
			lechg->pd_target_ua, "pd_current_max_ramp");
}

static void le_charger_pd_recover_work(struct work_struct *work)
{
	struct le_charger *lechg = container_of(work,
			struct le_charger, pd_recover_work.work);
	int batt_status = POWER_SUPPLY_STATUS_UNKNOWN;
	int settled_ua = 0;

	if (lechg->pd_transition_pending || lechg->pd_active != lechg->pd_target_active)
		return;

	le_charger_get_batt_prop(lechg, POWER_SUPPLY_PROP_STATUS, &batt_status);
	le_charger_get_main_prop(lechg, POWER_SUPPLY_PROP_INPUT_CURRENT_SETTLED,
			&settled_ua);

	if (lechg->pd_recover_stage == 0) {
		if (lechg->pd_active == PD_ACTIVE_9V || lechg->sink_mv >= POWER_CAP_7000MV) {
			pr_info("%s: stage0 skip suspend active=%d sink=%dmV/%dmA batt=%d icl=%d\n",
				__func__, lechg->pd_active, lechg->sink_mv, lechg->sink_ma,
				batt_status, settled_ua);
			lechg->pd_recover_stage = 1;
			schedule_delayed_work(&lechg->pd_recover_work,
				msecs_to_jiffies(D42A_PD_RECOVERY_STAGE2_DELAY_MS));
			return;
		}

		pr_info("%s: stage0 nudge active=%d sink=%dmV/%dmA batt=%d icl=%d\n",
			__func__, lechg->pd_active, lechg->sink_mv, lechg->sink_ma,
			batt_status, settled_ua);
		le_charger_set_batt_prop(lechg, POWER_SUPPLY_PROP_INPUT_SUSPEND, 1);
		le_charger_set_batt_prop(lechg, POWER_SUPPLY_PROP_INPUT_SUSPEND, 0);
		le_charger_set_batt_prop(lechg, POWER_SUPPLY_PROP_RERUN_AICL, 1);
		lechg->pd_recover_stage = 1;
		schedule_delayed_work(&lechg->pd_recover_work,
			msecs_to_jiffies(D42A_PD_RECOVERY_STAGE2_DELAY_MS));
		return;
	}

	if (batt_status == POWER_SUPPLY_STATUS_CHARGING || settled_ua > 0) {
		pr_info("%s: stage1 skipped batt=%d icl=%d\n",
			__func__, batt_status, settled_ua);
		return;
	}

	pr_info("%s: stage1 apsd nudge active=%d sink=%dmV/%dmA batt=%d icl=%d\n",
		__func__, lechg->pd_active, lechg->sink_mv, lechg->sink_ma,
		batt_status, settled_ua);
	le_charger_set_batt_prop(lechg, POWER_SUPPLY_PROP_RERUN_AICL, 1);
	le_charger_rerun_apsd(lechg);
}

static void le_charger_abort_pd_transition(struct le_charger *lechg)
{
	lechg->pd_transition_pending = false;
	lechg->pd_target_mv = 0;
	lechg->pd_target_ua = 0;
	lechg->pd_target_active = 0;
	lechg->pd_recover_stage = 0;
	cancel_delayed_work(&lechg->pd_ramp_work);
	cancel_delayed_work(&lechg->pd_recover_work);
}

static int le_charger_finish_pd_transition(struct le_charger *lechg)
{
	int target_mv, target_ua, target_active;
	int target_ma;

	if (!lechg->pd_transition_pending)
		return 0;

	target_mv = lechg->pd_target_mv;
	target_ua = lechg->pd_target_ua;
	target_active = lechg->pd_target_active;
	target_ma = target_ua / 1000;

	if (lechg->sink_mv < target_mv - PD_TRANSITION_READY_MARGIN_MV) {
		pr_info("%s: waiting target_mv=%d sink_mv=%d sink_ma=%d\n",
			__func__, target_mv, lechg->sink_mv, lechg->sink_ma);
		return 0;
	}

	if (target_ma > 0 && lechg->sink_ma > 0 && lechg->sink_ma < target_ma) {
		pr_info("%s: waiting target_ma=%d sink_mv=%d sink_ma=%d\n",
			__func__, target_ma, lechg->sink_mv, lechg->sink_ma);
		return 0;
	}

	le_charger_set_usb_prop(lechg, POWER_SUPPLY_PROP_PD_VOLTAGE_MIN,
			target_mv * 1000, "pd_voltage_min");
	le_charger_set_usb_prop(lechg, POWER_SUPPLY_PROP_PD_ACTIVE,
			target_active, "pd_active");
	le_charger_set_main_prop(lechg, POWER_SUPPLY_PROP_CURRENT_MAX,
			D42A_PD_CONSERVATIVE_UA, "main_current_max_conservative");
	le_charger_set_usb_prop(lechg, POWER_SUPPLY_PROP_SDP_CURRENT_MAX,
			D42A_PD_CONSERVATIVE_UA, "sdp_current_max_conservative");
	le_charger_set_usb_prop(lechg, POWER_SUPPLY_PROP_PD_CURRENT_MAX,
			D42A_PD_CONSERVATIVE_UA, "pd_current_max_conservative");

	lechg->pd_active = target_active;
	lechg->pd_transition_pending = false;
	lechg->pd_recover_stage = 0;
	cancel_delayed_work(&lechg->pd_ramp_work);
	cancel_delayed_work(&lechg->pd_recover_work);
	schedule_delayed_work(&lechg->pd_recover_work,
			msecs_to_jiffies(D42A_PD_RECOVERY_DELAY_MS));
	if (target_ua > D42A_PD_CONSERVATIVE_UA)
		schedule_delayed_work(&lechg->pd_ramp_work,
			msecs_to_jiffies(D42A_PD_RAMP_DELAY_MS));
	pr_info("%s: finalized pd transition sink=%dmV target=%dmV current=%duA active=%d\n",
		__func__, lechg->sink_mv, target_mv, target_ua, target_active);

	return 0;
}

static int le_charger_update_pd_active(struct le_charger *lechg, int active)
{
	int typec_mode = 0;
	int ret = 0;
	int i = 0;
	int active_cap = 0;
	int target_mv = POWER_CAP_5000MV;
	int target_ua = 0;
	int flash_active = 0;
	struct tcpm_remote_power_cap cap;

	if (!lechg->usb_psy) {
		lechg->usb_psy = power_supply_get_by_name("usb");
		if (!lechg->usb_psy) {
			pr_err("%s: failed to get usb psy\n", __func__);
			return -1;
		}
	}

	if (active) {
		typec_mode = le_charger_get_typec_mode();
		pr_info("%s: active=%d typec_mode=%d tcpc=%p pd_active=%d\n",
			__func__, active, typec_mode, lechg->tcpc_dev, lechg->pd_active);
		if (typec_mode ==
				POWER_SUPPLY_TYPEC_SINK_DEBUG_ACCESSORY ||
			typec_mode ==
				POWER_SUPPLY_TYPEC_NON_COMPLIANT) {
			/* use 5v 1.8A when DAM */
			ret = tcpm_set_pd_charging_policy(lechg->tcpc_dev,
					DPM_CHARGING_POLICY_MAX_POWER_LV, NULL);
			if (ret != TCPM_SUCCESS && ret != -TCPM_ALERT) {
				pr_err("%s: failed to set pd charging policy, ret = %d\n",
								__func__, ret);
				return -1;
			}

			ret = tcpm_dpm_pd_request(lechg->tcpc_dev,
				POWER_CAP_5000MV, POWER_CAP_1800MA, NULL);
			if (ret != TCPM_SUCCESS && ret != -TCPM_ALERT) {
				pr_err("%s: failed to set the power cap 5v\n",
								__func__);
				return -1;
			}

			le_charger_abort_pd_transition(lechg);
			return 0;
		}

		ret = tcpm_get_remote_power_cap(lechg->tcpc_dev, &cap);
		if (ret != TCPM_SUCCESS) {
			pr_err("%s: failed to get the source cap ret=%d\n", __func__, ret);
			return -1;
		}
		pr_info("%s: remote source cap count=%d\n", __func__, cap.nr);
		for (i = 0; i < cap.nr; i++) {
			pr_info("%s: cap[%d] max_mv=%d min_mv=%d ma=%d type=%d\n",
			__func__, i, cap.max_mv[i], cap.min_mv[i], cap.ma[i], cap.type[i]);
		}
		for (i = 0; i < cap.nr; i++) {
			pr_debug("%s: max_mv = %d, min_mv = %d, ma = %d\n",
			__func__, cap.max_mv[i], cap.min_mv[i], cap.ma[i]);
		}

		active_cap = PD_ACTIVE_5V;
		for (i = 0; i < cap.nr; i++) {
			if (cap.max_mv[i] == POWER_CAP_5000MV)
				target_ua = cap.ma[i] * 1000;
		}

		ret = le_charger_get_main_prop(lechg,
			POWER_SUPPLY_PROP_FLASH_ACTIVE, &flash_active);

		pr_debug("%s: flash active = %d\n",__func__, flash_active);

		if (flash_active) {
			le_charger_abort_pd_transition(lechg);
			le_charger_set_main_prop(lechg, POWER_SUPPLY_PROP_CURRENT_MAX,
					INT_MAX, "main_current_max_auto");
			le_charger_set_usb_prop(lechg, POWER_SUPPLY_PROP_SDP_CURRENT_MAX,
					POWER_CAP_1800MA * 1000, "sdp_current_max_flash");
			le_charger_set_usb_prop(lechg, POWER_SUPPLY_PROP_PD_VOLTAGE_MAX,
					target_mv * 1000, "pd_voltage_max");
			le_charger_set_usb_prop(lechg, POWER_SUPPLY_PROP_PD_VOLTAGE_MIN,
					target_mv * 1000, "pd_voltage_min");
			le_charger_set_usb_prop(lechg, POWER_SUPPLY_PROP_PD_ACTIVE,
					active_cap, "pd_active");
			le_charger_set_usb_prop(lechg, POWER_SUPPLY_PROP_PD_CURRENT_MAX,
					POWER_CAP_1800MA * 1000, "pd_current_max");
			lechg->pd_active = active_cap;
			return 0;
		}

		for (i = 0; i < cap.nr; i++) {
			if (cap.max_mv[i] == POWER_CAP_9000MV) {
				active_cap = PD_ACTIVE_9V;
				target_mv = cap.max_mv[i];
				target_ua = cap.ma[i] * 1000;
				break;
			}
		}
		if (active_cap == PD_ACTIVE_5V)
			pr_info("%s: no 9V source cap selected, remaining at 5V policy\n",
				__func__);
	} else {
		ret = tcpm_reset_pd_charging_policy(lechg->tcpc_dev, NULL);
		if (ret != TCPM_SUCCESS && ret != -TCPM_ALERT) {
			pr_err("%s: failed to reset pd charging policy, ret = %d\n",
							__func__, ret);
			return -1;
		}

		lechg->pd_active = 0;
		le_charger_abort_pd_transition(lechg);
		le_charger_set_main_prop(lechg, POWER_SUPPLY_PROP_CURRENT_MAX,
				INT_MAX, "main_current_max_auto");
		le_charger_set_usb_prop(lechg, POWER_SUPPLY_PROP_SDP_CURRENT_MAX,
				INT_MAX, "sdp_current_max_auto");
	}

	le_charger_set_usb_prop(lechg, POWER_SUPPLY_PROP_PD_VOLTAGE_MAX,
			target_mv * 1000, "pd_voltage_max");

	if (active_cap == PD_ACTIVE_9V && target_ua > 0) {
		le_charger_set_main_prop(lechg, POWER_SUPPLY_PROP_CURRENT_MAX,
				D42A_PD_CONSERVATIVE_UA, "main_current_max_transition");
		le_charger_set_usb_prop(lechg, POWER_SUPPLY_PROP_SDP_CURRENT_MAX,
				D42A_PD_CONSERVATIVE_UA, "sdp_current_max_transition");
		ret = tcpm_set_pd_charging_policy(lechg->tcpc_dev,
				DPM_CHARGING_POLICY_MAX_POWER_LV, NULL);
		if (ret != TCPM_SUCCESS && ret != -TCPM_ALERT) {
			le_charger_set_main_prop(lechg, POWER_SUPPLY_PROP_CURRENT_MAX,
					INT_MAX, "main_current_max_auto");
			le_charger_set_usb_prop(lechg, POWER_SUPPLY_PROP_SDP_CURRENT_MAX,
					target_ua, "sdp_current_max_restore");
			pr_err("%s: failed to set pd charging policy, ret = %d\n",
					__func__, ret);
			return -1;
		}
		ret = tcpm_dpm_pd_request(lechg->tcpc_dev,
				target_mv, target_ua / 1000, NULL);
		if (ret != TCPM_SUCCESS && ret != -TCPM_ALERT) {
			le_charger_set_main_prop(lechg, POWER_SUPPLY_PROP_CURRENT_MAX,
					INT_MAX, "main_current_max_auto");
			le_charger_set_usb_prop(lechg, POWER_SUPPLY_PROP_SDP_CURRENT_MAX,
					target_ua, "sdp_current_max_restore");
			pr_err("%s: failed to set the power cap 9v, ret = %d\n",
					__func__, ret);
			return -1;
		}
		lechg->pd_active = 0;
		lechg->pd_target_mv = target_mv;
		lechg->pd_target_ua = target_ua;
		lechg->pd_target_active = active_cap;
		lechg->pd_transition_pending = true;
		pr_info("%s: staged 9V transition target=%dmV final=%duA deferring ext_pd_active until sink ready (sink=%dmV)\n",
			__func__, target_mv, target_ua, lechg->sink_mv);
		pr_info("%s: requested pd cap %dmV %dmA ret=%d\n",
			__func__, target_mv, target_ua / 1000, ret);
		return 0;
	}

	le_charger_set_main_prop(lechg, POWER_SUPPLY_PROP_CURRENT_MAX,
			INT_MAX, "main_current_max_auto");
	le_charger_set_usb_prop(lechg, POWER_SUPPLY_PROP_SDP_CURRENT_MAX,
			target_ua > 0 ? target_ua : INT_MAX, "sdp_current_max_auto");

	le_charger_set_usb_prop(lechg, POWER_SUPPLY_PROP_PD_VOLTAGE_MIN,
			target_mv * 1000, "pd_voltage_min");
	le_charger_set_usb_prop(lechg, POWER_SUPPLY_PROP_PD_ACTIVE,
			active_cap, "pd_active");

	if (active_cap && target_ua > 0)
		le_charger_set_usb_prop(lechg, POWER_SUPPLY_PROP_PD_CURRENT_MAX,
				target_ua, "pd_current_max");

	if (active_cap == PD_ACTIVE_5V)
		le_charger_abort_pd_transition(lechg);

	lechg->pd_active = active_cap;

	return 0;
}

static int le_charger_power_role_swap_handle(struct le_charger *lechg,
			int power_role)
{
	pr_info("%s: power role swap\n", __func__);
	return 0;
}

static int le_charger_source_vbus_handle(struct le_charger *lechg,
			struct tcp_ny_vbus_state *vbus_state)
{
	int rc = 0;
	bool otg_pwr_en = 0;
	int otg_pwr_enabled = 0;

	if (!lechg->vbus_reg) {
		return 0;
	}

	otg_pwr_en = (vbus_state->mv) ? true : false;
	otg_pwr_enabled = regulator_is_enabled(lechg->vbus_reg);

	/* implement enable otg power or not */
	if (otg_pwr_en && lechg->otg_in == 0) {
		/* Disable pogo */
		lechg->otg_in = true;
		le_charger_switch_update(lechg);
	}

	if (otg_pwr_en && !otg_pwr_enabled) {
		rc = regulator_enable(lechg->vbus_reg);
	} else if (!otg_pwr_en && otg_pwr_enabled) {
		rc = regulator_disable(lechg->vbus_reg);
	} else {
		pr_err("%s: wrong vbus state, set %d, is_enabled %d\n",
			 __func__, otg_pwr_en, otg_pwr_enabled);
	}

	if (rc) {
		pr_err("%s: failed to control source vbus", __func__);
		return rc;
	}

	return rc;
}

static int le_charger_sink_vbus_handle(struct le_charger *lechg,
			struct tcp_ny_vbus_state *vbus_state)
{
	int rc = 0;

	lechg->sink_mv = vbus_state->mv;
	lechg->sink_ma = vbus_state->ma;
	pr_info("%s: mv %d, ma %d\n", __func__, vbus_state->mv, vbus_state->ma);
	rc = le_charger_finish_pd_transition(lechg);
	return rc;
}

// TODO make every event to seperate handler to make it more clear
static int le_charger_tcp_notifer_call(struct notifier_block *nb,
			unsigned long event, void *data)
{
	struct tcp_notify *noti = data;
	struct le_charger *lechg = container_of(nb, struct le_charger, nb);
	static struct tcp_ny_vbus_state vbus_state;

	switch (event) {
	/* OTG related EVENT */
	case TCP_NOTIFY_SOURCE_VBUS:
		pr_info("%s source vbus = %dmv\n",
					__func__, noti->vbus_state.mv);
		le_charger_source_vbus_handle(lechg, &noti->vbus_state);
		break;

	case TCP_NOTIFY_DR_SWAP:
		pr_info("%s TCP_NOTIFY_DR_SWAP, new role = %d\n",
				__func__, noti->swap_state.new_role);
		break;

	/* CHG related event */
	case TCP_NOTIFY_SINK_VBUS:
		pr_info("%s sink vbus %dmv, %dma\n", __func__,
				noti->vbus_state.mv, noti->vbus_state.ma);
		/* implement sink vbus event */
		le_charger_sink_vbus_handle(lechg, &noti->vbus_state);
		vbus_state = noti->vbus_state;
		break;
	case TCP_NOTIFY_TYPEC_STATE:
		pr_info("%s old_stat = %d, new_stat = %d\n", __func__,
				noti->typec_state.old_state,
				noti->typec_state.new_state);
		lechg->typec_state = noti->typec_state.new_state;
		if (noti->typec_state.old_state
					== TYPEC_UNATTACHED &&
			(noti->typec_state.new_state
					== TYPEC_ATTACHED_SNK ||
			 noti->typec_state.new_state
					== TYPEC_ATTACHED_CUSTOM_SRC ||
			 noti->typec_state.new_state
					== TYPEC_ATTACHED_NORP_SRC)) {
			pr_info("%s USB Plug in\n", __func__);
		} else if ((noti->typec_state.old_state
					== TYPEC_ATTACHED_SRC ||
			noti->typec_state.old_state
					== TYPEC_ATTACHED_SNK ||
			noti->typec_state.old_state ==
					TYPEC_ATTACHED_CUSTOM_SRC ||
			noti->typec_state.old_state
					== TYPEC_ATTACHED_NORP_SRC) &&
			noti->typec_state.new_state
					== TYPEC_UNATTACHED) {
			pr_info("%s OTG/USB Plug out\n", __func__);
			/* implement OTG/USB plug out */
			extcon_set_state_sync(lechg->extcon,
					EXTCON_USB, false);
			extcon_set_state_sync(lechg->extcon,
					EXTCON_USB_HOST, false);

			le_charger_update_pd_active(lechg, false);

			lechg->otg_in = false;
			le_charger_set_batt_prop(lechg,
				POWER_SUPPLY_PROP_USB_OTG, lechg->otg_in);
			le_charger_switch_update(lechg);
		} else if (noti->typec_state.old_state == TYPEC_ATTACHED_SRC &&
			noti->typec_state.new_state == TYPEC_ATTACHED_SNK) {
			pr_info("%s source_to_sink\n", __func__);
			/* implement source_to_sink event */
		} else if (noti->typec_state.new_state == TYPEC_ATTACHED_SRC &&
			noti->typec_state.old_state == TYPEC_ATTACHED_SNK) {
			pr_info("%s sink_to_source\n", __func__);
			/* implement sink_to_source event */
		} else if (noti->typec_state.old_state == TYPEC_UNATTACHED &&
			noti->typec_state.new_state == TYPEC_ATTACHED_SRC) {
			pr_info("%s OTG Plug in\n", __func__);
			/* implement OTG plug in event */
			extcon_set_state_sync(lechg->extcon,
					EXTCON_USB_HOST, true);

			lechg->otg_in = true;
			le_charger_set_batt_prop(lechg,
				POWER_SUPPLY_PROP_USB_OTG, lechg->otg_in);
			le_charger_switch_update(lechg);
		}
		break;
	case TCP_NOTIFY_PR_SWAP:
		pr_info("%s TCP_NOTIFY_PR_SWAP, new role = %d\n",
				__func__, noti->swap_state.new_role);
		le_charger_power_role_swap_handle(lechg,
				noti->swap_state.new_role);
		break;
	case TCP_NOTIFY_PD_STATE:
		pr_info("%s: TCP_NOTIFY_PD_STATE connected=%d\n",
			__func__, noti->pd_state.connected);
		switch (noti->pd_state.connected) {
		case PD_CONNECT_NONE:
			le_charger_update_pd_active(lechg, false);
			pr_info("%s PD_CONNECT_NONE\n", __func__);
			/* implement PD_CONNECT_NONE event */
			break;
		case PD_CONNECT_PE_READY_SNK:
			pr_info("%s PD_CONNECT_PE_READY_SNK\n", __func__);
			le_charger_update_pd_active(lechg, true);
			/* implement PD_CONNECT_PE_READY_SNK event */
			break;
		case PD_CONNECT_PE_READY_SNK_PD30:
			pr_info("%s PD_CONNECT_PE_READY_SNK_PD30\n", __func__);
			le_charger_update_pd_active(lechg, true);
			/* implement PD_CONNECT_PE_READY_SNK_PD30 event */
			break;
		case PD_CONNECT_PE_READY_SNK_APDO:
			le_charger_update_pd_active(lechg, true);
			pr_info("%s PD_CONNECT_PE_READY_SNK_APDO\n", __func__);
			/* implement PD_CONNECT_PE_READY_SNK_APDO event */
			break;
		case PD_CONNECT_TYPEC_ONLY_SNK:
			pr_info("%s PD_CONNECT_TYPEC_ONLY_SNK\n", __func__);
			/* implement PD_CONNECT_TYPEC_ONLY_SNK event */
			/* Handle TYPEC_ONLY_SNK as DCP, do not notify PD */
			break;
		}
		break;
	}
	return NOTIFY_OK;
}

irqreturn_t le_charger_ovp_protect_handler(int irq, void *data)
{
	struct le_charger *lechg = data;

	pr_info("%s: usb ovp irq trigger %d\n", __func__,
			gpio_get_value(lechg->gpio_usb_ovp_int));

	return IRQ_HANDLED;
}

irqreturn_t le_charger_switch_handler(int irq, void *data)
{
	struct le_charger *lechg = data;
	int state = 0;
	int usb_int = gpio_get_value(lechg->gpio_usb_int);
	int pogo_int = gpio_get_value(lechg->gpio_pogo_int);
	int redo_type_detect = 0;

	pr_debug("%s: usb_int %d, pogo_int %d\n", __func__, usb_int, pogo_int);
	d42a_diag_cache("lechg.irq irq=%d u=%d p=%d prevu=%d prevp=%d",
			irq, usb_int, pogo_int, lechg->usb_in, lechg->pogo_in);

	if (!lechg->otg_in && lechg->pogo_in) {
		/* don't rerun apsd when otg is work, it will affect dp dm */
		if ((!lechg->usb_in && !usb_int) || // usb insert
			(lechg->usb_in && usb_int)) {   // usb remove
			pr_debug("%s: vbus switch between pogo and usb\n",
							__func__);
			redo_type_detect = 1;
		}
	}

	// TODO handle the shake
	lechg->usb_in = !usb_int;
	lechg->pogo_in = !pogo_int;
	le_charger_switch_update(lechg);

	if (redo_type_detect) {
		pr_info("%s: redo charger type detect\n", __func__);
		le_charger_notify_device_mode(false);
		le_charger_rerun_apsd(lechg);
	}

	/* bit[0:1] 00: usb_int = 0, pogo_int = 0
	 * bit[0:1] 10: usb_int = 1, pogo_int = 0
	 * bit[0:1] 01: usb_int = 0, pogo_int = 1
	 * bit[0:1] 11: usb_int = 1, pogo_int = 1
	 */
	state = (!!usb_int) << 1 | (!!pogo_int);
	atomic_notifier_call_chain(&le_chg_notifier, state, NULL);

	return IRQ_HANDLED;
}

static int le_charger_ovp_protect_init(struct le_charger *lechg)
{
	int rc = 0;

	lechg->gpio_usb_ovp_int = of_get_named_gpio(lechg->dev->of_node,
					"le,usb-ovp-int", 0);
	lechg->gpio_usb_ovp_en = of_get_named_gpio(lechg->dev->of_node,
					"le,usb-ovp-en", 0);
	lechg->gpio_usb_ovp_sel = of_get_named_gpio(lechg->dev->of_node,
					"le,usb-ovp-sel", 0);

	if (lechg->gpio_usb_ovp_int < 0 ||
		lechg->gpio_usb_ovp_en < 0 ||
		lechg->gpio_usb_ovp_sel < 0) {
		pr_err("%s: Not support ovp detect\n", __func__);
		return -ENODEV;
	}

	gpio_request(lechg->gpio_usb_ovp_int, "usb_ovp_int");
	gpio_request(lechg->gpio_usb_ovp_en, "usb_ovp_en");
	gpio_request(lechg->gpio_usb_ovp_sel, "usb_ovp_sel");

	/* enable ovp */
	gpio_direction_output(lechg->gpio_usb_ovp_en, 0);
	gpio_direction_output(lechg->gpio_usb_ovp_sel, 0);
	pr_info("%s: enable ovp, ovp_en=%d, ovp_sel=%d\n", __func__,
			gpio_get_value(lechg->gpio_usb_ovp_en),
			gpio_get_value(lechg->gpio_usb_ovp_sel));

	/* request ovp-irq */
	rc = devm_request_threaded_irq(lechg->dev,
			gpio_to_irq(lechg->gpio_usb_ovp_int), NULL,
			le_charger_ovp_protect_handler,
			IRQF_ONESHOT | IRQF_TRIGGER_FALLING |
			IRQF_TRIGGER_RISING,
			"usb ovp int", lechg);
	if (rc < 0) {
		pr_err("%s: Couldn't request usb_ovp_int irq %d\n", __func__,
			gpio_to_irq(lechg->gpio_usb_ovp_int));
		return rc;
	}

	if (!le_charger_irq_wake_forced_off)
		enable_irq_wake(gpio_to_irq(lechg->gpio_usb_ovp_int));
	else
		pr_info("%s: wake disabled experiment ovp_irq=%d\n", __func__,
			gpio_to_irq(lechg->gpio_usb_ovp_int));

	return 0;
}

static int le_charger_switcher_init(struct le_charger *lechg)
{
	int rc = 0;

	if (!lechg->pctrl) {
		lechg->pctrl = devm_pinctrl_get(lechg->dev);
		if (IS_ERR_OR_NULL(lechg->pctrl)) {
			pr_err("pinctrl get failed\n");
			return PTR_ERR(lechg->pctrl);
		}
	}

	lechg->ps_default = pinctrl_lookup_state(lechg->pctrl,
				"le_sw_default");
	if (IS_ERR_OR_NULL(lechg->ps_default)) {
		pr_err("Failed to get pinctrl state\n");
		devm_pinctrl_put(lechg->pctrl);
		return -EINVAL;
	}
	pinctrl_select_state(lechg->pctrl, lechg->ps_default);

	lechg->gpio_usb_en =
		of_get_named_gpio(lechg->dev->of_node, "le,usb-en", 0);
	lechg->gpio_usb_int =
		of_get_named_gpio(lechg->dev->of_node, "le,usb-int", 0);
	lechg->gpio_pogo_en =
		of_get_named_gpio(lechg->dev->of_node, "le,pogo-en", 0);
	lechg->gpio_pogo_int =
		of_get_named_gpio(lechg->dev->of_node, "le,pogo-int", 0);
	lechg->gpio_otg_en =
		of_get_named_gpio(lechg->dev->of_node, "le,otg-en", 0);

	if (lechg->gpio_usb_en < 0 ||
		lechg->gpio_usb_int < 0 ||
		lechg->gpio_pogo_en < 0 ||
		lechg->gpio_pogo_int < 0) {
		pr_err("%s: Not support charger switcher\n", __func__);
		return -ENODEV;
	}

	gpio_request(lechg->gpio_usb_en, "usb_en");
	gpio_request(lechg->gpio_usb_int, "usb_int");
	gpio_request(lechg->gpio_pogo_en, "pogo_en");
	gpio_request(lechg->gpio_pogo_int, "pogo_int");
	gpio_request(lechg->gpio_otg_en, "otg_en");

	/* init usb and pogo */
	gpio_direction_output(lechg->gpio_usb_en, 0); // enable usb
	gpio_direction_output(lechg->gpio_pogo_en, 1); // disable pogo
	le_charger_otg_en_set(lechg, false);

	/* request irq */
	rc = devm_request_threaded_irq(lechg->dev,
			gpio_to_irq(lechg->gpio_usb_int), NULL,
			le_charger_switch_handler,
			IRQF_ONESHOT | IRQF_TRIGGER_FALLING |
			IRQF_TRIGGER_RISING,
			"usb int", lechg);
	if (rc < 0) {
		pr_err("%s: Couldn't request usb_int irq %d\n", __func__,
			gpio_to_irq(lechg->gpio_usb_int));
		return rc;
	}

	rc = devm_request_threaded_irq(lechg->dev,
			gpio_to_irq(lechg->gpio_pogo_int), NULL,
			le_charger_switch_handler,
			IRQF_ONESHOT | IRQF_TRIGGER_FALLING |
			IRQF_TRIGGER_RISING,
			"pogo int", lechg);
	if (rc < 0) {
		pr_err("%s: Couldn't request usb_int irq %d\n", __func__,
			gpio_to_irq(lechg->gpio_pogo_int));
		return rc;
	}

	/* update init state */
	le_charger_switch_handler(gpio_to_irq(lechg->gpio_usb_int), lechg);

	if (!le_charger_irq_wake_forced_off) {
		enable_irq_wake(gpio_to_irq(lechg->gpio_usb_int));
		enable_irq_wake(gpio_to_irq(lechg->gpio_pogo_int));
	} else {
		pr_info("%s: wake disabled experiment usb_irq=%d pogo_irq=%d\n",
			__func__, gpio_to_irq(lechg->gpio_usb_int),
			gpio_to_irq(lechg->gpio_pogo_int));
	}

	return 0;
}

static int le_charger_temp_protect_init(struct le_charger *lechg)
{
	lechg->typec_temp_channel = iio_channel_get(lechg->dev,
			"typec_temp_adc");
	if (IS_ERR_OR_NULL(lechg->typec_temp_channel)) {
		pr_err("%s: Failed to get the typec temp channel\n", __func__);
		lechg->typec_temp_channel = NULL;
	}

	lechg->pogo_temp_channel = iio_channel_get(lechg->dev, "pogo_temp_adc");
	if (IS_ERR_OR_NULL(lechg->pogo_temp_channel)) {
		pr_err("%s: Failed to get the pogo temp channel\n", __func__);
		lechg->pogo_temp_channel = NULL;
	}

	lechg->gpio_typec_protect = of_get_named_gpio(lechg->dev->of_node,
					"le,typec-protect", 0);
	lechg->gpio_pogo_protect = of_get_named_gpio(lechg->dev->of_node,
					"le,pogo-protect", 0);
	if (lechg->gpio_typec_protect < 0 ||
		lechg->gpio_pogo_protect < 0) {
		pr_err("%s: protect gpio not exist\n", __func__);
		return -ENODEV;
	}

	gpio_request(lechg->gpio_typec_protect, "typec_protect");
	gpio_request(lechg->gpio_pogo_protect, "pogo_protect");

	return 0;
}

static void le_charger_disable_interrupts(struct le_charger *lechg)
{
	if (lechg->gpio_usb_ovp_int > 0) {
		disable_irq(gpio_to_irq(lechg->gpio_usb_ovp_int));
	}

	if (lechg->gpio_usb_int > 0) {
		disable_irq(gpio_to_irq(lechg->gpio_usb_int));
	}

	if (lechg->gpio_pogo_int > 0) {
		disable_irq(gpio_to_irq(lechg->gpio_pogo_int));
	}
}

static int dummy_typec_temp = 0;
static int dummy_pogo_temp = 0;
module_param_named(dummy_typec_temp, dummy_typec_temp, int, 0644);
module_param_named(dummy_pogo_temp, dummy_pogo_temp, int, 0644);

#define TYPEC_HOT_THRESHOLD         400
#define POGO_HOT_THRESHOLD          400
#define HOT_DIFF_THRESHOLD          200
#define HOT_DIFF_RELEASE_THRESHOLD  100

static void le_charger_queue_monitor_work(struct le_charger *lechg)
{
	if (!delayed_work_pending(&lechg->monitor_work))
		schedule_delayed_work(&lechg->monitor_work,
			msecs_to_jiffies(MONITOR_DELAY_MS));
}

static void le_charger_monitor_work(struct work_struct *work)
{
	struct le_charger *lechg = container_of(work,
				struct le_charger, monitor_work.work);

	int typec_temp = 0;
	int pogo_temp = 0;
	int batt_temp = 0;
	int charger_in = 0;
	int typec_hot = lechg->typec_hot;
	int pogo_hot = lechg->pogo_hot;
	int rc = 0;

	charger_in = (lechg->usb_in || lechg->pogo_in);

	if (IS_ERR_OR_NULL(lechg->typec_temp_channel))
		lechg->typec_temp_channel =
		iio_channel_get(lechg->dev, "typec_temp_adc");
	if (IS_ERR_OR_NULL(lechg->pogo_temp_channel))
		lechg->pogo_temp_channel =
		iio_channel_get(lechg->dev, "pogo_temp_adc");

	if (IS_ERR_OR_NULL(lechg->typec_temp_channel) ||
		IS_ERR_OR_NULL(lechg->pogo_temp_channel)) {
		pr_info("%s: Failed to get the temp channel\n", __func__);
		return;
	}

	rc = iio_read_channel_processed(lechg->typec_temp_channel, &typec_temp);
	if (rc < 0) {
		pr_err("%s: Failed to get the typec temp, rc = %d\n",
			__func__, rc);
		return;
	}
	typec_temp = typec_temp/100;

	if (dummy_typec_temp)
		typec_temp = dummy_typec_temp;

	rc = iio_read_channel_processed(lechg->pogo_temp_channel, &pogo_temp);
	if (rc < 0) {
		pr_err("%s: Failed to get the pogo temp, rc = %d\n",
			__func__, rc);
		return;
	}
	pogo_temp = pogo_temp/100;

	if (dummy_pogo_temp)
		pogo_temp = dummy_pogo_temp;

	rc = le_charger_get_batt_prop(lechg,
			POWER_SUPPLY_PROP_TEMP, &batt_temp);
	if (rc < 0) {
		pr_err("%s: Failed to get the batt temp, rc = %d\n",
			__func__, rc);
		return;
	}

	pr_debug("%s: typec_temp %d, pogo_temp %d, batt_temp %d\n",
		__func__, typec_temp, pogo_temp, batt_temp);

	if (typec_hot) {
		if (typec_temp - batt_temp < HOT_DIFF_RELEASE_THRESHOLD)
			typec_hot = 0;
	} else {
		if (charger_in &&
			typec_temp > TYPEC_HOT_THRESHOLD &&
			typec_temp - batt_temp > HOT_DIFF_THRESHOLD) {
			typec_hot = 1;
		}
	}

	if (pogo_hot) {
		if (pogo_temp - batt_temp < HOT_DIFF_RELEASE_THRESHOLD)
			pogo_hot = 0;
	} else {
		if (charger_in &&
			pogo_temp > TYPEC_HOT_THRESHOLD &&
			pogo_temp - batt_temp > HOT_DIFF_THRESHOLD) {
			pogo_hot = 1;
		}
	}

	if (lechg->typec_hot != typec_hot) {
		if (typec_hot) {
			pr_err("%s: typec hot, protect on\n", __func__);
			gpio_direction_output(lechg->gpio_typec_protect, 1);
		} else {
			pr_err("%s: typec not hot, protect off\n", __func__);
			gpio_direction_output(lechg->gpio_typec_protect, 0);
		}
		lechg->typec_hot = typec_hot;
	}

	if (lechg->pogo_hot != pogo_hot) {
		if (pogo_hot) {
			pr_err("%s: pogo hot, protect on\n", __func__);
			gpio_direction_output(lechg->gpio_pogo_protect, 1);
		} else {
			pr_err("%s: pogo not hot, protect off\n", __func__);
			gpio_direction_output(lechg->gpio_pogo_protect, 0);
		}
		lechg->pogo_hot = pogo_hot;
	}

	if (charger_in || lechg->typec_hot || lechg->pogo_hot)
		le_charger_queue_monitor_work(lechg);
}

static int le_charger_deinit(struct le_charger *lechg)
{
	pr_info("%s: deinit\n", __func__);

	if (!IS_ERR_OR_NULL(lechg->typec_temp_channel))
		iio_channel_release(lechg->typec_temp_channel);
	if (!IS_ERR_OR_NULL(lechg->pogo_temp_channel))
		iio_channel_release(lechg->pogo_temp_channel);

	return 0;
}

static int le_charger_probe(struct platform_device *pdev)
{
	struct le_charger *lechg;
	int rc = 0;

	pr_info("%s: start\n", __func__);

	lechg = devm_kzalloc(&pdev->dev, sizeof(*lechg), GFP_KERNEL);
	if (!lechg)
		return -ENOMEM;

	lechg->dev = &pdev->dev;
	the_lechg = lechg;

	platform_set_drvdata(pdev, lechg);

	INIT_DELAYED_WORK(&lechg->monitor_work, le_charger_monitor_work);
	INIT_DELAYED_WORK(&lechg->pd_ramp_work, le_charger_pd_ramp_work);
	INIT_DELAYED_WORK(&lechg->pd_recover_work, le_charger_pd_recover_work);

	/* extcon registration must happen early so smb5 callbacks don't lose USB state. */
	lechg->extcon = devm_extcon_dev_allocate(lechg->dev,
			le_charger_extcon_cable);
	if (IS_ERR(lechg->extcon)) {
		rc = PTR_ERR(lechg->extcon);
		pr_err("failed to allocate extcon device rc=%d\n", rc);
		goto cleanup;
	}

	rc = devm_extcon_dev_register(lechg->dev, lechg->extcon);
	if (rc < 0) {
		dev_err(lechg->dev, "failed to register extcon device rc=%d\n",
				rc);
		goto cleanup;
	}

	if (le_charger_pending_device_mode_valid) {
		le_charger_apply_device_mode(lechg,
					     le_charger_pending_device_mode);
	}

	rc = le_charger_temp_protect_init(lechg);
	if (rc)
		pr_warn("temp_protect init degraded rc=%d\n", rc);

	/* init vbus regulator */
	lechg->vbus_reg = devm_regulator_get_optional(lechg->dev,
				"vbus");
	if (IS_ERR(lechg->vbus_reg)) {
		lechg->vbus_reg = NULL;
	} else {
		pr_info("%s: get vbus regulator success\n", __func__);
	}

	lechg->batt_psy = power_supply_get_by_name("battery");
	lechg->usb_psy = power_supply_get_by_name("usb");

	rc = le_charger_ovp_protect_init(lechg);
	if (rc)
		pr_warn("ovp_protect init degraded rc=%d\n", rc);

	lechg->tcpc_dev = tcpc_dev_get_by_name("type_c_port0");
	if (!lechg->tcpc_dev) {
		pr_err("%s: Failed to get tcpc_dev\n", __func__);
	} else {
		lechg->nb.notifier_call = le_charger_tcp_notifer_call;
//		rc = register_tcp_dev_notifier(lechg->tcpc_dev, &lechg->nb,
//			TCP_NOTIFY_TYPE_VBUS | TCP_NOTIFY_TYPE_USB);
		rc = register_tcp_dev_notifier(lechg->tcpc_dev,
				&lechg->nb, TCP_NOTIFY_TYPE_ALL);
		if (rc < 0) {
			pr_err("%s: Failed to register_tcp_dev_notifier\n",
					__func__);
		} else {
			lechg->tcpc_notifier_registered = true;
			pr_info("%s: register_tcp_dev_notifier done\n", __func__);
		}
	}

	device_init_wakeup(lechg->dev, true);

	rc = le_charger_switcher_init(lechg);
	if (rc < 0) {
		pr_warn("switcher init degraded rc=%d\n", rc);
	}

	pr_info("%s: end\n", __func__);
	return 0;

cleanup:
	if (lechg->tcpc_dev && lechg->tcpc_notifier_registered) {
		pr_info("%s: unregister_tcp_dev_notifier\n", __func__);
		unregister_tcp_dev_notifier(lechg->tcpc_dev,
					&lechg->nb, TCP_NOTIFY_TYPE_ALL);
	}
	le_charger_deinit(lechg);
	platform_set_drvdata(pdev, NULL);
	if (the_lechg == lechg)
		the_lechg = NULL;
	return rc;
}

static int le_charger_remove(struct platform_device *pdev)
{
	struct le_charger *lechg = platform_get_drvdata(pdev);

	le_charger_deinit(lechg);
	platform_set_drvdata(pdev, NULL);
	return 0;
}

static void le_charger_shutdown(struct platform_device *pdev)
{
	struct le_charger *lechg = platform_get_drvdata(pdev);

	/* disable all interrupts */
	le_charger_disable_interrupts(lechg);
}

#if defined(CONFIG_PM)
static int le_charger_suspend(struct platform_device *pdev,
	pm_message_t state)
{
	struct le_charger *lechg = platform_get_drvdata(pdev);

	cancel_delayed_work_sync(&lechg->monitor_work);
	cancel_delayed_work_sync(&lechg->pd_ramp_work);
	cancel_delayed_work_sync(&lechg->pd_recover_work);

	return 0;
}

static int le_charger_resume(struct platform_device *pdev)
{
	struct le_charger *lechg = platform_get_drvdata(pdev);

	if (lechg->typec_hot || lechg->pogo_hot) {
		if (!delayed_work_pending(&lechg->monitor_work))
			schedule_delayed_work(&lechg->monitor_work,
				msecs_to_jiffies(MONITOR_DELAY_MS));
	}

	return 0;
}
#else
#define le_charger_suspend    NULL
#define le_charger_resume     NULL
#endif

static const struct of_device_id match_table[] = {
	{ .compatible = "le,le_charger", },
	{ },
};

static struct platform_driver le_charger_driver = {
	.driver = {
		.name = "le,le_charger",
		.owner = THIS_MODULE,
		.of_match_table = match_table,
	},
	.probe = le_charger_probe,
	.remove = le_charger_remove,
	.shutdown = le_charger_shutdown,
	.suspend = le_charger_suspend,
	.resume = le_charger_resume,
};
module_platform_driver(le_charger_driver);

MODULE_DESCRIPTION("Lenovo Charger Driver");
MODULE_LICENSE("GPL v2");
