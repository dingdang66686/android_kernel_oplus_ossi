// SPDX-License-Identifier: GPL-2.0-only
/* Expose MT6359P connectivity, audio, VSRAM_OTHERS and read-only VUSB.
 * The boot loader owns VS1/VS2,
 * the UFS supply and every unrelated regulator on this board.
 */
static int mt6359p_vsram_sel(struct regmap *regmap)
{
	unsigned int con0, mon, elr, vosel1;
	int ret;

	ret = regmap_read(regmap, MT6359P_LDO_VSRAM_OTHERS_CON0, &con0);
	if (ret)
		return ret;
	ret = regmap_read(regmap, MT6359P_LDO_VSRAM_OTHERS_MON, &mon);
	if (ret)
		return ret;
	ret = regmap_read(regmap, MT6359P_LDO_VSRAM_OTHERS_ELR, &elr);
	if (ret)
		return ret;
	ret = regmap_read(regmap, MT6359P_LDO_VSRAM_OTHERS_VOSEL1, &vosel1);
	if (ret)
		return ret;
	if (!(con0 & BIT(0)) || !(mon & BIT(0)))
		return -EINVAL;
	elr &= MT6359_RG_LDO_VSRAM_OTHERS_VOSEL_MASK;
	if (((vosel1 >> 8) & MT6359_DA_VSRAM_OTHERS_VOSEL_MASK) != elr)
		return -EIO;
	return elr;
}

static int mt6359p_vsram_others_get_voltage_sel(struct regulator_dev *rdev)
{
	return mt6359p_vsram_sel(rdev_get_regmap(rdev));
}

static int mt6359p_vsram_others_set_voltage_sel(struct regulator_dev *rdev, unsigned int sel)
{
	unsigned int actual;
	int ret;

	/* Keep the SSHUB request intact and preserve the 750 mV SRAM floor. */
	if (sel < 40 || sel > 48)
		return -EINVAL;
	ret = regulator_set_voltage_sel_regmap(rdev, sel);
	if (ret)
		return ret;

	return regmap_read_poll_timeout(rdev->regmap, MT6359P_LDO_VSRAM_OTHERS_VOSEL1,
					actual, ((actual >> 8) & 0x7f) == sel, 2, 300);
}

static const struct regulator_ops mt6359p_vsram_others_ops = {
	.list_voltage = regulator_list_voltage_linear,
	.map_voltage = regulator_map_voltage_linear,
	.is_enabled = regulator_is_enabled_regmap,
	.get_voltage_sel = mt6359p_vsram_others_get_voltage_sel,
	.set_voltage_sel = mt6359p_vsram_others_set_voltage_sel,
};

static const struct regulator_ops mt6359p_vusb_ops = {
	.is_enabled = regulator_is_enabled_regmap,
	.get_status = mt6359_get_status,
};

static int ossi_mt6359p_vusb(struct device *dev, struct mt6397_chip *chip)
{
	struct device_node *usb __free(device_node) =
		of_find_compatible_node(NULL, NULL, "mediatek,mtu3");
	struct device_node *node __free(device_node) = NULL;
	const struct mt6359_regulator_info *info =
		&mt6359p_regulators[MT6359_ID_VUSB];
	struct regulator_config cfg = { .dev = chip->dev, .regmap = chip->regmap };
	struct regulator_desc *desc;
	struct regulator_init_data *init;
	struct regulator_dev *rdev;
	unsigned int val;
	int ret;

	if (!usb || !of_find_property(usb, "vusb33-supply", NULL))
		return 0;
	node = of_parse_phandle(usb, "vusb33-supply", 0);
	if (!node || !node->parent ||
	    !of_node_name_eq(node, "ldo-vusb") ||
	    !of_node_name_eq(node->parent, "mt6359pregulator") ||
	    node->parent->parent != chip->dev->of_node)
		return -EINVAL;
	desc = devm_kmemdup(dev, &info->desc, sizeof(*desc), GFP_KERNEL);
	if (!desc)
		return -ENOMEM;
	ret = regmap_read(chip->regmap, desc->enable_reg, &val);
	if (ret)
		return ret;
	if (!(val & desc->enable_mask))
		return -EINVAL;
	ret = regmap_read(chip->regmap, info->status_reg, &val);
	if (ret)
		return ret;
	if (!(val & info->qi))
		return -EINVAL;
	init = of_get_regulator_init_data(dev, node, desc);
	if (!init || !init->constraints.always_on ||
	    init->constraints.min_uV != 3000000 ||
	    init->constraints.max_uV != 3000000 ||
	    desc->fixed_uV != 3000000)
		return -EINVAL;
	init->constraints.apply_uV = false;
	desc->supply_name = NULL;
	desc->of_match = NULL;
	desc->regulators_node = NULL;
	desc->ops = &mt6359p_vusb_ops;
	cfg.init_data = init;
	cfg.of_node = node;
	cfg.driver_data = (void *)info;
	rdev = devm_regulator_register(dev, desc, &cfg);
	if (IS_ERR(rdev))
		return dev_err_probe(dev, PTR_ERR(rdev), "register VUSB\n");
	dev_info(dev, "VUSB 3000000 uV read-only\n");
	return 0;
}

