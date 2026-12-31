// SPDX-License-Identifier: GPL-2.0-only
/* Samsung AMS643YE04 on OPPO K9 Pro. */

#include <linux/cred.h>
#include <linux/leds.h>
#include <linux/cleanup.h>
#include <linux/delay.h>
#include <linux/devm-helpers.h>
#include <linux/gpio/consumer.h>
#include <linux/iio/consumer.h>
#include <linux/power_supply.h>
#include <linux/thermal.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/regulator/consumer.h>

#include <drm/display/drm_dsc.h>
#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>
#include <drm/drm_probe_helper.h>

struct ams643ye04 {
	struct drm_panel panel;
	struct drm_dsc_config dsc;
	struct led_classdev led;
	struct regulator *vmc, *vddr;
	struct gpio_desc *reset;
	bool powered, handoff;
	bool vmc_on, vddr_on;
	bool display_on;
	bool srgb, doze;
	bool sun_requested, sun_active;
	unsigned int sun_level;
	time64_t sun_next, sun_end;
	struct delayed_work sun_monitor, sun_guard;
	unsigned int hz;
	enum { FOD_OFF, FOD_ON, FOD_RECOVER } fod;
};

/* This board has one lcd-backlight. Serialize its lifetime and DCS sequences. */
static DEFINE_MUTEX(ams643ye04_lock);
static struct ams643ye04 *ams643ye04_panel;

static const struct drm_display_mode ams643ye04_mode = {
	.clock = 167670,
	.hdisplay = 1080,
	.hsync_start = 1120,
	.hsync_end = 1130,
	.htotal = 1150,
	.vdisplay = 2400,
	.vsync_start = 2420,
	.vsync_end = 2422,
	.vtotal = 2430,
	.width_mm = 67,
	.height_mm = 149,
	.type = DRM_MODE_TYPE_DRIVER,
};

/* Match the PPS in the 21061 panel's DCS 0x9e initialization packet. */
static const struct drm_dsc_config ams643ye04_dsc = {
	.dsc_version_major = 1,
	.dsc_version_minor = 1,
	.bits_per_component = 8,
	.line_buf_depth = 9,
	.block_pred_enable = true,
	.convert_rgb = true,
	.bits_per_pixel = 8 << 4,
	.pic_width = 1080,
	.pic_height = 2400,
	.slice_count = 2,
	.slice_width = 540,
	.slice_height = 30,
	.slice_chunk_size = 540,
	.initial_xmit_delay = 512,
	.initial_dec_delay = 526,
	.initial_scale_value = 32,
	.scale_increment_interval = 739,
	.scale_decrement_interval = 7,
	.first_line_bpg_offset = 12,
	.nfl_bpg_offset = 848,
	.slice_bpg_offset = 868,
	.initial_offset = 6144,
	.final_offset = 4336,
	.flatness_min_qp = 3,
	.flatness_max_qp = 12,
	.mux_word_size = DSC_MUX_WORD_SIZE_8_10_BPC,
	.rc_bits = (512 + 526) * 8,
	.rc_model_size = DSC_RC_MODEL_SIZE_CONST,
	.rc_edge_factor = DSC_RC_EDGE_FACTOR_CONST,
	.rc_quant_incr_limit0 = 11,
	.rc_quant_incr_limit1 = 11,
	.rc_tgt_offset_high = DSC_RC_TGT_OFFSET_HI_CONST,
	.rc_tgt_offset_low = DSC_RC_TGT_OFFSET_LO_CONST,
	.rc_buf_thresh = {
		14, 28, 42, 56, 70, 84, 98, 105, 112, 119, 121, 123, 125, 126
	},
	/* The BPG offsets are encoded in six bits. */
	.rc_range_params = {
		{ 0, 4, 2 }, { 0, 4, 0 }, { 1, 5, 0 }, { 1, 6, 62 },
		{ 3, 7, 60 }, { 3, 7, 58 }, { 3, 7, 56 }, { 3, 8, 56 },
		{ 3, 9, 56 }, { 3, 10, 54 }, { 5, 11, 54 }, { 5, 12, 52 },
		{ 5, 13, 52 }, { 7, 13, 52 }, { 13, 15, 52 },
	},
};

static int ams643ye04_get_modes(struct drm_panel *panel,
				struct drm_connector *connector)
{
	struct drm_display_mode *fast;

	if (!drm_connector_helper_get_modes_fixed(connector, &ams643ye04_mode))
		return 0;
	fast = drm_mode_duplicate(connector->dev, &ams643ye04_mode);
	if (!fast)
		return 1;
	/* Upstream calculates refresh from the totals, unlike MTK's vrefresh. */
	fast->clock *= 2;
	drm_mode_set_name(fast);
	drm_mode_probed_add(connector, fast);
	return 2;
}

