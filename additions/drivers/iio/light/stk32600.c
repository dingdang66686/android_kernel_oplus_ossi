// SPDX-License-Identifier: GPL-2.0-only
/* Sensortek STK32600, direct light reads and proximity thresholds. */
#include <linux/i2c.h>
#include <linux/iio/iio.h>
#include <linux/iio/events.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/regmap.h>

#define STK_STATE	0x00
#define STK_ALSCTRL	0x02
#define STK_INT		0x04
#define STK_HIGH	0x06
#define STK_LOW		0x08
#define STK_FLAG	0x10
#define STK_PS_DATA	0x11
#define STK_ALS_DATA	0x13
#define STK_ID		0x3e
#define STK_GAINCTRL	0x4e
#define STK_RUN		0x5f

struct stk32600 {
	struct regmap *map;
	struct device *dev;
	bool events;
	unsigned int gain;
	struct mutex lock; /* Both channels share the converter state. */
};

/* Direct-read settings from the MT6893 SCP, with interrupts masked. */
static const struct reg_sequence stk32600_config[] = {
	{ 0x01, 0x35 }, { 0x02, 0x23 }, { 0x03, 0x20 },
	{ 0x04, 0x00 }, { 0x05, 0x2f }, { 0x4e, 0x20 },
	{ 0x46, 0x20 }, { 0x45, 0x20 }, { 0x60, 0x04 },
};

static const struct iio_event_spec stk32600_events[] = {
	{ .type = IIO_EV_TYPE_THRESH, .dir = IIO_EV_DIR_EITHER,
	  .mask_separate = BIT(IIO_EV_INFO_ENABLE) },
	{ .type = IIO_EV_TYPE_THRESH, .dir = IIO_EV_DIR_RISING,
	  .mask_separate = BIT(IIO_EV_INFO_VALUE) },
	{ .type = IIO_EV_TYPE_THRESH, .dir = IIO_EV_DIR_FALLING,
	  .mask_separate = BIT(IIO_EV_INFO_VALUE) },
};

static const struct iio_chan_spec stk32600_channels[] = {
	{ .type = IIO_LIGHT, .address = STK_ALS_DATA,
	  .info_mask_separate = BIT(IIO_CHAN_INFO_RAW) },
	{ .type = IIO_PROXIMITY, .address = STK_PS_DATA,
	  .event_spec = stk32600_events, .num_event_specs = ARRAY_SIZE(stk32600_events),
	  .info_mask_separate = BIT(IIO_CHAN_INFO_RAW) },
};

static int stk32600_stop(struct regmap *map)
{
	int ret, clear;

	ret = regmap_write(map, STK_STATE, 0);
	clear = regmap_clear_bits(map, STK_RUN, BIT(0));
	return ret ?: clear;
}

static int stk32600_set_events(struct stk32600 *data, bool enable)
{
	struct regmap *map = data->map;
	int ret, stop;

	if (enable) {
		ret = regmap_write(map, STK_INT, BIT(0));
		if (!ret)
			ret = regmap_write(map, STK_STATE, BIT(0) | BIT(2));
		if (!ret)
			ret = regmap_set_bits(map, STK_RUN, BIT(0));
		if (!ret) {
			data->events = true;
			return 0;
		}
	} else {
		ret = 0;
	}

	data->events = false;
	stop = regmap_write(map, STK_INT, 0);
	ret = ret ?: stop;
	stop = stk32600_stop(map);
	return ret ?: stop;
}

static int stk32600_read_event_config(struct iio_dev *indio_dev,
				      const struct iio_chan_spec *chan,
				      enum iio_event_type type,
				      enum iio_event_direction dir)
{
	struct stk32600 *data = iio_priv(indio_dev);

	guard(mutex)(&data->lock);
	return data->events;
}

static int stk32600_write_event_config(struct iio_dev *indio_dev,
				       const struct iio_chan_spec *chan,
				       enum iio_event_type type,
				       enum iio_event_direction dir, bool state)
{
	struct stk32600 *data = iio_priv(indio_dev);

	guard(mutex)(&data->lock);
	if (state == data->events)
		return 0;
	return stk32600_set_events(data, state);
}