/* Keep VAUD18 on if firmware already owns it. Otherwise DAPM votes for it. */
static int ossi_mt6359p_audio(struct device *dev, struct mt6397_chip *chip)
{
	const struct mt6359_regulator_info *info = &mt6359p_regulators[MT6359_ID_VAUD18];
	struct device_node *bank __free(device_node) =
		of_get_child_by_name(chip->dev->of_node, "mt6359pregulator");
	struct device_node *node __free(device_node) =
		of_get_child_by_name(bank, "ldo-vaud18");
	struct regulator_config cfg = {
		.dev = chip->dev, .regmap = chip->regmap, .of_node = node,
		.driver_data = (void *)info,
	};
	struct regulator_desc *desc;
	struct regulator_init_data *init;
	unsigned int val;
	int ret;

	if (!node)
		return -ENODEV;
	desc = devm_kmemdup(dev, &info->desc, sizeof(*desc), GFP_KERNEL);
	if (!desc)
		return -ENOMEM;
	ret = regmap_read(chip->regmap, desc->enable_reg, &val);
	if (ret)
		return ret;
	desc->of_match = NULL;
	desc->supply_name = NULL;
	init = of_get_regulator_init_data(dev, node, desc);
	if (!init)
		return -EINVAL;
	init->constraints.apply_uV = false;
	if (val & desc->enable_mask)
		init->constraints.always_on = true;
	cfg.init_data = init;
	return PTR_ERR_OR_ZERO(devm_regulator_register(dev, desc, &cfg));
}

