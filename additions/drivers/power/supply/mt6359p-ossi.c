// SPDX-License-Identifier: GPL-2.0-only
/* MT6359P + MT6360, PEYM00. No FG reset, RTC or persistent SOC writes. */
#include <linux/devm-helpers.h>
#include <linux/iio/consumer.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>
#include <linux/thermal.h>

#define FULL_UAH 4381200
#define FG_CTRL 0xd0a
#define FG_READY BIT(15)
#define FG_CLEAR BIT(3)
#define FG_READ BIT(0)
#define COLS 6
#define ROWS 100

struct reading {
	int uv, ua, temp, uah, pct, status, online, health;
	bool valid;
};

struct gauge {
	struct device *dev;
	struct regmap *map;
	struct iio_channel *bat, *ntc, *jc;
	struct power_supply *usb, *psy;
	struct delayed_work poll;
	struct mutex lock;
	struct reading last;
	bool initialized;
	u32 prev;
	s64 remaining_nah;
};

static const int ohms[] = {
#include "mt6359p-ossi-ntc.h"
};

static int decode_ntc(int mv, int *temp)
{
	int r, i;

	if (mv <= 0 || mv >= 1500)
		return -ERANGE;
	r = 200000 * mv / (1800 - mv);
	for (i = 1; i < ARRAY_SIZE(ohms); ++i) {
		if (r < ohms[i])
			continue;
		*temp = (i - 41) * 10 + (ohms[i - 1] - r) * 10 /
			(ohms[i - 1] - ohms[i]);
		return 0;
	}
	return -ERANGE;
}

/* Read a coherent snapshot, releasing the latch on every exit. */
static int fg_read(struct regmap *map, int *ua, u32 *car)
{
	unsigned int v, lo, hi, sample;
	int ret, clear, release, wait, finish, raw;

	ret = regmap_set_bits(map, FG_CTRL, FG_READ);
	if (ret)
		return ret;
	ret = regmap_read_poll_timeout(map, FG_CTRL, v, v & FG_READY, 50, 10000);
	if (!ret)
		ret = regmap_read(map, 0xd8a, &sample);
	if (!ret)
		ret = regmap_read(map, 0xd16, &lo);
	if (!ret)
		ret = regmap_read(map, 0xd18, &hi);
	clear = regmap_set_bits(map, FG_CTRL, FG_CLEAR);
	release = regmap_clear_bits(map, FG_CTRL, FG_READ);
	wait = regmap_read_poll_timeout(map, FG_CTRL, v, !(v & FG_READY), 50, 10000);
	finish = regmap_clear_bits(map, FG_CTRL, FG_CLEAR);
	if (ret || clear || release || wait || finish)
		return ret ?: clear ?: release ?: wait ?: finish;
	raw = sample > 32767 ? (int)sample - 65535 : sample;
	/* 610.352 uA/LSB, 5 mOhm sense resistor, board tune 85%. */
	*ua = div_s64((s64)raw * 610352 * 85, 100000);
	*car = (hi << 16) | lo;
	return 0;
}

/* Original 100-row tables use 0.1 mAh discharged and 0.1 mV. */
static int profile(struct device_node *np, int idx, int v)
{
	const __be32 *p;
	char key[32];
	int i, len, x, y, prev_x = 0, prev_y = 0;

	snprintf(key, sizeof(key), "battery0-profile-t%d", idx);
	p = of_get_property(np, key, &len);
	if (!p || len != ROWS * COLS * sizeof(*p) ||
	    be32_to_cpu(p[(ROWS - 1) * COLS]) != FULL_UAH / 100)
		return -EINVAL;
	for (i = 0; i < ROWS; ++i, p += COLS) {
		x = be32_to_cpu(p[0]);
		y = be32_to_cpu(p[1]);
		if (x < prev_x || x > FULL_UAH / 100 || y < 20000 || y > 50000)
			return -EINVAL;
		if (v >= y) {
			if (!i)
				return FULL_UAH;
			return FULL_UAH - prev_x * 100 -
				div_s64((s64)(prev_y - v) * (x - prev_x) * 100, prev_y - y);
		}
		prev_x = x;
		prev_y = y;
	}
	return 0;
}

