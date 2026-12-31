/* SPDX-License-Identifier: GPL-2.0 */
#include "ossi-reset.h"
#include <linux/reboot.h>

static int ossi_rtc_wait(struct regmap *map);
#include "ossi-rtc.h"

static int ossi_rtc_wait(struct regmap *map)
{
	unsigned int val;

	return regmap_read_poll_timeout(map, OSSI_RTC_BBPU, val,
					!(val & BIT(6)), 20, 100000);
}

static bool ossi_use_rtc __ro_after_init;
static int __init ossi_rtc_setup(char *val)
{
	ossi_use_rtc = !strcmp(val, "1");
	return 1;
}
__setup("ossi_rtc_recovery=", ossi_rtc_setup);

struct ossi_reboot {
	struct notifier_block nb;
	struct pmic_wrapper *bus;
};

static int ossi_reboot_notify(struct notifier_block *nb, unsigned long event, void *cmd)
{
	struct ossi_reboot *ctx = container_of(nb, struct ossi_reboot, nb);
	struct pmic_wrapper *bus = ctx->bus;
	unsigned int state;
	int ret;

	if (event != SYS_RESTART || !cmd || strcmp(cmd, "recovery"))
		return NOTIFY_DONE;
	ret = ossi_reset_check(bus->regmap, &state);
	if (!ret)
		ret = ossi_rtc_request(bus->regmap);
	if (ret)
		dev_err(bus->dev, "ossi: RTC recovery request failed (%d)\n", ret);
	else
		dev_info(bus->dev, "ossi: RTC recovery request verified\n");
	return NOTIFY_DONE;
}

static ssize_t ossi_reset_config_show(struct device *dev,
				      struct device_attribute *attr, char *buf)
{
	struct pmic_wrapper *bus = dev_get_drvdata(dev);
	unsigned int state;
	int ret = ossi_reset_check(bus->regmap, &state);

	if (ret && ret != -ERANGE)
		return ret;
	return sysfs_emit(buf, "STRUP_CON12[15:12]=0x%x two_key_8s=%u\n",
			  state >> 12, !ret);
}
static DEVICE_ATTR_RO(ossi_reset_config);

static struct attribute *ossi_reset_attrs[] = {
	&dev_attr_ossi_reset_config.attr,
	NULL,
};
static const struct attribute_group ossi_reset_group = { .attrs = ossi_reset_attrs };

static int ossi_reset_prepare(struct pmic_wrapper *bus)
{
	struct device_node *pmic, *keys;
	u32 mode, delay;
	int ret = -EINVAL;

	if (!of_machine_is_compatible("oplus,ossi") ||
	    !of_machine_is_compatible("oplus,21061"))
		return 0;
	if (bus->master != &pwrap_mt6885 || bus->slave != &pmic_mt6359p)
		return -ENODEV;

	pmic = of_get_compatible_child(bus->dev->of_node, "mediatek,mt6359p");
	if (!pmic)
		return -ENODEV;
	keys = of_get_compatible_child(pmic, "mediatek,mt6359p-keys");
	if (of_device_is_available(pmic) && keys && of_device_is_available(keys) &&
	    !of_property_read_u32(keys, "mediatek,long-press-mode", &mode) &&
	    !of_property_read_u32(keys, "power-off-time-sec", &delay) &&
	    mode == 2 && !delay)
		ret = ossi_reset_arm(bus->regmap);
	of_node_put(keys);
	of_node_put(pmic);
	if (ret)
		return ret;

	dev_info(bus->dev, "ossi: MT6359P two-key reset readback OK (8s) before MFD\n");
	ret = devm_device_add_group(bus->dev, &ossi_reset_group);
	/* A13 loads a key-only MFD module. The board still owns RTC recovery. */
	if (!ret && ossi_use_rtc && !IS_BUILTIN(CONFIG_MFD_MT6397)) {
		struct ossi_reboot *ctx = devm_kzalloc(bus->dev, sizeof(*ctx), GFP_KERNEL);

		if (!ctx)
			return -ENOMEM;
		ctx->bus = bus;
		ctx->nb.notifier_call = ossi_reboot_notify;
		ret = devm_register_reboot_notifier(bus->dev, &ctx->nb);
	}
	return ret;
}