/* PEYM00 lcm_seed_mode0/1. Keep the panel transfer curves with the panel. */
static void ams_seed(struct mipi_dsi_multi_context *seq, bool srgb)
{
	mipi_dsi_dcs_write_seq_multi(seq, 0xf0, 0x5a, 0x5a);
	if (srgb)
		mipi_dsi_dcs_write_seq_multi(seq, 0x5d, 0x06);
	else
		mipi_dsi_dcs_write_seq_multi(seq, 0x5d, 0x86);
	mipi_dsi_dcs_write_seq_multi(seq, 0x62, 0x00);
	if (srgb) {
		mipi_dsi_dcs_write_seq_multi(seq, 0xb0, 0x01, 0x62);
		mipi_dsi_dcs_write_seq_multi(seq, 0x62, 0xb8, 0x00, 0x06, 0x3a,
					    0xd7, 0x17, 0x07, 0x05, 0xd2, 0x48, 0xf2,
					    0xdc, 0xc4, 0x07, 0xc8, 0xe9, 0xe5, 0x1c,
					    0xff, 0xff, 0xff);
	} else {
		mipi_dsi_dcs_write_seq_multi(seq, 0xb0, 0x2b, 0x62);
		mipi_dsi_dcs_write_seq_multi(seq, 0x62, 0xD8, 0x00, 0x04, 0x00,
					     0xFF, 0x02, 0x00, 0x00, 0xFF, 0x18, 0xFF,
					     0xE4, 0xFB, 0x00, 0xF0, 0xF6, 0xEA, 0x01,
					     0xFF, 0xFF, 0xFF);
	}
	mipi_dsi_dcs_write_seq_multi(seq, 0xf0, 0xa5, 0xa5);
}

extern int ft3518_ossi_screen(bool asleep);

static void ams_touch(bool asleep)
{
	typeof(&ft3518_ossi_screen) notify = symbol_get(ft3518_ossi_screen);

	if (notify) {
		int ret = notify(asleep);

		if (ret)
			pr_warn_ratelimited("ams643ye04 touch sleep=%u failed: %d\n", asleep, ret);
		symbol_put(ft3518_ossi_screen);
	}
}

static int ams643ye04_init_sequence(struct mipi_dsi_device *dsi, bool srgb)
{
	static const u8 pps[129] = {
		0x9E, 0x11, 0x00, 0x00, 0x89, 0x30, 0x80, 0x09, 0x60, 0x04,
		0x38, 0x00, 0x1E, 0x02, 0x1C, 0x02, 0x1C, 0x02, 0x00, 0x02,
		0x0E, 0x00, 0x20, 0x02, 0xE3, 0x00, 0x07, 0x00, 0x0C, 0x03,
		0x50, 0x03, 0x64, 0x18, 0x00, 0x10, 0xF0, 0x03, 0x0C, 0x20,
		0x00, 0x06, 0x0B, 0x0B, 0x33, 0x0E, 0x1C, 0x2A, 0x38, 0x46,
		0x54, 0x62, 0x69, 0x70, 0x77, 0x79, 0x7B, 0x7D, 0x7E, 0x01,
		0x02, 0x01, 0x00, 0x09, 0x40, 0x09, 0xBE, 0x19, 0xFC, 0x19,
		0xFA, 0x19, 0xF8, 0x1A, 0x38, 0x1A, 0x78, 0x1A, 0xB6, 0x2A,
		0xF6, 0x2B, 0x34, 0x2B, 0x74, 0x3B, 0x74, 0x6B, 0xF4,
	};
	struct mipi_dsi_multi_context ctx = { .dsi = dsi };

	mipi_dsi_dcs_write_buffer_multi(&ctx, pps, sizeof(pps));
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xC2, 0x14);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0x9D, 0x01);
	/* Sleep Out(11h) */
	mipi_dsi_dcs_write_seq_multi(&ctx, 0x11);
	mipi_dsi_msleep(&ctx, 85);
	/* clock mask */
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xF0, 0x5A, 0x5A);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xB0, 0x2E, 0xF2);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xF2, 0x55);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xF0, 0xA5, 0xA5);
	/* TE Vsync On */
	mipi_dsi_dcs_write_seq_multi(&ctx, 0x35, 0x00);
	/* CASET/PASET Setting */
	mipi_dsi_dcs_write_seq_multi(&ctx, 0x2A, 0x00, 0x00, 0x04, 0x37);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0x2B, 0x00, 0x00, 0x09, 0x5F);
	/* FQ CON Setting */
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xF0, 0x5A, 0x5A);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xB0, 0x27, 0xF2);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xF2, 0x00);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xF0, 0xA5, 0xA5);
	ams_seed(&ctx, srgb);
	mipi_dsi_msleep(&ctx, 20);
	/* Frequency Change */
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xF0, 0x5A, 0x5A);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0x60, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xF7, 0x0F);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xF0, 0xA5, 0xA5);
	/* Diming setting */
	mipi_dsi_dcs_write_seq_multi(&ctx, 0x53, 0x20);
	/* acl setting */
	mipi_dsi_dcs_write_seq_multi(&ctx, 0x55, 0x00);

	return ctx.accum_err;
}