static int seed(struct gauge *g, struct reading *r)
{
	static const int t[] = { 500, 250, 100, 0, -100 };
	int temp = clamp(r->temp, -100, 500);
	int i, a, b, est, saved = -1, rtc = -1;
	unsigned int info;

	for (i = 1; i < ARRAY_SIZE(t) - 1 && temp < t[i]; i++)
		;
	a = profile(g->dev->of_node, i - 1, r->uv / 100);
	b = profile(g->dev->of_node, i, r->uv / 100);
	if (a < 0 || b < 0)
		return -EINVAL;
	est = b + div_s64((s64)(a - b) * (temp - t[i]), t[i - 1] - t[i]);
	if (!regmap_read(g->map, 0xd9a, &info))
		saved = (info >> 9) & 127;
	/* RTC AL_MTH high byte is the board's spare fg-soc cell. */
	if (!regmap_read(g->map, 0x588 + 0x22, &info))
		rtc = (info >> 8) & 127;
	dev_info(g->dev, "boot %d mV %d deciC, voltage estimate %d%% CON0 %d%% RTC %d%%\n",
		 r->uv / 1000, r->temp, est * 100 / FULL_UAH, saved, rtc);
	if (saved > 0 && saved <= 100 && rtc > 0 && rtc <= 100 &&
	    abs(saved * FULL_UAH / 100 - est) <= FULL_UAH * 15 / 100 &&
	    abs(rtc * FULL_UAH / 100 - est) <= FULL_UAH * 15 / 100)
		est = rtc * FULL_UAH / 100;
	g->remaining_nah = (s64)est * 1000;
	return 0;
}

static int measure(struct gauge *g, struct reading *r)
{
	union power_supply_propval v;
	int ret, raw, mv;
	u32 car;

	ret = iio_read_channel_processed(g->ntc, &mv);
	if (ret < 0)
		return ret;
	ret = decode_ntc(mv, &r->temp);
	if (ret)
		return ret;
	ret = iio_read_channel_raw(g->bat, &raw);
	if (ret < 0)
		return ret;
	r->uv = div_s64((s64)raw * 6300000, 32768);
	if (r->uv < 2500000 || r->uv > 4600000)
		return -ERANGE;
	ret = fg_read(g->map, &r->ua, &car);
	if (ret)
		return ret;
	ret = power_supply_get_property(g->usb, POWER_SUPPLY_PROP_ONLINE, &v);
	if (ret)
		return ret;
	r->online = v.intval;
	ret = power_supply_get_property(g->usb, POWER_SUPPLY_PROP_STATUS, &v);
	if (ret)
		return ret;
	r->status = v.intval;
	if (!g->initialized) {
		ret = seed(g, r);
		if (ret)
			return ret;
		g->initialized = true;
	} else {
		/* 85 nAh/LSB. Unsigned difference preserves rollover. */
		g->remaining_nah += div_s64((s64)(s32)(car - g->prev) * 85 * 85, 100);
		g->remaining_nah = clamp_t(s64, g->remaining_nah, 0, FULL_UAH * 1000LL);
	}
	g->prev = car;
	r->uah = div_s64(g->remaining_nah, 1000);
	r->pct = DIV_ROUND_CLOSEST(r->uah * 100, FULL_UAH);
	r->health = POWER_SUPPLY_HEALTH_GOOD;
	if (r->temp < 100)
		r->health = POWER_SUPPLY_HEALTH_COLD;
	else if (r->temp >= 450)
		r->health = POWER_SUPPLY_HEALTH_OVERHEAT;
	else if (r->uv > 4350000)
		r->health = POWER_SUPPLY_HEALTH_OVERVOLTAGE;
	r->valid = true;
	return 0;
}

