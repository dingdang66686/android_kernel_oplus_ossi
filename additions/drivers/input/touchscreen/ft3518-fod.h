// SPDX-License-Identifier: GPL-2.0-only
/* OPlus 6.6 touchpanel_common_driver.c and Focal/ft3518/focal_drivers_ft3518.c.
 * Keep the Goodix userspace ABI. Normal Android touch input stays independent.
 */
#include <linux/cred.h>
#include <linux/proc_fs.h>
#include <linux/unaligned.h>

#define FTS_REG_FOD_EN		0xcf
#define FTS_REG_FOD_INFO	0xe1
#define FTS_EVENT_FOD		0x26

#include "ft3518-wake.h"

extern int gf_ossi_tp_event(bool down, u8 area, u16 x, u16 y);

static void ft3518_fod_irq(struct edt_ft5x06_ts_data *ts)
{
	typeof(&gf_ossi_tp_event) event;
	u8 val[9];
	bool down;

	lockdep_assert_held(&ts->ft_lock);
	if (!ts->fod_mode ||
	    regmap_bulk_read(ts->regmap, FTS_REG_FOD_INFO, val, sizeof(val)) ||
	    val[1] != FTS_EVENT_FOD || val[8] > 1)
		return;

	down = !val[8];
	if (ts->fod_down == down)
		return;
	/* Non-UFF Android delivers both edges through HIDL. Only a legacy
	 * Goodix build exports the extra hardware-to-HAL relay.
	 */
	event = symbol_get(gf_ossi_tp_event);
	if (event) {
		int ret = event(down, val[2], get_unaligned_be16(val + 4),
				get_unaligned_be16(val + 6));

		symbol_put(gf_ossi_tp_event);
		if (ret)
			return;
	}
	ts->fod_down = down;
}

static int ft3518_fod_set(struct edt_ft5x06_ts_data *ts, unsigned int mode)
{
	int ret;

	guard(mutex)(&ts->ft_lock);
	/* Original fts_enable_fingerprint_underscreen changes only bit 1. */
	ret = ft3518_fod_enable(ts, mode);
	if (ret)
		return ret;
	ts->fod_mode = mode;
	if (!mode)
		ts->fod_down = false;
	return 0;
}

static ssize_t ft3518_fod_write(struct file *file, const char __user *buf,
				size_t count, loff_t *ppos)
{
	unsigned int mode;
	int ret;

	if (!uid_eq(current_euid(), KUIDT_INIT(1000)))
		return -EACCES;
	if (!count || count > 2 || kstrtouint_from_user(buf, count, 10, &mode) || mode > 2)
		return -EINVAL;
	ret = ft3518_fod_set(pde_data(file_inode(file)), mode);
	return ret ? ret : (ssize_t)count;
}

static ssize_t ft3518_fod_read(struct file *file, char __user *buf, size_t count,
			       loff_t *ppos)
{
	struct edt_ft5x06_ts_data *ts = pde_data(file_inode(file));
	char state[4];
	int len;

	guard(mutex)(&ts->ft_lock);
	len = scnprintf(state, sizeof(state), "%u\n", ts->fod_mode);
	return simple_read_from_buffer(buf, count, ppos, state, len);
}

static const struct proc_ops ft3518_fod_ops = {
	.proc_read = ft3518_fod_read,
	.proc_write = ft3518_fod_write,
};

static void ft3518_fod_remove(void *data)
{
	struct edt_ft5x06_ts_data *ts = data;

	scoped_guard(mutex, &ft3518_panel_lock) {
		ft3518_panel = NULL;
	}
	proc_remove(ts->fod_dir);
	ft3518_screen(ts, false);
	/* Same teardown as __wake_up_pollfree, which ACK does not export. */
	__wake_up(&ts->wake_wait, TASK_NORMAL, 0, poll_to_key(EPOLLHUP | POLLFREE));
	synchronize_rcu();
	if (ts->fod_mode)
		ft3518_fod_set(ts, 0);
}

static int ft3518_fod_install(struct edt_ft5x06_ts_data *ts)
{
	struct proc_dir_entry *entry;

	ts->fod_dir = proc_mkdir("touchpanel", NULL);
	if (!ts->fod_dir)
		return -ENOMEM;
	entry = proc_create_data("fp_enable", 0600, ts->fod_dir, &ft3518_fod_ops, ts);
	if (!entry) {
		proc_remove(ts->fod_dir);
		return -ENOMEM;
	}
	proc_set_user(entry, KUIDT_INIT(1000), KGIDT_INIT(1000));
	ts->panel_hz = 60;
	init_waitqueue_head(&ts->wake_wait);
	entry = proc_create_data("wake_gesture", 0600, ts->fod_dir, &ft3518_wake_ops, ts);
	if (!entry) {
		proc_remove(ts->fod_dir);
		return -ENOMEM;
	}
	proc_set_user(entry, KUIDT_INIT(1000), KGIDT_INIT(1000));
	scoped_guard(mutex, &ft3518_panel_lock) {
		ft3518_panel = ts;
	}
	return devm_add_action_or_reset(&ts->client->dev, ft3518_fod_remove, ts);
}