static int ams643ye04_brightness_set(struct ams643ye04 *ctx,
				     enum led_brightness value);

/* The shipped light service reads this vendor LED attribute. Keep it
 * local to this panel. Android's configured minimum is 0.016 of 2047.
 */
#define AMS643YE04_MIN_BL 33U

/* PEYM00 first sunlight step only. The normal register path, including
 * replay after doze and fingerprint capture, may never request HBM.
 */
#define AMS_NORMAL 2047U
#define AMS_SUN 2340U
#define AMS_SUN_WINDOW 600
#define AMS_SUN_SECONDS 30

struct ams_readings {
	int als, board, battery, capacity;
};

static const char *ams_check_sun(struct ams643ye04 *ctx, struct ams_readings *r)
{
	struct iio_channel *als;
	struct thermal_zone_device *zone;
	union power_supply_propval temp, soc, health;
	struct power_supply *psy;
	int ret;

	if (!IS_REACHABLE(CONFIG_IIO) || !IS_REACHABLE(CONFIG_POWER_SUPPLY) ||
	    !IS_REACHABLE(CONFIG_THERMAL))
		return "unavailable";
	/* Never block probe on a sensor which loads after the display. */
	als = iio_channel_get(ctx->panel.dev, "sunlight");
	if (IS_ERR(als))
		return "no-als";
	ret = iio_read_channel_raw(als, &r->als);
	iio_channel_release(als);
	if (ret < 0)
		return "als-error";
	zone = thermal_zone_get_zone_by_name("board-ntc-thermal");
	if (IS_ERR(zone) || thermal_zone_get_temp(zone, &r->board))
		return "no-board";
	psy = power_supply_get_by_name("battery");
	if (!psy)
		return "no-battery";
	ret = power_supply_get_property(psy, POWER_SUPPLY_PROP_TEMP, &temp);
	if (!ret)
		ret = power_supply_get_property(psy, POWER_SUPPLY_PROP_CAPACITY, &soc);
	if (!ret)
		ret = power_supply_get_property(psy, POWER_SUPPLY_PROP_HEALTH, &health);
	power_supply_put(psy);
	if (ret)
		return "battery-error";
	r->battery = temp.intval;
	r->capacity = soc.intval;
	if (health.intval != POWER_SUPPLY_HEALTH_GOOD)
		return "battery-health";

	/* Conservative bring-up limits, not replacements for thermal trips. */
	if (r->battery < 100 || r->battery >= 380 ||
	    r->board < 5000 || r->board >= 40000)
		return "temperature";
	if (r->capacity <= 20 || r->capacity > 100)
		return "charge";
	/* 10000 lux in equivalent 16x counts (ossi-optical.h). */
	if (r->als < 77218 || r->als >= 16 * U16_MAX)
		return "light";
	return NULL;
}

/* Panel lock held. If either write fails, keep the independent watchdog
 * armed and refuse fingerprint/AOD transitions until both have succeeded.
 */
static int ams_stop_sun(struct ams643ye04 *ctx)
{
	struct mipi_dsi_device *dsi = to_mipi_dsi_device(ctx->panel.dev);
	struct mipi_dsi_multi_context seq = { .dsi = dsi };
	int ret;

	ctx->sun_requested = false;
	cancel_delayed_work(&ctx->sun_monitor);
	if (!ctx->sun_active)
		return 0;
	mipi_dsi_dcs_write_seq_multi(&seq, 0x53, 0x20);
	ret = ams643ye04_brightness_set(ctx, READ_ONCE(ctx->led.brightness));
	ret = seq.accum_err ?: ret;
	if (ret) {
		mod_delayed_work(system_highpri_wq, &ctx->sun_guard, msecs_to_jiffies(100));
		dev_err_ratelimited(ctx->panel.dev, "Sunlight exit failed: %d\n", ret);
	} else {
		ctx->sun_active = false;
		ctx->sun_level = 0;
		cancel_delayed_work(&ctx->sun_guard);
	}
	return ret;
}

static void ams_sun_guard(struct work_struct *work)
{
	struct ams643ye04 *ctx = container_of(to_delayed_work(work), struct ams643ye04,
					     sun_guard);

	guard(mutex)(&ams643ye04_lock);
	if (ctx == ams643ye04_panel && ctx->sun_active)
		ams_stop_sun(ctx);
}

