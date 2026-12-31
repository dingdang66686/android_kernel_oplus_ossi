// SPDX-License-Identifier: GPL-2.0-only
/* One command CRTC. Only an accepted atomic commit with a tagged mask may enable
 * optical illumination. A raw HAL press or a regular frame cannot do so.
 */
#include <linux/cred.h>
#include <linux/delay.h>
#include <linux/module.h>
#include <linux/sysfs.h>
#include <drm/drm_vblank_work.h>

extern int gf_ossi_ui_event(bool ready);

static DEFINE_MUTEX(ofp_lock);
static struct drm_vblank_work ofp_te;
static struct drm_crtc *ofp_crtc;
static bool ofp_installed, ofp_pressed, ofp_ready, ofp_draining;
static unsigned long ofp_expiry;
static u64 ofp_target, ofp_command_te;
static u32 ofp_serial, ofp_pending, ofp_fb;
static bool ofp_boost, ofp_restoring;
typedef int (*ofp_submit_t)(void *, const u8 (*)[4], unsigned int);
extern int ams643ye04_ossi_fod(bool enable, ofp_submit_t submit, void *frame);

struct ofp_frame {
	struct drm_crtc *crtc;
	struct drm_framebuffer *fb;
	const struct drm_framebuffer *mask;
	bool submitted;
	int status;
};

static int ofp_submit(void *data, const u8 (*cmds)[4], unsigned int count);

/* OPlus OFP v2, oplus_ofp_hbm_wait_handle: a fresh TE plus half a
 * frame and 500 us before HBM ON. Never delay a release. */
static unsigned int cmd_refresh;
static unsigned int ofp_frame_us(void)
{
	return DIV_ROUND_CLOSEST(USEC_PER_SEC, READ_ONCE(cmd_refresh) == 120 ? 120U : 60U);
}
static unsigned int fod_phase = 50;
module_param(fod_phase, uint, 0600);
MODULE_PARM_DESC(fod_phase, "HBM entry phase, 50 applies the OFP v2 offset");

static bool ofp_align(struct drm_crtc *crtc)
{
	u64 start = drm_crtc_vblank_count(crtc);
	unsigned int phase = READ_ONCE(fod_phase);
	unsigned int frame_us = ofp_frame_us();
	ktime_t stamp;
	s64 delay;

	if (!phase)
		return true;
	if (wait_event_hrtimeout(*drm_crtc_vblank_waitqueue(crtc),
			drm_crtc_vblank_count(crtc) != start,
			ns_to_ktime(2 * frame_us * NSEC_PER_USEC)))
		return false;
	drm_crtc_vblank_count_and_time(crtc, &stamp);
	delay = frame_us * min(phase, 75U) / 100 + 500 -
		ktime_us_delta(ktime_get(), stamp);
	if (delay > 0 && delay < frame_us)
		usleep_range(delay, delay + 100);
	return true;
}

static int ofp_panel(bool enable, struct ofp_frame *frame)
{
	typeof(&ams643ye04_ossi_fod) set = symbol_get(ams643ye04_ossi_fod);
	int ret;

	if (!set)
		return -ENODEV;
	ret = set(enable, frame ? ofp_submit : NULL, frame);
	if (ret && !enable)
		ret = set(false, NULL, NULL);
	symbol_put(ams643ye04_ossi_fod);
	if (ret)
		pr_warn_ratelimited("ossi-fod panel=%d error=%d\n", enable, ret);
	else if (!frame && ofp_crtc)
		pr_info("ossi-fod direct off te=%llu\n", drm_crtc_vblank_count(ofp_crtc));
	return ret;
}

static int ofp_notify(bool ready)
{
	typeof(&gf_ossi_ui_event) event = symbol_get(gf_ossi_ui_event);
	int ret;

	if (!event)
		return -ENODEV;
	ret = event(ready);
	symbol_put(gf_ossi_ui_event);
	return ret;
}

static void ofp_request(u32 serial)
{
	lockdep_assert_held(&ofp_lock);
	if (ofp_pending == serial)
		return;
	WRITE_ONCE(ofp_pending, serial);
	sysfs_notify(kernel_kobj, "oplus_display", "fod_frame");
}

static void ofp_clear_frame(struct ofp_frame *frame)
{
	lockdep_assert_held(&ofp_lock);
	ofp_request(0);
	ofp_target = 0;
	ofp_fb = 0;
	ofp_pressed = false;
	if (ofp_boost && !ofp_panel(false, frame)) {
		ofp_boost = false;
		ofp_restoring = !!ofp_crtc;
	}
	if (ofp_ready) {
		ofp_ready = false;
		ofp_notify(false);
	}
}

static void ofp_clear(void)
{
	ofp_clear_frame(NULL);
}

