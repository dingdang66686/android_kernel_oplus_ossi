// SPDX-License-Identifier: GPL-2.0-only
/* USB data is already in use. Do not cycle BC1.2, VBUS, TCPC or OTG.
 * Leave hardware safety timer, OVP, watchdog and termination untouched.
 * This policy can reduce an existing limit or stop charging, never start it.
 */
static int ossi_inhibit(struct mt6360_chg_info *mci)
{
	return regmap_clear_bits(mci->regmap, MT6360_PMU_CHG_CTRL2, BIT(0));
}

static int ossi_check_limits(struct mt6360_chg_info *mci)
{
	union power_supply_propval v;
	int ret;

	ret = mt6360_charger_get_aicr(mci, &v);
	if (!ret && v.intval > 500000) {
		v.intval = 500000;
		ret = mt6360_charger_set_aicr(mci, &v);
	}
	if (!ret)
		ret = mt6360_charger_get_ichg(mci, &v);
	if (!ret && v.intval > 500000) {
		v.intval = 500000;
		ret = mt6360_charger_set_ichg(mci, &v);
	}
	if (!ret)
		ret = mt6360_charger_get_cv(mci, &v);
	if (!ret && v.intval > 4340000) {
		v.intval = 4340000;
		ret = mt6360_charger_set_cv(mci, &v);
	}
	return ret;
}

/* A missed measurement must not leave an unmonitored charge in progress. */
static void ossi_timeout(struct work_struct *work)
{
	struct mt6360_chg_info *mci = container_of(to_delayed_work(work),
						 struct mt6360_chg_info, sample_timeout);

	if (ossi_inhibit(mci))
		dev_err_ratelimited(mci->dev, "charge inhibit failed\n");
	else
		dev_warn_ratelimited(mci->dev, "no valid gauge sample, charge inhibited\n");
	power_supply_changed(mci->psy);
}

static int ossi_set_prop(struct power_supply *psy, enum power_supply_property p,
			 const union power_supply_propval *v)
{
	struct mt6360_chg_info *mci = power_supply_get_drvdata(psy);
	int ret;

	if (p != POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR)
		return -EINVAL;
	if (v->intval == POWER_SUPPLY_CHARGE_BEHAVIOUR_INHIBIT_CHARGE)
		return ossi_inhibit(mci);
	if (v->intval != POWER_SUPPLY_CHARGE_BEHAVIOUR_AUTO)
		return -EINVAL;
	ret = ossi_check_limits(mci);
	if (ret) {
		ossi_inhibit(mci);
		return ret;
	}
	mod_delayed_work(system_wq, &mci->sample_timeout, 30 * HZ);
	return 0;
}

static int ossi_get_prop(struct power_supply *psy, enum power_supply_property p,
			 union power_supply_propval *v)
{
	if (p == POWER_SUPPLY_PROP_CURRENT_MAX)
		p = POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT;
	return mt6360_charger_get_property(psy, p, v);
}

/* Android healthd reads current_max, which reflects the live input limit. */
static const enum power_supply_property ossi_usb_props[] = {
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_CHARGE_TYPE,
	POWER_SUPPLY_PROP_CURRENT_MAX,
	POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT,
	POWER_SUPPLY_PROP_INPUT_VOLTAGE_LIMIT,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE,
	POWER_SUPPLY_PROP_PRECHARGE_CURRENT,
	POWER_SUPPLY_PROP_CHARGE_TERM_CURRENT,
	POWER_SUPPLY_PROP_USB_TYPE,
};

static int ossi_register(struct mt6360_chg_info *mci)
{
	struct power_supply_config cfg = { .drv_data = mci };
	int ret;

	mci->psy_desc = mt6360_charger_desc;
	mci->psy_desc.name = "mt6360-usb";
	mci->psy_desc.properties = ossi_usb_props;
	mci->psy_desc.num_properties = ARRAY_SIZE(ossi_usb_props);
	mci->psy_desc.get_property = ossi_get_prop;
	mci->psy_desc.set_property = ossi_set_prop;
	mci->psy_desc.property_is_writeable = NULL;
	mci->psy_usb_type = POWER_SUPPLY_USB_TYPE_UNKNOWN;
	mci->psy = devm_power_supply_register(mci->dev, &mci->psy_desc, &cfg);
	if (IS_ERR(mci->psy))
		return PTR_ERR(mci->psy);
	ret = devm_delayed_work_autocancel(mci->dev, &mci->sample_timeout, ossi_timeout);
	if (ret)
		return ret;
	mod_delayed_work(system_wq, &mci->sample_timeout, 30 * HZ);
	return 0;
}