static void ams_sun_monitor(struct work_struct *work)
{
	struct ams643ye04 *ctx = container_of(to_delayed_work(work), struct ams643ye04,
					     sun_monitor);
	struct mipi_dsi_multi_context seq = { .dsi = to_mipi_dsi_device(ctx->panel.dev) };
	struct ams_readings sample = {};
	const char *blocked = ams_check_sun(ctx, &sample);
	unsigned int level;
	time64_t now;

	guard(mutex)(&ams643ye04_lock);
	if (ctx != ams643ye04_panel || !ctx->sun_requested)
		return;
	now = ktime_get_boottime_seconds();
	level = READ_ONCE(ctx->led.brightness);
	if (blocked || !ctx->powered || !ctx->display_on || ctx->doze ||
	    ctx->fod != FOD_OFF || level <= AMS_NORMAL || level > AMS_SUN ||
	    (!ctx->sun_active && now < ctx->sun_next) ||
	    (ctx->sun_active && now >= ctx->sun_end))
		goto stop;

	/* lcm_setbacklight_cmdq from oplus_samsung_ams643ye04_1080p_dsi_cmd.
	 * The guard runs independently if the next sensor conversion stalls.
	 */
	if (!ctx->sun_active) {
		ctx->sun_active = true;
		ctx->sun_next = now + AMS_SUN_WINDOW;
		ctx->sun_end = now + AMS_SUN_SECONDS;
		mipi_dsi_dcs_write_seq_multi(&seq, 0x53, 0xe0);
	}
	mod_delayed_work(system_highpri_wq, &ctx->sun_guard,
			 min_t(time64_t, 2, ctx->sun_end - now) * HZ);
	if (level != ctx->sun_level) {
		if (seq.accum_err || mipi_dsi_dcs_set_display_brightness_large(seq.dsi, level))
			goto stop;
		ctx->sun_level = level;
	}
	mod_delayed_work(system_wq, &ctx->sun_monitor, HZ);
	return;
stop:
	ams_stop_sun(ctx);
}

static ssize_t sunlight_status_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct led_classdev *led = dev_get_drvdata(dev);
	struct ams643ye04 *ctx = container_of(led, struct ams643ye04, led);
	struct ams_readings sample = {};
	const char *blocked = ams_check_sun(ctx, &sample);

	guard(mutex)(&ams643ye04_lock);
	return sysfs_emit(buf, "enabled=%u active=%u guard=%s raw=%d board_mC=%d battery_dC=%d soc=%d cooldown_s=%lld\n",
			  led->max_brightness == AMS_SUN, ctx->sun_active, blocked ?: "pass",
			  sample.als, sample.board, sample.battery, sample.capacity,
			  max_t(time64_t, 0, ctx->sun_next - ktime_get_boottime_seconds()));
}
static DEVICE_ATTR_RO(sunlight_status);

static ssize_t min_brightness_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n", AMS643YE04_MIN_BL);
}
static DEVICE_ATTR_RO(min_brightness);

static ssize_t panel_state_show(struct device *, struct device_attribute *, char *);
static ssize_t panel_state_store(struct device *, struct device_attribute *, const char *, size_t);
static DEVICE_ATTR_RW(panel_state);

static struct attribute *ams643ye04_led_attrs[] = {
	&dev_attr_panel_state.attr,
	&dev_attr_min_brightness.attr,
	&dev_attr_sunlight_status.attr,
	NULL,
};
ATTRIBUTE_GROUPS(ams643ye04_led);

static int ams643ye04_fod_off(struct ams643ye04 *ctx, enum led_brightness level)
{
	struct mipi_dsi_device *dsi = to_mipi_dsi_device(ctx->panel.dev);
	struct mipi_dsi_multi_context seq = { .dsi = dsi };
	int ret, bl_ret;

	if (ctx->fod == FOD_OFF)
		return 0;
	if (!dsi->attached)
		return -ENODEV;

	/* Retry a possibly interrupted vendor lock. Always try both normal writes. */
	if (ctx->fod == FOD_RECOVER)
		mipi_dsi_dcs_write_seq_multi(&seq, 0xf0, 0xa5, 0xa5);
	ret = seq.accum_err;
	seq.accum_err = 0;
	mipi_dsi_dcs_write_seq_multi(&seq, 0x53, 0x20);
	ret = ret ?: seq.accum_err;
	bl_ret = ams643ye04_brightness_set(ctx, level);
	ret = ret ?: bl_ret;
	ctx->fod = ret ? FOD_RECOVER : FOD_OFF;
	if (ret)
		dev_err_ratelimited(ctx->panel.dev, "Failed to restore normal brightness: %d\n", ret);
	return ret;
}

/* Each row holds the payload length followed by a DCS write. The callback
 * consumes the borrowed rows synchronously under the panel brightness lock.
 * A watchdog or blanking operation always uses the direct recovery path.
 */
typedef int (*ams643ye04_submit_t)(void *, const u8 (*)[4], unsigned int);

int ams643ye04_ossi_fod(bool enable, ams643ye04_submit_t submit, void *frame);

