// SPDX-License-Identifier: GPL-2.0-only
/* MT6893 Focal/ft3518/focal_drivers_ft3518.c, PEYM00 board. */
#include <linux/poll.h>
#include "ft3518-event.h"

#define FTS_REG_GESTURE_EN 0xd0
#define FTS_REG_GESTURE_OUTPUT 0xd3

/* The board has a single internal panel. The outer mutex protects the panel
 * callbacks against unbind. The IRQ, proc callbacks and I2C use ft_lock.
 */
static DEFINE_MUTEX(ft3518_panel_lock);
static struct edt_ft5x06_ts_data *ft3518_panel;
static unsigned int gesture_irqs, double_taps, fod_presses, fod_misses;
module_param(gesture_irqs, uint, 0444);
module_param(double_taps, uint, 0444);
module_param(fod_presses, uint, 0444);
module_param(fod_misses, uint, 0444);

/* Last armed mask, D0/D1/D2/D6/CF. No coordinates in diagnostics. */
static unsigned int gesture_config[6];
static unsigned int gesture_packets[8];
module_param_array(gesture_config, uint, NULL, 0444);
module_param_array(gesture_packets, uint, NULL, 0444);

static void ft3518_readback(struct edt_ft5x06_ts_data *ts)
{
	static const u8 regs[] = { 0xd0, 0xd1, 0xd2, 0xd6, 0xcf };
	unsigned int i, val;

	gesture_config[0] = ts->wake_mask;
	for (i = 0; i < ARRAY_SIZE(regs); i++)
		gesture_config[i + 1] = regmap_read(ts->regmap, regs[i], &val) ? 256 : val;
}

/* FT3518 6.6 fts_enable_gesture_mask: D1 bit 7 is SINGLE_TAP, not
 * reserved. Keep only DOU_TAP and the original unspecified bits.
 */
static int ft3518_mask(struct edt_ft5x06_ts_data *ts, bool enable)
{
	int ret = regmap_write(ts->regmap, 0xd1, enable ? 0x50 : 0);

	if (!ret)
		ret = regmap_write(ts->regmap, 0xd2, enable ? 0xf8 : 0);
	if (!ret)
		ret = regmap_write(ts->regmap, 0xd6, enable ? 0xc1 : 0);
	return ret;
}

static int ft3518_black_gesture(struct edt_ft5x06_ts_data *ts, bool enable)
{
	unsigned int val;
	int i, ret;

	lockdep_assert_held(&ts->ft_lock);
	for (i = 0; i < 5; i++) {
		if (enable && ft3518_mask(ts, ts->wake_mask & FT3518_DOUBLETAP))
			continue;
		ret = regmap_write(ts->regmap, FTS_REG_GESTURE_EN, enable);
		usleep_range(1000, 1500);
		if (!ret && !regmap_read(ts->regmap, FTS_REG_GESTURE_EN, &val) &&
		    val == enable)
			return 0;
	}
	return -EIO;
}

static int ft3518_fod_enable(struct edt_ft5x06_ts_data *ts, u8 mode)
{
	bool on = ts->asleep ? ts->wake_mask & FT3518_PRESS : mode;

	return regmap_update_bits(ts->regmap, FTS_REG_FOD_EN, BIT(1), on ? BIT(1) : 0);
}

/* Original fts_refresh_switch, 60/120 Hz display selects 120/180 Hz touch. */
static int ft3518_set_rate(struct edt_ft5x06_ts_data *ts)
{
	return regmap_write(ts->regmap, M12_REGISTER_REPORT_RATE,
			    ts->panel_hz == 120 ? 0x12 : 0x0c);
}

int ft3518_ossi_refresh(unsigned int hz);
int ft3518_ossi_refresh(unsigned int hz)
{
	struct edt_ft5x06_ts_data *ts;

	if (hz != 60 && hz != 120)
		return -EINVAL;
	guard(mutex)(&ft3518_panel_lock);
	ts = ft3518_panel;
	if (!ts)
		return -ENODEV;
	guard(mutex)(&ts->ft_lock);
	ts->panel_hz = hz;
	return ts->asleep ? 0 : ft3518_set_rate(ts);
}
EXPORT_SYMBOL_GPL(ft3518_ossi_refresh);

