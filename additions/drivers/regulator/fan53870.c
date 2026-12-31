// SPDX-License-Identifier: GPL-2.0-only
/*
 * FAN53870 LDO3 switch regulator driver
 */

#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/regmap.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/of_regulator.h>

#define FAN53870_REG_ID		0x00
#define FAN53870_REG_ENABLE	0x03
#define FAN53870_REG_SEL	0x06
#define FAN53870_LDO3_ENABLE	BIT(2)

static const struct regulator_ops fan53870_ops = {
	.enable = regulator_enable_regmap,
	.disable = regulator_disable_regmap,
	.is_enabled = regulator_is_enabled_regmap,
};

static const struct regulator_desc fan53870_desc = {
	.name = "fan53870-ldo3",
	.type = REGULATOR_VOLTAGE,
	.owner = THIS_MODULE,
	.ops = &fan53870_ops,
	.enable_reg = FAN53870_REG_ENABLE,
	.enable_mask = FAN53870_LDO3_ENABLE,
};

static const struct regmap_config fan53870_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = 0x0e,
};

static int fan53870_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct regulator_config config = {};
	struct regulator_dev *rdev;
	struct regmap *regmap;
	unsigned int val;
	int ret;

	regmap = devm_regmap_init_i2c(client, &fan53870_regmap_config);
	if (IS_ERR(regmap))
		return PTR_ERR(regmap);

	ret = regmap_read(regmap, FAN53870_REG_ID, &val);
	if (ret)
		return ret;
	if (val != 1)
		return dev_err_probe(dev, -ENODEV, "unexpected chip ID %#x\n", val);

	ret = regmap_read(regmap, FAN53870_REG_SEL, &val);
	if (ret)
		return ret;
	if (val != 0x10 && val != 0x11)
		return dev_err_probe(dev, -ENODEV, "unsupported LDO3 selection %#x\n", val);

	config.dev = dev;
	config.regmap = regmap;
	config.of_node = dev->of_node;
	config.init_data = of_get_regulator_init_data(dev, dev->of_node, &fan53870_desc);
	if (!config.init_data)
		return -ENOMEM;

	rdev = devm_regulator_register(dev, &fan53870_desc, &config);
	if (IS_ERR(rdev))
		return dev_err_probe(dev, PTR_ERR(rdev), "failed to register regulator\n");

	return 0;
}

static const struct of_device_id fan53870_of_match[] = {
	{ .compatible = "onnn,fan53870-ldo3" },
	{ }
};
MODULE_DEVICE_TABLE(of, fan53870_of_match);

static struct i2c_driver fan53870_driver = {
	.driver = {
		.name = "fan53870-ldo3",
		.of_match_table = fan53870_of_match,
	},
	.probe = fan53870_probe,
};
module_i2c_driver(fan53870_driver);

MODULE_DESCRIPTION("FAN53870 LDO3 regulator driver");
MODULE_LICENSE("GPL");