int ams643ye04_ossi_fod(bool enable, ams643ye04_submit_t submit, void *frame)
{
	static const u8 on[][4] = {
		{ 3, 0xf0, 0x5a, 0x5a }, { 2, 0x53, 0xe0 },
		{ 3, 0x51, 0x0f, 0xff }, { 3, 0xf0, 0xa5, 0xa5 },
	};
	struct ams643ye04 *ctx;
	unsigned int level;
	int ret;

	guard(mutex)(&ams643ye04_lock);
	ctx = ams643ye04_panel;
	if (!ctx)
		return enable ? -ENODEV : 0;
	level = READ_ONCE(ctx->led.brightness);
	if (!enable) {
		if (!submit || ctx->fod != FOD_ON || !level)
			return ams643ye04_fod_off(ctx, level);

		level = clamp_t(unsigned int, level, AMS643YE04_MIN_BL, AMS_NORMAL);
		const u8 off[][4] = {
			{ 2, 0x53, 0x20 }, { 3, 0x51, level >> 8, level & 255 },
		};

		ret = submit(frame, off, ARRAY_SIZE(off));
	} else {
		if (!submit || !to_mipi_dsi_device(ctx->panel.dev)->attached)
			return -ENODEV;
		if (ctx->doze || !ctx->powered || !ctx->display_on || !level)
			return -EHOSTDOWN;
		if (ctx->fod != FOD_OFF)
			return -EBUSY;

		ret = ams_stop_sun(ctx);
		if (ret)
			return ret;
		ret = submit(frame, on, ARRAY_SIZE(on));
	}
	ctx->fod = ret ? FOD_RECOVER : enable ? FOD_ON : FOD_OFF;
	if (ret)
		ams643ye04_fod_off(ctx, level);
	return ret;
}
EXPORT_SYMBOL_GPL(ams643ye04_ossi_fod);

int ams643ye04_ossi_refresh(unsigned int hz);

int ams643ye04_ossi_refresh(unsigned int hz)
{
	struct mipi_dsi_multi_context seq = {};
	struct ams643ye04 *ctx;

	if (hz != 60 && hz != 120)
		return -EINVAL;
	guard(mutex)(&ams643ye04_lock);
	ctx = ams643ye04_panel;
	if (!ctx || !ctx->powered || !ctx->display_on)
		return -EHOSTDOWN;
	if (ctx->hz == hz)
		return 0;
	if (ctx->doze || ctx->fod != FOD_OFF)
		return -EBUSY;
	seq.dsi = to_mipi_dsi_device(ctx->panel.dev);
	mipi_dsi_dcs_write_seq_multi(&seq, 0xf0, 0x5a, 0x5a);
	if (hz == 120)
		mipi_dsi_dcs_write_seq_multi(&seq, 0x60, 0x08, 0x00);
	else
		mipi_dsi_dcs_write_seq_multi(&seq, 0x60, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&seq, 0xf7, 0x0f);
	mipi_dsi_dcs_write_seq_multi(&seq, 0xf0, 0xa5, 0xa5);
	if (seq.accum_err)
		mipi_dsi_dcs_write(seq.dsi, 0xf0, (u8[]){0xa5, 0xa5}, 2);
	else if (hz == 60)
		usleep_range(26000, 27000);
	ctx->hz = seq.accum_err ? 0 : hz;
	return seq.accum_err;
}
EXPORT_SYMBOL_GPL(ams643ye04_ossi_refresh);

/* The active panel already has the stock DSC, address window, TE and FQ
 * setup. Apply the live portion of lcm_normal_to_aod_sam at 60 Hz. */
static int ams_state(struct ams643ye04 *ctx, bool srgb, bool doze)
{
	struct mipi_dsi_multi_context seq = { .dsi = to_mipi_dsi_device(ctx->panel.dev) };
	bool transition = doze != ctx->doze;
	int ret;

	if (!transition && srgb == ctx->srgb)
		return 0;
	if (!ctx->powered || !ctx->display_on)
		return -EHOSTDOWN;
	if (ctx->fod != FOD_OFF || (doze && ctx->hz != 60))
		return -EBUSY;
	if (transition && doze) {
		ret = ams_stop_sun(ctx);
		if (ret)
			return ret;
	}
	if (transition) {
		mipi_dsi_dcs_write_seq_multi(&seq, 0xf0, 0x5a, 0x5a);
		if (doze) {
			mipi_dsi_dcs_write_seq_multi(&seq, 0x91, 0x01);
			mipi_dsi_dcs_write_seq_multi(&seq, 0x53, 0x25);
			mipi_dsi_dcs_write_seq_multi(&seq, 0xbb, 0x1d);
		} else {
			mipi_dsi_dcs_write_seq_multi(&seq, 0x91, 0x02);
			mipi_dsi_dcs_write_seq_multi(&seq, 0x53, 0x20);
		}
		mipi_dsi_dcs_write_seq_multi(&seq, 0xf0, 0xa5, 0xa5);
	}
	if (!doze)
		ams_seed(&seq, srgb);
	if (seq.accum_err) {
		mipi_dsi_dcs_write(seq.dsi, 0xf0, (u8[]){0xa5, 0xa5}, 2);
		return seq.accum_err;
	}
	if (transition && !doze) {
		usleep_range(20000, 21000);
		ret = ams643ye04_brightness_set(ctx, READ_ONCE(ctx->led.brightness));
		if (ret)
			return ret;
	}
	ctx->srgb = srgb;
	ctx->doze = doze;
	if (transition)
		ams_touch(doze);
	return 0;
}