static int ossi_mt6359p_vcn(struct device *dev, struct mt6397_chip *chip)
{
	static const int ids[] = {
		MT6359_ID_VCN13, MT6359_ID_VCN18,
		MT6359_ID_VCN33_1, MT6359_ID_VCN33_2, MT6359_ID_VCAMIO,
	};
	struct device_node *bank __free(device_node) =
		of_get_child_by_name(chip->dev->of_node, "regulators");
	struct regulator_config cfg = { .dev = chip->dev, .regmap = chip->regmap };
	unsigned int val, target, actual;
	int i, ret;

	if (!bank)
		return -ENODEV;

	/* The shared VS2 rail is not controlled by this board driver. */
	ret = regmap_read(chip->regmap, MT6359_RG_BUCK_VS2_VOSEL_ADDR, &target);
	if (ret)
		return ret;
	ret = regmap_read(chip->regmap, MT6359_DA_VS2_VOSEL_ADDR, &actual);
	if (ret)
		return ret;
	dev_info(dev, "VS2 target=%#x actual=%#x (read only)\n",
		 (unsigned int)(target & MT6359_RG_BUCK_VS2_VOSEL_MASK),
		 (unsigned int)(actual & MT6359_DA_VS2_VOSEL_MASK));

	/* The tree driver normally consolidates Wi-Fi and Bluetooth enables
	 * by writing both gates at probe. Refuse a live secondary vote instead.
	 */
	for (i = 0; i < ARRAY_SIZE(vcn33_regs[1]); i++) {
		const struct mt6359_vcn33_regs *gate = &vcn33_regs[1][i];

		ret = regmap_read(chip->regmap, gate->wifi_en_reg, &val);
		if (ret)
			return ret;
		if (val & gate->wifi_en_mask)
			return dev_err_probe(dev, -EBUSY, "VCN33_%d Wi-Fi gate already enabled\n", i + 1);
	}

	for (i = 0; i < ARRAY_SIZE(ids); i++) {
		const struct mt6359_regulator_info *info = &mt6359p_regulators[ids[i]];
		struct device_node *node __free(device_node) =
			of_get_child_by_name(bank, info->desc.of_match);
		struct regulator_desc *desc;
		struct regulator_dev *rdev;
		struct regulator_init_data *init;

		if (!node && ids[i] == MT6359_ID_VCAMIO)
			continue;
		if (!node)
			return -ENODEV;
		desc = devm_kmemdup(dev, &info->desc, sizeof(*desc), GFP_KERNEL);
		if (!desc)
			return -ENOMEM;
		ret = regmap_read(chip->regmap, desc->enable_reg, &val);
		if (ret)
			return ret;
		if ((val & desc->enable_mask) && ids[i] != MT6359_ID_VCAMIO)
			return dev_err_probe(dev, -EBUSY, "%s already enabled\n", desc->name);
		init = of_get_regulator_init_data(dev, node, desc);
		if (!init || init->constraints.boot_on ||
		    init->constraints.always_on)
			return -EINVAL;
		if (ids[i] == MT6359_ID_VCAMIO && (val & desc->enable_mask))
			init->constraints.always_on = true;
		/* Preserve voltage selectors until a consumer requests power. */
		init->constraints.apply_uV = false;
		cfg.init_data = init;
		cfg.of_node = node;
		cfg.driver_data = (void *)info;
		desc->of_match = NULL;
		desc->supply_name = NULL;
		rdev = devm_regulator_register(dev, desc, &cfg);
		if (IS_ERR(rdev))
			return dev_err_probe(dev, PTR_ERR(rdev), "register %s\n", desc->name);
	}

	{
		struct device_node *node __free(device_node) =
			of_get_child_by_name(bank, "ldo_vsram_others");

		if (node) {
			const struct mt6359_regulator_info *info =
				&mt6359p_regulators[MT6359_ID_VSRAM_OTHERS];
			struct regulator_desc *desc;
			struct regulator_init_data *init;
			struct regulator_dev *rdev;
			int ret;

			desc = devm_kmemdup(dev, &info->desc, sizeof(*desc), GFP_KERNEL);
			if (!desc)
				return -ENOMEM;
			init = of_get_regulator_init_data(dev, node, desc);
			if (!init || !init->constraints.boot_on ||
			    !init->constraints.always_on)
				return -EINVAL;
			init->constraints.apply_uV = false;
			ret = mt6359p_vsram_sel(chip->regmap);
			if (ret < 0)
				return ret;
			if (ret != 0x28)
				return -EINVAL;
			desc->supply_name = NULL;
			desc->of_match = NULL;
			desc->of_map_mode = NULL;
			desc->ops = &mt6359p_vsram_others_ops;
			cfg.init_data = init;
			cfg.of_node = node;
			cfg.driver_data = NULL;
			rdev = devm_regulator_register(dev, desc, &cfg);
			if (IS_ERR(rdev))
				return dev_err_probe(dev, PTR_ERR(rdev),
						     "register %s\n", desc->name);
		}
	}
	dev_info(dev, "MT6359P VCN13/18/33_1/33_2 registered with gates off\n");
	ret = ossi_mt6359p_vusb(dev, chip);
	if (ret)
		return ret;
	ret = ossi_mt6359p_audio(dev, chip);
	if (ret)
		dev_warn(dev, "VAUD18 unavailable: %d\n", ret);
	return 0;
}