static void ofp_timeout(struct work_struct *work)
{
	scoped_guard(mutex, &ofp_lock) {
		if (!ofp_crtc || time_before(jiffies, ofp_expiry))
			return;
		if (ofp_boost)
			pr_info("ossi-fod timeout te=%llu\n", drm_crtc_vblank_count(ofp_crtc));
		ofp_draining = true;
		ofp_clear();
	}

	/* If TE stopped, discard its pending work and release the vblank ref. */
	drm_vblank_work_cancel_sync(&ofp_te);
	guard(mutex)(&ofp_lock);
	ofp_draining = false;
}

static DECLARE_DELAYED_WORK(ofp_watchdog, ofp_timeout);

static void ofp_timeout_after(unsigned int ms)
{
	ofp_expiry = jiffies + msecs_to_jiffies(ms);
	mod_delayed_work(system_wq, &ofp_watchdog, msecs_to_jiffies(ms));
}

/* Runs in the DRM vblank worker, never in the TE IRQ. */
static void ofp_te_done(struct kthread_work *work)
{
	guard(mutex)(&ofp_lock);
	if (!ofp_crtc || !ofp_target ||
	    drm_crtc_vblank_count(ofp_crtc) < ofp_target)
		return;
	if (time_after_eq(jiffies, ofp_expiry)) {
		ofp_clear();
		return;
	}
	if (ofp_notify(true)) {
		ofp_clear();
		return;
	}
	ofp_target = 0;
	ofp_ready = true;
	pr_info("ossi-fod ready te=%llu\n", drm_crtc_vblank_count(ofp_crtc));
	/* Do not extend the original one-second press deadline. */
}

/* Consume one HWC tag per scanout. Restore normal panel mode before
 * any unmasked frame, including fallback and failed HWC requests. */
static bool ofp_begin(struct ofp_frame *frame,
		      u32 *serial, bool have_te)
{
	struct drm_crtc *crtc = frame->crtc;
	const struct drm_framebuffer *fb = frame->mask ?: frame->fb;
	bool masked = frame->mask || fb->format->format == DRM_FORMAT_XRGB8888;
	u32 pending = READ_ONCE(ofp_pending);

	/* Do not hold the state lock during the wait. A release can still
	 * revoke this tag, and off, abort and timeout never wait for phase. */
	bool entering = have_te && pending && !READ_ONCE(ofp_boost) &&
			READ_ONCE(ofp_fb) == fb->base.id &&
			masked;

	if (entering && !ofp_align(crtc))
		return false;

	guard(mutex)(&ofp_lock);
	*serial = 0;
	if (entering && (pending != ofp_pending || ofp_crtc != crtc ||
			 time_after_eq(jiffies + msecs_to_jiffies(100), ofp_expiry)))
		return false;
	/* Release may race a copy between fod_mark and atomic commit.
	 * Never turn HBM off on that last masked buffer. Consume its tag
	 * and leave restoration to the next ordinary frame or watchdog.
	 */
	if (!ofp_pending && ofp_boost && ofp_fb == fb->base.id) {
		ofp_fb = 0;
		return false;
	}
	if (have_te && ofp_pending && ofp_fb == fb->base.id &&
	    masked &&
	    time_before(jiffies, ofp_expiry)) {
		ofp_fb = 0;
		/* Match the stock atomic flush ordering. The previous transfer
		 * has drained and the tagged FB is committed. The same DSI
		 * pipeline will start the new transfer on the next TE.
		 */
		if (!ofp_boost) {
			ofp_restoring = false;
			ofp_boost = true;
			if (!entering || ofp_panel(true, frame) || time_after_eq(jiffies, ofp_expiry)) {
				ofp_clear();
				return false;
			}
		}
		*serial = ofp_pending;
		return true;
	}
	ofp_fb = 0;
	if (ofp_target || ofp_boost)
		ofp_clear_frame(have_te ? frame : NULL);
	return !ofp_boost;
}

static void ofp_present(struct drm_crtc *crtc, u32 serial, int status)
{
	guard(mutex)(&ofp_lock);
	if (!serial && ofp_restoring) {
		ofp_restoring = false;
		pr_info("ossi-fod normal done te=%llu ret=%d\n",
			drm_crtc_vblank_count(crtc), status);
	}
	if (ofp_crtc != crtc || !serial || serial != ofp_pending)
		return;
	if (status || time_after_eq(jiffies, ofp_expiry)) {
		ofp_clear();
		return;
	}
	if (!ofp_boost || ofp_target || ofp_ready)
		return;

	/* Stock mtk_wait_TE(2) starts after HBM, not after the frame.
	 * Never arm until the matching transfer completes. A late completion
	 * can queue immediately, without charging a third TE to the press.
	 */
	pr_info("ossi-fod mask done te=%llu\n", drm_crtc_vblank_count(crtc));
	ofp_target = ofp_command_te + 2;
	if (drm_vblank_work_schedule(&ofp_te, ofp_target, false) <= 0)
		ofp_clear();
}

static ssize_t ofp_frame_show(struct kobject *obj, struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n", READ_ONCE(ofp_pending));
}