static ssize_t panel_state_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct ams643ye04 *ctx;

	guard(mutex)(&ams643ye04_lock);
	ctx = ams643ye04_panel;
	if (!ctx)
		return -ENODEV;
	return sysfs_emit(buf, "%u %u %u\n", ctx->srgb, ctx->doze, ctx->hz);
}

static ssize_t panel_state_store(struct device *dev, struct device_attribute *attr,
				 const char *buf, size_t count)
{
	unsigned int srgb, doze;
	int ret;

	if (sscanf(buf, "%u %u", &srgb, &doze) != 2 || srgb > 1 || doze > 1)
		return -EINVAL;
	guard(mutex)(&ams643ye04_lock);
	if (!ams643ye04_panel)
		return -ENODEV;
	ret = ams_state(ams643ye04_panel, srgb, doze);
	return ret ? ret : count;
}

static int ams643ye04_enable(struct drm_panel *panel)
{
	struct ams643ye04 *ctx = container_of(panel, struct ams643ye04, panel);
	struct mipi_dsi_device *dsi = to_mipi_dsi_device(panel->dev);
	u8 power;
	int ret;

	guard(mutex)(&ams643ye04_lock);
	if (!ctx->powered)
		return -EIO;

	if (!dsi->attached ||
	    !of_device_is_compatible(dsi->host->dev->of_node, "mediatek,mt6885-dsi"))
		return -EOPNOTSUPP;

	ret = mipi_dsi_dcs_get_power_mode(dsi, &power);
	if (!ret) {
		dev_info(panel->dev, "DCS power mode before enable %#x\n", power);
		if (power & MIPI_DSI_DCS_POWER_MODE_DISPLAY)
			goto replay;
	}

	ret = mipi_dsi_dcs_set_display_on(dsi);
	if (ret)
		return ret;
	ret = mipi_dsi_dcs_get_power_mode(dsi, &power);
	if (ret)
		dev_warn(panel->dev, "DCS power mode read failed: %d\n", ret);
	else {
		dev_info(panel->dev, "DCS power mode after enable %#x\n", power);
		if (!(power & MIPI_DSI_DCS_POWER_MODE_DISPLAY))
			dev_warn(panel->dev, "Display still off, power mode %#x\n", power);
	}

replay:
	ams_touch(false);
	ctx->display_on = !ret && (power & MIPI_DSI_DCS_POWER_MODE_DISPLAY);
	ret = ams643ye04_brightness_set(ctx, READ_ONCE(ctx->led.brightness));
	if (ret)
		dev_warn(panel->dev, "Failed to restore brightness: %d\n", ret);
	return 0;
}

static int ams643ye04_disable(struct drm_panel *panel)
{
	struct ams643ye04 *ctx = container_of(panel, struct ams643ye04, panel);
	int ret;

	guard(mutex)(&ams643ye04_lock);
	ams_touch(true);
	ctx->doze = false;
	ctx->display_on = false;
	ams_stop_sun(ctx);
	ams643ye04_fod_off(ctx, READ_ONCE(ctx->led.brightness));
	ret = mipi_dsi_dcs_set_display_off(to_mipi_dsi_device(panel->dev));
	msleep(10);
	return ret;
}

static void ams643ye04_power_down(struct ams643ye04 *ctx)
{
	int ret;

	ctx->display_on = false;
	ctx->sun_active = ctx->sun_requested = false;
	ctx->sun_level = 0;
	cancel_delayed_work(&ctx->sun_guard);
	cancel_delayed_work(&ctx->sun_monitor);
	ctx->fod = FOD_OFF;
	ctx->powered = false;
	ctx->doze = false;
	ctx->hz = 0;
	gpiod_direction_output(ctx->reset, 0);
	msleep(10);

	if (ctx->vddr_on) {
		ret = regulator_disable(ctx->vddr);
		if (ret) {
			dev_err(ctx->panel.dev, "Failed to disable vddr: %d\n", ret);
			return;
		}
		ctx->vddr_on = false;
	}
	msleep(7);

	if (ctx->vmc_on) {
		ret = regulator_disable(ctx->vmc);
		if (ret) {
			dev_err(ctx->panel.dev, "Failed to disable VMC: %d\n", ret);
			return;
		}
		ctx->vmc_on = false;
	}
	msleep(110);
}