static int ft3518_screen(struct edt_ft5x06_ts_data *ts, bool asleep)
{
	int ret, fod;

	guard(mutex)(&ts->ft_lock);
	if (ts->asleep == asleep)
		return 0;
	if (asleep) {
		cancel_delayed_work(&ts->ft_check);
		if (ts->ft_active) {
			input_mt_sync_frame(ts->input);
			input_sync(ts->input);
			ts->ft_active = 0;
		}
	}
	ts->asleep = asleep;
	ts->wake_event.type = 0;
	ts->fod_down = false;
	ret = ft3518_black_gesture(ts, asleep);
	fod = ft3518_fod_enable(ts, ts->fod_mode);
	if (asleep)
		ft3518_readback(ts);
	if (!asleep && ft3518_set_rate(ts))
		dev_warn_ratelimited(&ts->client->dev, "FT3518 report rate restore failed\n");
	dev_info_ratelimited(&ts->client->dev, "FT3518 asleep=%u mask=%u hz=%u d0=%d cf=%d\n",
			     asleep, ts->wake_mask, ts->panel_hz, ret, fod);
	return ret ?: fod;
}

int ft3518_ossi_screen(bool asleep);
int ft3518_ossi_screen(bool asleep)
{
	guard(mutex)(&ft3518_panel_lock);
	return ft3518_panel ? ft3518_screen(ft3518_panel, asleep) : -ENODEV;
}
EXPORT_SYMBOL_GPL(ft3518_ossi_screen);

/* OPlus MTK tp_i2c_suspend/resume: the panel already programmed D0/CF.
 * Keep that state across system sleep. MT65xx restores I2C in resume_noirq
 * before Linux replays the pending gesture IRQ.
 */
static int ft3518_irq_wake(struct edt_ft5x06_ts_data *ts, bool on)
{
	int ret;

	/* A failed disarm retains the wake reference. Never take it twice. */
	if (ts->ft_irq_wake == on)
		return 0;
	ret = irq_set_irq_wake(ts->client->irq, on);
	if (!ret)
		ts->ft_irq_wake = on;
	return ret;
}

static int ft3518_suspend(struct edt_ft5x06_ts_data *ts)
{
	bool wake;
	int ret;

	scoped_guard(mutex, &ts->ft_lock) {
		wake = ts->asleep && ts->wake_mask && device_may_wakeup(&ts->client->dev);
	}
	ret = ft3518_irq_wake(ts, wake);
	/* The threaded handler also takes ft_lock. */
	if (!ret && !wake)
		disable_irq(ts->client->irq);
	return ret;
}

static int ft3518_resume(struct edt_ft5x06_ts_data *ts)
{
	if (ts->ft_irq_wake)
		return ft3518_irq_wake(ts, false);
	enable_irq(ts->client->irq);
	return 0;
}

/* E1 is expressed in pixels on some images, in quarter pixels on others.
 * Accept only the actual optical region in config_udfps_sensor_props.
 */
static bool ft3518_in_fod(struct ft3518_event *e)
{
	int x = e->x, y = e->y, dx, dy;

	if (y >= 2400) {
		x /= 4;
		y /= 4;
	}
	if (x >= 1080 || y >= 2400)
		return false;
	dx = x - 540;
	dy = y - 2176;
	if (dx * dx + dy * dy > 96 * 96)
		return false;
	e->x = x;
	e->y = y;
	return true;
}

static void ft3518_gesture_irq(struct edt_ft5x06_ts_data *ts)
{
	struct ft3518_event e = { .timestamp_ns = ktime_get_boottime_ns() };
	u8 data[26], fod[9];
	unsigned int val;

	lockdep_assert_held(&ts->ft_lock);
	gesture_irqs++;
	/* fts_u32_trigger_reason reads the final touch byte before D3. */
	if (regmap_read(ts->regmap, FTS_REG_GESTURE_EN, &val) || val != 1 ||
	    regmap_read(ts->regmap, 0x3e, &val) ||
	    regmap_bulk_read(ts->regmap, FTS_REG_GESTURE_OUTPUT, data, sizeof(data))) {
		gesture_packets[0]++;
		return;
	}
	if (data[0] == 0x24) {
		gesture_packets[1]++;
		if (!(ts->wake_mask & FT3518_DOUBLETAP))
			return;
		e.type = FT3518_DOUBLETAP;
		double_taps++;
	} else if (data[0] == FTS_EVENT_FOD) {
		if (regmap_bulk_read(ts->regmap, FTS_REG_FOD_INFO, fod, sizeof(fod)) ||
		    fod[1] != FTS_EVENT_FOD || fod[8] > 1) {
			gesture_packets[2]++;
			return;
		}
		gesture_packets[3 + fod[8]]++;
		if (fod[8]) {
			ts->fod_down = false;
			return;
		}
		if (!(ts->wake_mask & FT3518_PRESS) || ts->fod_down)
			return;
		e.type = FT3518_PRESS;
		e.area = fod[2];
		e.x = get_unaligned_be16(fod + 4);
		e.y = get_unaligned_be16(fod + 6);
		if (!ft3518_in_fod(&e)) {
			fod_misses++;
			return;
		}
		ts->fod_down = true;
		fod_presses++;
	} else {
		gesture_packets[data[0] == 0x27 ? 5 : 6]++;
		return;
	}
	if (!ts->wake_event.type) {
		/* Cover thaw and the handoff to the one-shot wake sensor. */
		pm_wakeup_event(&ts->client->dev, 500);
		ts->wake_event = e;
		wake_up_interruptible_poll(&ts->wake_wait, EPOLLIN);
	} else {
		gesture_packets[7]++;
	}
}