static ssize_t ofp_frame_store(struct kobject *obj, struct kobj_attribute *attr,
			       const char *buf, size_t count)
{
	u32 serial, fb;

	if (!uid_eq(current_euid(), KUIDT_INIT(1000)))
		return -EACCES;
	if (sscanf(buf, "%u %u", &serial, &fb) != 2 || !serial || !fb)
		return -EINVAL;
	guard(mutex)(&ofp_lock);
	if (serial != ofp_pending || time_after_eq(jiffies, ofp_expiry))
		return -EAGAIN;
	ofp_fb = fb;
	return count;
}

static ssize_t ofp_store(struct kobject *obj, struct kobj_attribute *attr,
			 const char *buf, size_t count)
{
	bool hbm = !strcmp(attr->attr.name, "hbm");
	unsigned int value;

	/* Also enforce the HAL UID if a legacy init script widens the mode. */
	if (!uid_eq(current_euid(), KUIDT_INIT(1000)))
		return -EACCES;
	if (kstrtouint(buf, 10, &value) || value > (hbm ? 2 : 1))
		return -EINVAL;

	guard(mutex)(&ofp_lock);
	if (!value) {
		/* Stop acquisition now. SurfaceFlinger can still be composing
		 * at 60 Hz during 120 Hz capture. Allow one invalidation and
		 * one present at that cadence, not one panel TE. The first
		 * normal commit restores immediately. Keep the press deadline.
		 */
		if (ofp_boost && ofp_ready && ofp_pending) {
			unsigned int wait_ms = DIV_ROUND_UP(2 * MSEC_PER_SEC, 60U);

			pr_info("ossi-fod release te=%llu\n", drm_crtc_vblank_count(ofp_crtc));
			ofp_request(0);
			/* Keep any tag already issued to the blocking HWC copy. */
			ofp_ready = false;
			if (time_before(jiffies + msecs_to_jiffies(wait_ms), ofp_expiry))
				ofp_timeout_after(wait_ms);
			ofp_notify(false);
			pr_info("ossi-fod notified te=%llu\n", drm_crtc_vblank_count(ofp_crtc));
			return count;
		}
		if (ofp_boost && !ofp_pending && !ofp_pressed)
			return count;
		ofp_clear();
		return count;
	}
	if (!ofp_crtc)
		return -EHOSTDOWN;
	if (ofp_draining)
		return -EAGAIN;
	if (!hbm) {
		ofp_clear();
		if (ofp_boost)
			return -EIO;
		ofp_pressed = true;
		ofp_timeout_after(1000);
	} else {
		if (!ofp_pressed || time_after_eq(jiffies, ofp_expiry))
			return -EAGAIN;
		ofp_pressed = false;
		if (!++ofp_serial)
			ofp_serial++;
		ofp_request(ofp_serial);
	}
	return count;
}

static struct kobj_attribute ofp_press_attr =
	__ATTR(oplus_notify_fppress, 0200, NULL, ofp_store);
static struct kobj_attribute ofp_hbm_attr = __ATTR(hbm, 0200, NULL, ofp_store);
static struct kobj_attribute ofp_frame_attr =
	__ATTR(fod_frame, 0600, ofp_frame_show, ofp_frame_store);
static struct attribute *ofp_attrs[] = {
	&ofp_frame_attr.attr,
	&ofp_press_attr.attr, &ofp_hbm_attr.attr, NULL,
};
static const struct attribute_group ofp_group = {
	.name = "oplus_display",
	.attrs = ofp_attrs,
};

static void ofp_install(struct drm_crtc *crtc)
{
	int ret = sysfs_create_group(kernel_kobj, &ofp_group);

	if (!ret) {
		ret = sysfs_group_change_owner(kernel_kobj, &ofp_group,
					       KUIDT_INIT(1000), KGIDT_INIT(1000));
		if (ret)
			sysfs_remove_group(kernel_kobj, &ofp_group);
	}
	if (ret)
		drm_warn(crtc->dev, "Cannot register fingerprint UI sync: %d\n", ret);
	else
		ofp_installed = true;
}

static void ofp_enable(struct drm_crtc *crtc)
{
	guard(mutex)(&ofp_lock);
	if (ofp_installed && !ofp_crtc) {
		drm_vblank_work_init(&ofp_te, crtc, ofp_te_done);
		ofp_crtc = crtc;
	}
}

static void ofp_disable(void)
{
	scoped_guard(mutex, &ofp_lock) {
		if (!ofp_crtc)
			return;
		ofp_crtc = NULL;
		ofp_restoring = false;
		ofp_clear();
	}
	/* Both workers take ofp_lock. Drain them outside that lock. */
	cancel_delayed_work_sync(&ofp_watchdog);
	drm_vblank_work_cancel_sync(&ofp_te);
}

static void ofp_remove(void)
{
	if (ofp_installed) {
		sysfs_remove_group(kernel_kobj, &ofp_group);
		ofp_installed = false;
		ofp_disable();
	}
}