static int refresh(struct gauge *g)
{
	struct reading r = {};
	union power_supply_propval cmd;
	int ret, err;
	bool changed;

	ret = measure(g, &r);
	cmd.intval = ret || r.health != POWER_SUPPLY_HEALTH_GOOD ?
		POWER_SUPPLY_CHARGE_BEHAVIOUR_INHIBIT_CHARGE : POWER_SUPPLY_CHARGE_BEHAVIOUR_AUTO;
	err = power_supply_set_property(g->usb, POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR, &cmd);
	if (err)
		r.health = POWER_SUPPLY_HEALTH_UNSPEC_FAILURE;
	if (ret || err)
		dev_err_ratelimited(g->dev, "sample %d protection %d\n", ret, err);
	mutex_lock(&g->lock);
	changed = g->last.online != r.online || g->last.valid != r.valid ||
		g->last.status != r.status || g->last.pct != r.pct ||
		g->last.health != r.health || g->last.temp / 10 != r.temp / 10;
	g->last = r;
	mutex_unlock(&g->lock);
	if (changed && g->psy) {
		power_supply_changed(g->usb);
		power_supply_changed(g->psy);
	}
	return ret ?: err;
}

static void poll_gauge(struct work_struct *work)
{
	struct gauge *g = container_of(to_delayed_work(work), struct gauge, poll);

	refresh(g);
	schedule_delayed_work(&g->poll, 5 * HZ);
}

#define PROP(x) POWER_SUPPLY_PROP_##x
static enum power_supply_property props[] = {
	PROP(PRESENT), PROP(STATUS), PROP(HEALTH), PROP(TECHNOLOGY), PROP(CAPACITY),
	PROP(VOLTAGE_NOW), PROP(CURRENT_NOW), PROP(TEMP), PROP(CHARGE_COUNTER),
	PROP(CHARGE_FULL_DESIGN), PROP(CHARGE_FULL),
};

static int get_prop(struct power_supply *psy, enum power_supply_property p,
		    union power_supply_propval *v)
{
	struct gauge *g = power_supply_get_drvdata(psy);
	struct reading r;

	mutex_lock(&g->lock);
	r = g->last;
	mutex_unlock(&g->lock);
	if (!r.valid && p != PROP(HEALTH) && p != PROP(STATUS))
		return -ENODATA;
	switch (p) {
	case PROP(PRESENT): v->intval = 1; break;
	case PROP(HEALTH): v->intval = r.valid ? r.health : POWER_SUPPLY_HEALTH_UNKNOWN; break;
	case PROP(STATUS): v->intval = r.valid ? r.status : POWER_SUPPLY_STATUS_UNKNOWN; break;
	case PROP(TECHNOLOGY): v->intval = POWER_SUPPLY_TECHNOLOGY_LION; break;
	case PROP(CAPACITY): v->intval = r.pct; break;
	case PROP(VOLTAGE_NOW): v->intval = r.uv; break;
	case PROP(CURRENT_NOW): v->intval = r.ua; break;
	case PROP(TEMP): v->intval = r.temp; break;
	case PROP(CHARGE_COUNTER): v->intval = r.uah; break;
	case PROP(CHARGE_FULL_DESIGN):
	case PROP(CHARGE_FULL): v->intval = FULL_UAH; break;
	default: return -EINVAL;
	}
	return 0;
}

static const struct power_supply_desc desc = {
	.name = "battery", .type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = props, .num_properties = ARRAY_SIZE(props), .get_property = get_prop,
};

static void put_usb(void *usb)
{
	power_supply_put(usb);
}

static int read_sensor(struct thermal_zone_device *tz, int *temp)
{
	struct gauge *g = thermal_zone_device_priv(tz);
	union power_supply_propval v;
	int ret, raw;

	if (!strcmp(thermal_zone_device_type(tz), "mtktsbattery")) {
		ret = power_supply_get_property(g->psy, POWER_SUPPLY_PROP_TEMP, &v);
		if (ret)
			return ret;
		*temp = v.intval * 100;
	} else {
		ret = iio_read_channel_raw(g->jc, &raw);
		if (ret < 0)
			return ret;
		/* Vendor MT6360 TEMP_JC = (raw * 105 - 8000) / 100 C. */
		if (raw < 39 || raw > 220)
			return -ERANGE;
		*temp = raw * 1050 - 80000;
	}
	return 0;
}