static int stk32600_read_event_value(struct iio_dev *indio_dev,
				     const struct iio_chan_spec *chan,
				     enum iio_event_type type,
				     enum iio_event_direction dir,
				     enum iio_event_info info, int *val, int *val2)
{
	struct stk32600 *data = iio_priv(indio_dev);
	unsigned int reg = dir == IIO_EV_DIR_RISING ? STK_HIGH : STK_LOW;
	__be16 raw;
	int ret;

	guard(mutex)(&data->lock);
	ret = regmap_bulk_read(data->map, reg, &raw, sizeof(raw));
	if (ret)
		return ret;
	*val = be16_to_cpu(raw);
	return IIO_VAL_INT;
}

static int stk32600_write_event_value(struct iio_dev *indio_dev,
				      const struct iio_chan_spec *chan,
				      enum iio_event_type type,
				      enum iio_event_direction dir,
				      enum iio_event_info info, int val, int val2)
{
	struct stk32600 *data = iio_priv(indio_dev);
	unsigned int reg = dir == IIO_EV_DIR_RISING ? STK_HIGH : STK_LOW;
	__be16 raw = cpu_to_be16(val);

	if (val < 0 || val > U16_MAX || val2)
		return -EINVAL;
	guard(mutex)(&data->lock);
	if (data->events)
		return -EBUSY;
	return regmap_bulk_write(data->map, reg, &raw, sizeof(raw));
}

static irqreturn_t stk32600_irq(int irq, void *arg)
{
	struct iio_dev *indio_dev = arg;
	struct stk32600 *data = iio_priv(indio_dev);
	s64 ts = iio_get_time_ns(indio_dev);
	unsigned int flag;
	enum iio_event_direction dir;

	guard(mutex)(&data->lock);
	if (regmap_read(data->map, STK_FLAG, &flag) || !(flag & BIT(4)))
		return IRQ_HANDLED;
	if (regmap_write(data->map, STK_FLAG, flag & ~BIT(4)))
		dev_err_ratelimited(data->dev, "cannot acknowledge PS interrupt\n");
	if (data->events) {
		pm_wakeup_event(data->dev, 500);
		dir = flag & BIT(0) ? IIO_EV_DIR_FALLING : IIO_EV_DIR_RISING;
		iio_push_event(indio_dev, IIO_UNMOD_EVENT_CODE(IIO_PROXIMITY, 0,
			       IIO_EV_TYPE_THRESH, dir), ts);
	}
	return IRQ_HANDLED;
}

static void stk32600_shutdown(void *arg)
{
	struct stk32600 *data = arg;

	guard(mutex)(&data->lock);
	stk32600_set_events(data, false);
}

/* PEYM00 SCP RV33_A stk32600_set_als_gain (0x16744c). Keep the 0x03
 * integration time and set both channels while ALS is idle. Direct reads
 * don't use a FIFO. Mark a partial write unknown so the next read repairs it.
 */
static int stk32600_set_gain(struct stk32600 *data, unsigned int gain)
{
	u8 bits = gain == 16 ? 0x20 : 0;
	int ret;

	data->gain = 0;
	ret = regmap_write(data->map, STK_ALSCTRL, bits | 0x03);
	if (!ret)
		ret = regmap_write(data->map, STK_GAINCTRL, bits);
	if (!ret)
		data->gain = gain;
	return ret;
}

static int stk32600_sample(struct stk32600 *data, bool als, __be16 raw[5])
{
	struct regmap *map = data->map;
	unsigned int ready = als ? BIT(7) : BIT(6);
	unsigned int flag;
	int ret, stop;

	/* Enable the wait interval when proximity runs alone. */
	if (data->events)
		ret = als ? regmap_write(map, STK_STATE, BIT(0) | BIT(1)) : 0;
	else
		ret = regmap_write(map, STK_STATE, als ? BIT(1) : BIT(0) | BIT(2));
	if (!ret && !data->events)
		ret = regmap_set_bits(map, STK_RUN, BIT(0));
	if (!ret)
		ret = regmap_read_poll_timeout(map, STK_FLAG, flag, flag & ready,
					       5000, 150000);
	if (!ret)
		ret = regmap_bulk_read(map, als ? STK_ALS_DATA : STK_PS_DATA,
				       raw, (als ? 5 : 1) * sizeof(*raw));

	if (data->events) {
		stop = als ? regmap_write(map, STK_STATE, BIT(0) | BIT(2)) : 0;
	} else {
		stop = stk32600_stop(map);
		if (stop)
			stk32600_stop(map);
	}
	return ret ?: stop;
}