static int ft3518_wake_open(struct inode *inode, struct file *file)
{
	struct edt_ft5x06_ts_data *ts = pde_data(inode);

	if (!uid_eq(current_euid(), KUIDT_INIT(1000)))
		return -EACCES;
	guard(mutex)(&ts->ft_lock);
	if (ts->wake_open)
		return -EBUSY;
	ts->wake_open = true;
	return stream_open(inode, file);
}

static int ft3518_wake_arm(struct edt_ft5x06_ts_data *ts, u8 mask)
{
	u8 changed = mask ^ ts->wake_mask;
	int ret = 0;

	lockdep_assert_held(&ts->ft_lock);
	ts->wake_mask = mask;
	if (!(mask & ts->wake_event.type))
		ts->wake_event.type = 0;
	if (!ts->asleep)
		return 0;
	/* While in gesture mode the stock live update does not rewrite D0.
	 * This keeps a registered optical fingerprint session intact.
	 */
	if (changed & FT3518_DOUBLETAP) {
		ret = ft3518_mask(ts, mask & FT3518_DOUBLETAP);
		usleep_range(1000, 1500);
	}
	if (changed & FT3518_PRESS)
		ret = ft3518_fod_enable(ts, 0) ?: ret;
	if (mask)
		ft3518_readback(ts);
	if (ret)
		dev_warn_ratelimited(&ts->client->dev, "FT3518 gesture mask %u failed\n", mask);
	return ret;
}

static ssize_t ft3518_wake_write(struct file *file, const char __user *buf,
				 size_t len, loff_t *pos)
{
	struct edt_ft5x06_ts_data *ts = pde_data(file_inode(file));
	u8 mask;

	if (len != 1 || get_user(mask, buf))
		return -EINVAL;
	if (mask & ~(FT3518_DOUBLETAP | FT3518_PRESS))
		return -EINVAL;
	guard(mutex)(&ts->ft_lock);
	return ft3518_wake_arm(ts, mask) ?: 1;
}

static ssize_t ft3518_wake_read(struct file *file, char __user *buf,
				size_t len, loff_t *pos)
{
	struct edt_ft5x06_ts_data *ts = pde_data(file_inode(file));
	struct ft3518_event e;

	if (len < sizeof(e))
		return -EINVAL;
	scoped_guard(mutex, &ts->ft_lock) {
		if (!ts->wake_event.type)
			return -EAGAIN;
		e = ts->wake_event;
		ts->wake_event.type = 0;
	}
	return copy_to_user(buf, &e, sizeof(e)) ? -EFAULT : sizeof(e);
}

static __poll_t ft3518_wake_poll(struct file *file, poll_table *wait)
{
	struct edt_ft5x06_ts_data *ts = pde_data(file_inode(file));

	poll_wait(file, &ts->wake_wait, wait);
	guard(mutex)(&ts->ft_lock);
	return ts->wake_event.type ? EPOLLIN | EPOLLRDNORM : 0;
}

static int ft3518_wake_close(struct inode *inode, struct file *file)
{
	struct edt_ft5x06_ts_data *ts = pde_data(inode);

	guard(mutex)(&ts->ft_lock);
	ts->wake_open = false;
	return ft3518_wake_arm(ts, 0);
}

static const struct proc_ops ft3518_wake_ops = {
	.proc_open = ft3518_wake_open,
	.proc_read = ft3518_wake_read,
	.proc_write = ft3518_wake_write,
	.proc_poll = ft3518_wake_poll,
	.proc_release = ft3518_wake_close,
};
