// SPDX-License-Identifier: GPL-2.0
/* PEYM00 fourth-state DISP handoff. Only used with suspended clients and
 * an SMI/M4U snapshot. All MMIO windows are mapped before device noirq.
 */
#define pr_fmt(fmt) "ossi-disp: " fmt
#include <linux/export.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/of_address.h>
#include <linux/suspend.h>
#include "disp.h"

enum { SPM, INFRA, TOP, MM, AAL4, AAL5 };
static const struct {
	const char *compat;
	u32 address;
} bank[] = {
	[SPM] = { "mediatek,sleep", 0x10006000 },
	[INFRA] = { "mediatek,mt6893-infracfg_ao", 0x10001000 },
	[TOP] = { "mediatek,mt6893-topckgen", 0x10000000 },
	[MM] = { "mediatek,mt6893-mmsys", 0x14116000 },
	[AAL4] = { "mediatek,mdp_aal4", 0x14010000 },
	[AAL5] = { "mediatek,mdp_aal5", 0x14110000 },
};
static void __iomem *base[ARRAY_SIZE(bank)];
static bool ready, fault;
static unsigned int epoch;

unsigned int ossi_disp_epoch(void)
{
	return READ_ONCE(epoch);
}
EXPORT_SYMBOL_GPL(ossi_disp_epoch);

static inline u32 rd(unsigned int i, u16 off)
{
	return readl(base[i] + off);
}

static inline void wr(unsigned int i, u16 off, u32 value)
{
	writel(value, base[i] + off);
}

static int wait_mask(unsigned int i, u16 off, u32 mask, u32 expect)
{
	u32 v;

	return readl_poll_timeout_atomic(base[i] + off, v,
					 (v & mask) == expect, 2, 10000);
}

static int wait_power(bool on);
#include "disp_seq.h"

static int wait_power(bool on)
{
	bool ok;

	return read_poll_timeout_atomic(power_is, ok, ok, 2, 10000, false, on);
}

/* The PEYM00 route keeps two DMDP relays between CCORR and DISP_AAL.
 * They have no DRM component. Only touch the original bypass configuration
 * with both gates live. See 4.19 mtk_dmdp_aal_config / _bypass. */
static bool relays_ready(bool restore)
{
	static const struct { u16 offset; u32 value; } bypass[] = {
		{ 0x030, (540 << 16) | 2400 }, { 0x034, (540 << 16) | 2400 },
		{ 0x020, 0x400003 }, { 0x200, 0 }, { 0x53c, 0 }, { 0, 1 },
	};
	unsigned int pipe, i;

	if (rd(MM, 0x100) & GENMASK(7, 6))
		return false;
	for (pipe = AAL4; pipe <= AAL5; pipe++) {
		if (restore)
			for (i = 0; i < ARRAY_SIZE(bypass); i++)
				wr(pipe, bypass[i].offset, bypass[i].value);
		for (i = 0; i < ARRAY_SIZE(bypass); i++)
			if (rd(pipe, bypass[i].offset) != bypass[i].value)
				return false;
	}
	return true;
}

bool ossi_disp_off(void)
{
	return ready && tx.power && power_is(false) && rd(SPM, CTL) == CTL_OFF;
}

int ossi_disp_restore(void)
{
	bool lost = tx.lost;
	int ret;

	if (!tx.active)
		return 0;
	ret = power_up();
	if (ret) {
		/* One bounded retry. Do not touch MMIO inside a fenced domain. */
		ret = power_up();
		if (ret) {
			fault = true;
			pr_err("restore=%d ctl=%08x power=%u sram=%u\n",
			       ret, rd(SPM, CTL), tx.power, tx.sram);
			return ret;
		}
	}
	if (lost && !relays_ready(true)) {
		fault = true;
		pr_err("DMDP relay restore failed\n");
		return -EIO;
	}
	pr_info("restored ctl=%08x smi=%08x\n", rd(SPM, CTL), rd(MM, 0x110));
	return 0;
}

int ossi_disp_prepare(void)
{
	int ret;

	if (!ready || pm_suspend_target_state != PM_SUSPEND_TO_IDLE)
		return -ENODEV;
	if (fault || tx.active)
		return -EIO;
	if (!idle() || !relays_ready(false))
		return -EBUSY;
	ret = power_down();
	/* Reset can already have destroyed the image before an ACK timeout. */
	if (tx.lost)
		WRITE_ONCE(epoch, epoch + 1);
	if (ret) {
		int undo;

		pr_warn("veto=%d ctl=%08x sta=%08x req=%08x/%08x cg=%08x/%08x/%08x\n",
			ret, rd(SPM, CTL), rd(SPM, 0x16c), rd(SPM, 0x114), rd(SPM, 0x118),
			tx.cg[0], tx.cg[1], tx.cg[2]);
		undo = ossi_disp_restore();
		return undo ?: ret;
	}
	pr_info("off ctl=%08x added=%08x/%08x/%08x/%08x\n",
		rd(SPM, CTL), tx.added[0], tx.added[1], tx.added[2], tx.added[3]);
	return 0;
}

static bool retained_disp(struct device_node *mm)
{
	struct of_phandle_args spec;
	bool found = false;

	if (of_parse_phandle_with_args(mm, "power-domains", "#power-domain-cells", 0, &spec))
		return false;
	if (of_device_is_compatible(spec.np, "mediatek,mt6893-power-controller") &&
	    spec.args_count == 1 && spec.args[0] == 16) {
		for_each_available_child_of_node_scoped(spec.np, child) {
			u32 id;

			if (!of_property_read_u32(child, "reg", &id) && id == 16)
				found = of_property_read_bool(child, "oplus,retain-boot-power");
		}
	}
	of_node_put(spec.np);
	return found;
}

static int __init disp_handoff_init(void)
{
	int i;

	if (!of_machine_is_compatible("oplus,21061") ||
	    !of_machine_is_compatible("oplus,ossi") ||
	    !of_machine_is_compatible("mediatek,mt6893"))
		return 0;
	for (i = 0; i < ARRAY_SIZE(bank); ++i) {
		struct device_node *np __free(device_node) =
			of_find_compatible_node(NULL, NULL, bank[i].compat);
		struct resource r;

		if (!np || of_address_to_resource(np, 0, &r) ||
		    r.start != bank[i].address || resource_size(&r) < SZ_4K ||
		    (i == MM && !retained_disp(np)))
			goto fail;
		base[i] = ioremap(r.start, SZ_4K);
		if (!base[i])
			goto fail;
	}
	ready = true;
	pr_info("retained domain available\n");
	return 0;
fail:
	while (i)
		iounmap(base[--i]);
	pr_warn("retained domain unavailable\n");
	return 0;
}
late_initcall(disp_handoff_init);
