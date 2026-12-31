// SPDX-License-Identifier: GPL-2.0-only
#include "ft3518-frame.h"
#include "ft3518-fod.h"

/* Match the board firmware's burst and end-of-frame handshake. 0x0f
 * holds the first byte of the third record. Even on the short path the
 * final register 0x3e is read separately to acknowledge the frame.
 */
static int ft3518_snapshot(struct regmap *regmap, u8 *raw)
{
	unsigned int last;
	int ret;

	memset(raw, 0xff, FT3518_FRAME_LEN);
	ret = regmap_bulk_read(regmap, 0x01, raw + 1, 15);
	if (ret)
		return ret;
	if (raw[15] == 0xff)
		return regmap_read(regmap, 0x3e, &last);
	return regmap_bulk_read(regmap, 0x10, raw + 16, FT3518_FRAME_LEN - 16);
}

/* IRQ and recovery reads must be serialized, including reporting to input. */
static void ft3518_read_frame(struct edt_ft5x06_ts_data *ts, bool recheck)
{
	struct device *dev = &ts->client->dev;
	struct ft3518_frame frame;
	u8 raw[FT3518_FRAME_LEN];
	unsigned int i, dropped;
	int ret;

	guard(mutex)(&ts->ft_lock);
	if (ts->asleep) {
		if (!recheck)
			ft3518_gesture_irq(ts);
		return;
	}
	if (recheck && !ts->ft_active)
		return;
	ret = ft3518_snapshot(ts->regmap, raw);
	if (!ret && !recheck)
		ft3518_fod_irq(ts);
	if (ret || ft3518_decode(raw, &frame)) {
		dev_warn_ratelimited(dev, "FT3518 invalid frame, I2C status %d\n", ret);
		goto check_again;
	}

	if (recheck && frame.active)
		dev_info_ratelimited(dev, "FT3518 readback still reports %u active\n",
				     hweight32(frame.active));
	dropped = ts->ft_active & ~frame.active;
	if (dropped && (recheck || (dropped & ~frame.up)))
		dev_info_ratelimited(dev, "FT3518 released %u via %s, %u without UP\n",
				     hweight32(dropped), recheck ? "readback" : "IRQ",
				     hweight32(dropped & ~frame.up));

	for (i = 0; i < FT3518_SLOTS; i++) {
		if (!(frame.active & BIT(i)))
			continue;
		input_mt_slot(ts->input, i);
		input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, true);
		touchscreen_report_pos(ts->input, &ts->prop,
				       frame.point[i].x, frame.point[i].y, true);
	}
	input_mt_sync_frame(ts->input);
	input_sync(ts->input);
	ts->ft_active = frame.active;

check_again:
	/* A falling edge can be lost while the threaded IRQ is masked.
	 * Time alone never ends a press. Read back only while a slot is live.
	 */
	if (ts->ft_active)
		mod_delayed_work(system_freezable_wq, &ts->ft_check,
				 msecs_to_jiffies(40));
	else
		cancel_delayed_work(&ts->ft_check);
}

static void ft3518_recheck(struct work_struct *work)
{
	struct edt_ft5x06_ts_data *ts =
		container_of(to_delayed_work(work), struct edt_ft5x06_ts_data, ft_check);

	ft3518_read_frame(ts, true);
}