static int ams643ye04_power_up(struct ams643ye04 *ctx)
{
	int ret;

	if (!ctx->vmc_on) {
		ret = regulator_enable(ctx->vmc);
		if (ret) {
			dev_err(ctx->panel.dev, "Failed to enable VMC: %d\n", ret);
			goto err_power;
		}
		ctx->vmc_on = true;
	}
	if (!ctx->vddr_on) {
		ret = regulator_enable(ctx->vddr);
		if (ret) {
			dev_err(ctx->panel.dev, "Failed to enable vddr: %d\n", ret);
			goto err_power;
		}
		ctx->vddr_on = true;
	}

	return 0;

err_power:
	ams643ye04_power_down(ctx);
	return ret;
}

static void ams643ye04_power_down_action(void *data)
{
	struct ams643ye04 *ctx = data;

	guard(mutex)(&ams643ye04_lock);
	if (!ctx->vmc_on && !ctx->vddr_on)
		return;
	ams643ye04_power_down(ctx);
}

static int ams643ye04_prepare(struct drm_panel *panel)
{
	struct ams643ye04 *ctx = container_of(panel, struct ams643ye04, panel);
	struct mipi_dsi_device *dsi = to_mipi_dsi_device(panel->dev);
	unsigned long mode_flags;
	int ret;

	guard(mutex)(&ams643ye04_lock);

	if (ctx->powered)
		return 0;

	ret = ams643ye04_power_up(ctx);
	if (ret)
		return ret;

	ctx->hz = 60;
	if (ctx->handoff) {
		ctx->handoff = false;
		ctx->powered = true;
		dev_info(panel->dev, "Taking over already initialized panel\n");
		return 0;
	}

	ret = gpiod_direction_output(ctx->reset, 1);
	if (ret)
		goto err_power;
	msleep(10);
	ret = gpiod_direction_output(ctx->reset, 0);
	if (ret)
		goto err_power;
	msleep(1);
	ret = gpiod_direction_output(ctx->reset, 1);
	if (ret)
		goto err_power;
	msleep(10);

	mode_flags = dsi->mode_flags;
	dsi->mode_flags |= MIPI_DSI_MODE_LPM;
	ret = ams643ye04_init_sequence(dsi, ctx->srgb);
	dsi->mode_flags = mode_flags;
	if (ret) {
		dev_err(panel->dev, "Failed to initialize panel: %d\n", ret);
		goto err_power;
	}

	ctx->powered = true;
	dev_info(panel->dev, "Panel initialization sequence complete\n");
	return 0;

err_power:
	ams643ye04_power_down(ctx);
	return ret;
}

static int ams643ye04_unprepare(struct drm_panel *panel)
{
	struct ams643ye04 *ctx = container_of(panel, struct ams643ye04, panel);
	struct mipi_dsi_device *dsi = to_mipi_dsi_device(panel->dev);
	int ret;

	guard(mutex)(&ams643ye04_lock);

	if (!ctx->powered)
		return 0;

	ctx->display_on = false;
	ams_stop_sun(ctx);
	ams643ye04_fod_off(ctx, READ_ONCE(ctx->led.brightness));
	ret = mipi_dsi_dcs_enter_sleep_mode(dsi);
	if (ret)
		dev_err(panel->dev, "Failed to enter sleep mode: %d\n", ret);
	msleep(120);
	ams643ye04_power_down(ctx);
	return 0;
}

static const struct drm_panel_funcs ams643ye04_funcs = {
	.prepare = ams643ye04_prepare,
	.unprepare = ams643ye04_unprepare,
	.enable = ams643ye04_enable,
	.disable = ams643ye04_disable,
	.get_modes = ams643ye04_get_modes,
};

static int ams643ye04_brightness_set(struct ams643ye04 *ctx,
				     enum led_brightness value)
{
	struct mipi_dsi_device *dsi = to_mipi_dsi_device(ctx->panel.dev);

	if (!ctx->powered)
		return 0;
	if (!dsi->attached)
		return -ENODEV;
	/* Zero must stay off. Code 1 is reserved for vendor AOD. */
	if (value && value < AMS643YE04_MIN_BL)
		value = AMS643YE04_MIN_BL;
	return mipi_dsi_dcs_set_display_brightness_large(dsi, min_t(unsigned int, value, AMS_NORMAL));
}

static int ams643ye04_brightness(struct led_classdev *led, enum led_brightness value)
{
	struct ams643ye04 *ctx = container_of(led, struct ams643ye04, led);

	guard(mutex)(&ams643ye04_lock);
	if (ctx->doze)
		return 0;
	/* The LED core caches the requested value even while HBM owns 0x51. */
	if (ctx->fod == FOD_ON && value)
		return 0;
	if (ctx->fod != FOD_OFF)
		return ams643ye04_fod_off(ctx, value);
	if (value > AMS_NORMAL && led->max_brightness == AMS_SUN && ctx->display_on &&
	    ctx == ams643ye04_panel) {
		if (!ctx->sun_requested && ktime_get_boottime_seconds() >= ctx->sun_next) {
			ctx->sun_requested = true;
			mod_delayed_work(system_wq, &ctx->sun_monitor, 0);
		}
		if (ctx->sun_active)
			return 0;
	} else if (ctx->sun_active || ctx->sun_requested) {
		int ret = ams_stop_sun(ctx);

		if (ret)
			return ret;
	}
	return ams643ye04_brightness_set(ctx, value);
}