static int stk32600_read_raw(struct iio_dev *indio_dev,
			     const struct iio_chan_spec *chan,
			     int *val, int *val2, long mask)
{
	struct stk32600 *data = iio_priv(indio_dev);
	bool als = chan->type == IIO_LIGHT;
	unsigned int peak, gain;
	__be16 raw[5];
	int ret;

	if (mask != IIO_CHAN_INFO_RAW)
		return -EINVAL;

	guard(mutex)(&data->lock);
	if (als && !data->gain) {
		ret = stk32600_set_gain(data, 16);
		if (ret)
			return ret;
	}
	ret = stk32600_sample(data, als, raw);
	if (ret)
		return ret;
	if (!als) {
		*val = be16_to_cpu(raw[0]);
		return IIO_VAL_INT;
	}

	/* SCP stk32600_als_auto_gain (0x167746): use ALS and C2. Preserve
	 * the calibrated 16x indoor range; only switch to 1x near clipping.
	 * Re-sample once on a range change rather than scaling the old frame.
	 */
	peak = max(be16_to_cpu(raw[0]), be16_to_cpu(raw[4]));
	gain = peak > 65000 ? 1 : peak < 3000 ? 16 : data->gain;
	if (gain != data->gain) {
		ret = stk32600_set_gain(data, gain);
		if (ret)
			return ret;
		ret = stk32600_sample(data, true, raw);
		if (ret)
			return ret;
	}
	*val = be16_to_cpu(raw[0]) * (16 / data->gain);
	return IIO_VAL_INT;
}

static const struct iio_info stk32600_info = {
	.read_raw = stk32600_read_raw,
	.read_event_config = stk32600_read_event_config,
	.write_event_config = stk32600_write_event_config,
	.read_event_value = stk32600_read_event_value,
	.write_event_value = stk32600_write_event_value,
};

static const struct regmap_config stk32600_regmap = {
	.reg_bits = 8,
	.val_bits = 8,
};

static int stk32600_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct iio_dev *indio_dev;
	struct stk32600 *data;
	unsigned int state;
	u8 id[2];
	int ret;

	indio_dev = devm_iio_device_alloc(dev, sizeof(*data));
	if (!indio_dev)
		return -ENOMEM;
	data = iio_priv(indio_dev);
	data->dev = dev;
	mutex_init(&data->lock);
	data->map = devm_regmap_init_i2c(client, &stk32600_regmap);
	if (IS_ERR(data->map))
		return PTR_ERR(data->map);

	ret = regmap_bulk_read(data->map, STK_ID, id, sizeof(id));
	if (ret)
		return ret;
	if (id[0] != 0x21 || id[1] != 0)
		return -ENODEV;

	ret = regmap_read(data->map, STK_STATE, &state);
	if (ret || state)
		return ret ?: -EBUSY;
	ret = regmap_multi_reg_write(data->map, stk32600_config,
				     ARRAY_SIZE(stk32600_config));
	if (ret)
		return ret;
	data->gain = 16;

	indio_dev->name = "stk32600";
	indio_dev->info = &stk32600_info;
	indio_dev->modes = INDIO_DIRECT_MODE;
	indio_dev->channels = stk32600_channels;
	indio_dev->num_channels = ARRAY_SIZE(stk32600_channels);
	if (client->irq <= 0)
		return -ENXIO;
	ret = iio_device_set_clock(indio_dev, CLOCK_BOOTTIME);
	if (ret)
		return ret;
	ret = devm_request_threaded_irq(dev, client->irq, NULL, stk32600_irq,
					IRQF_ONESHOT, "stk32600", indio_dev);
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(dev, stk32600_shutdown, data);
	if (ret)
		return ret;
	return devm_iio_device_register(dev, indio_dev);
}

static const struct of_device_id stk32600_match[] = {
	{ .compatible = "sensortek,stk32600" },
	{ }
};
MODULE_DEVICE_TABLE(of, stk32600_match);

static struct i2c_driver stk32600_driver = {
	.driver = {
		.name = "stk32600",
		.of_match_table = stk32600_match,
	},
	.probe = stk32600_probe,
};
module_i2c_driver(stk32600_driver);

MODULE_DESCRIPTION("Sensortek STK32600 light and proximity sensor");
MODULE_LICENSE("GPL");