static const struct thermal_zone_device_ops ops = { .get_temp = read_sensor };


static void unregister_zone(void *tz)
{
	thermal_zone_device_unregister(tz);
}

static int add_sensor(struct gauge *g, const char *name)
{
	struct thermal_zone_device *tz;
	int ret;

	tz = thermal_tripless_zone_device_register(name, g, &ops, NULL);
	if (IS_ERR(tz))
		return PTR_ERR(tz);
	ret = devm_add_action_or_reset(g->dev, unregister_zone, tz);
	if (ret)
		return ret;
	return thermal_zone_device_enable(tz);
}

static void register_sensors(struct gauge *g)
{
	struct device_node *np;
	int ret;

	ret = add_sensor(g, "mtktsbattery");
	if (ret)
		dev_warn(g->dev, "battery HAL zone %d\n", ret);
	np = of_find_compatible_node(NULL, NULL, "mediatek,mt6360-chg");
	if (!np)
		return;
	g->jc = devm_fwnode_iio_channel_get_by_name(g->dev, of_fwnode_handle(np), "TEMP_JC");
	of_node_put(np);
	if (IS_ERR(g->jc)) {
		dev_warn(g->dev, "junction ADC %ld\n", PTR_ERR(g->jc));
		return;
	}
	ret = add_sensor(g, "mtktscharger");
	if (ret)
		dev_warn(g->dev, "charger thermal zone %d\n", ret);
}

static int gauge_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct power_supply_config cfg = {};
	struct gauge *g;
	u32 val;
	int ret;

	if (!of_machine_is_compatible("oplus,ossi") ||
	    of_property_read_u32(dev->of_node, "r-fg-value", &val) || val != 5 ||
	    of_property_read_u32(dev->of_node, "car-tune-value", &val) || val != 85)
		return -ENODEV;
	g = devm_kzalloc(dev, sizeof(*g), GFP_KERNEL);
	if (!g)
		return -ENOMEM;
	g->dev = dev;
	mutex_init(&g->lock);
	g->map = dev_get_regmap(dev->parent->parent, NULL);
	if (!g->map)
		return -ENODEV;
	g->bat = devm_iio_channel_get(dev, "pmic_battery_voltage");
	if (IS_ERR(g->bat))
		return dev_err_probe(dev, PTR_ERR(g->bat), "VBAT channel\n");
	g->ntc = devm_iio_channel_get(dev, "subboard-ntc");
	if (IS_ERR(g->ntc))
		return dev_err_probe(dev, PTR_ERR(g->ntc), "NTC channel\n");
	g->usb = power_supply_get_by_name("mt6360-usb");
	if (!g->usb)
		return dev_err_probe(dev, -EPROBE_DEFER, "MT6360 supply\n");
	ret = devm_add_action_or_reset(dev, put_usb, g->usb);
	if (ret)
		return ret;
	ret = refresh(g);
	if (ret)
		return dev_err_probe(dev, ret, "initial gauge sample\n");
	cfg.drv_data = g;
	cfg.fwnode = dev_fwnode(dev);
	g->psy = devm_power_supply_register(dev, &desc, &cfg);
	if (IS_ERR(g->psy))
		return PTR_ERR(g->psy);
	register_sensors(g);
	ret = devm_delayed_work_autocancel(dev, &g->poll, poll_gauge);
	if (ret)
		return ret;
	schedule_delayed_work(&g->poll, 5 * HZ);
	return 0;
}

static const struct of_device_id id[] = {
	{ .compatible = "mediatek,mt6359p-gauge" }, {}
};
MODULE_DEVICE_TABLE(of, id);
static struct platform_driver ossi_gauge_driver = {
	.probe = gauge_probe,
	.driver = { .name = "mt6359p-ossi", .of_match_table = id },
};
module_platform_driver(ossi_gauge_driver);
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("IIO_CONSUMER");