static int ams643ye04_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct ams643ye04 *ctx;
	int ret;

	ctx = devm_drm_panel_alloc(dev, struct ams643ye04, panel,
				   &ams643ye04_funcs, DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	ret = devm_delayed_work_autocancel(dev, &ctx->sun_guard, ams_sun_guard);
	if (ret)
		return ret;
	ret = devm_delayed_work_autocancel(dev, &ctx->sun_monitor, ams_sun_monitor);
	if (ret)
		return ret;

	ctx->panel.prepare_prev_first = true;
	ctx->dsc = ams643ye04_dsc;

	ctx->vmc = devm_regulator_get(dev, "VMC");
	if (IS_ERR(ctx->vmc))
		return dev_err_probe(dev, PTR_ERR(ctx->vmc), "Failed to get VMC\n");
	ctx->vddr = devm_regulator_get(dev, "vddr");
	if (IS_ERR(ctx->vddr))
		return dev_err_probe(dev, PTR_ERR(ctx->vddr), "Failed to get vddr\n");
	ctx->reset = devm_gpiod_get(dev, "reset", GPIOD_ASIS);
	if (IS_ERR(ctx->reset))
		return dev_err_probe(dev, PTR_ERR(ctx->reset), "Failed to get reset GPIO\n");
	ctx->handoff = regulator_is_enabled(ctx->vmc) > 0 &&
		       regulator_is_enabled(ctx->vddr) > 0 &&
		       gpiod_get_value(ctx->reset) > 0;

	ret = ams643ye04_power_up(ctx);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to power up panel\n");
	ret = devm_add_action_or_reset(dev, ams643ye04_power_down_action, ctx);
	if (ret)
		return ret;

	ret = devm_drm_panel_add(dev, &ctx->panel);
	if (ret)
		return ret;

	dsi->lanes = 4;
	dsi->format = MIPI_DSI_FMT_RGB888;
	dsi->mode_flags = MIPI_DSI_CLOCK_NON_CONTINUOUS;
	dsi->hs_rate = 460000000;
	dsi->dsc = &ctx->dsc;

	ret = mipi_dsi_attach(dsi);
	if (ret) {
		dsi->dsc = NULL;
		return dev_err_probe(dev, ret, "Failed to attach panel\n");
	}

	mipi_dsi_set_drvdata(dsi, ctx);
	ctx->led.name = "lcd-backlight";
	ctx->led.max_brightness = of_property_read_bool(dev->of_node, "oplus,sunlight-hbm") ?
				  AMS_SUN : AMS_NORMAL;
	ctx->led.groups = ams643ye04_led_groups;
	ctx->led.brightness_set_blocking = ams643ye04_brightness;
	ret = led_classdev_register(dev, &ctx->led);
	if (ret) {
		mipi_dsi_detach(dsi);
		dsi->dsc = NULL;
		return ret;
	}

	guard(mutex)(&ams643ye04_lock);
	ret = sysfs_group_change_owner(&ctx->led.dev->kobj, &ams643ye04_led_group,
				      KUIDT_INIT(1000), KGIDT_INIT(1000));
	if (ret)
		dev_warn(dev, "panel_state ownership failed: %d\n", ret);
	ams643ye04_panel = ctx;
	return 0;
}

static void ams643ye04_remove(struct mipi_dsi_device *dsi)
{
	struct ams643ye04 *ctx = mipi_dsi_get_drvdata(dsi);

	scoped_guard(mutex, &ams643ye04_lock) {
		ams_stop_sun(ctx);
		ams643ye04_panel = NULL;
		ctx->display_on = false;
		ams643ye04_fod_off(ctx, READ_ONCE(ctx->led.brightness));
	}
	led_classdev_unregister(&ctx->led);
	/* Host removal can detach the peripheral before driver unbind. */
	if (dsi->attached)
		mipi_dsi_detach(dsi);
	dsi->dsc = NULL;
}

static const struct of_device_id ams643ye04_of_match[] = {
	{ .compatible = "oplus_samsung_ams643ye04_1080p_dsi_cmd" },
	{ }
};
MODULE_DEVICE_TABLE(of, ams643ye04_of_match);

static struct mipi_dsi_driver ams643ye04_driver = {
	.probe = ams643ye04_probe,
	.remove = ams643ye04_remove,
	.driver = {
		.name = "panel-samsung-ams643ye04",
		.of_match_table = ams643ye04_of_match,
	},
};
module_mipi_dsi_driver(ams643ye04_driver);

MODULE_DESCRIPTION("Samsung AMS643YE04 DSI panel firmware handoff");
MODULE_IMPORT_NS("IIO_CONSUMER");
MODULE_LICENSE("GPL");
