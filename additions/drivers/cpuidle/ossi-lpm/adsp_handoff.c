// SPDX-License-Identifier: GPL-2.0
/*
 * PEYM00 only. Temporarily retain the two stalled, never-started boot
 * DSPs. An active firmware must instead use its own suspend IPI and ACK.
 * See kernel_mtk6893/drivers/misc/mediatek/adsp/mt6885/adsp_{reg.h,platform.c}
 * and drivers/clk/mediatek/clk-mt6885-pg.c.
 */
#define pr_fmt(fmt) "ossi-adsp: " fmt
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/moduleparam.h>
#include <linux/of_address.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/suspend.h>
#include "adsp_handoff.h"

static bool armed;
module_param_named(adsp_handoff, armed, bool, 0600);

enum { SPM, INFRA, TOP, PLL, SCP, DSP };
static const struct {
	const char *compat;
	u32 addr;
} banks[] = {
	[SPM] = { "mediatek,sleep", 0x10006000 },
	[INFRA] = { "mediatek,mt6893-infracfg_ao", 0x10001000 },
	[TOP] = { "mediatek,mt6893-topckgen", 0x10000000 },
	[PLL] = { "mediatek,mt6893-apmixedsys", 0x1000c000 },
	[SCP] = { "mediatek,mt6893-scp_adsp", 0x10720000 },
	[DSP] = { "mediatek,adsp_common", 0x10800000 },
};
static void __iomem *base[ARRAY_SIZE(banks)];
static struct platform_device *owners[3];
static struct clk *scp_sel;
static bool scp_held;
static bool ready, fault;
static unsigned int held;

#define DOMAIN      BIT(22)
#define AXI         BIT(3)
#define WAIT_US     10000
#define RD(bank, reg) readl(base[bank] + (reg))

static u32 read_ctl(void)
{
	return RD(SPM, 0x358);
}

static void update_ctl(u32 bit, bool on)
{
	u32 v = read_ctl();

	writel(on ? v | bit : v & ~bit, base[SPM] + 0x358);
}

static bool power_is(bool on)
{
	u32 a = RD(SPM, 0x16c), b = RD(SPM, 0x170);

	return on ? !!(a & b & DOMAIN) : !((a | b) & DOMAIN);
}

static int wait_power(bool on)
{
	bool ok;

	return read_poll_timeout_atomic(power_is, ok, ok, 2, WAIT_US, false, on);
}

static int wait_sram(bool on)
{
	u32 ctl;

	return read_poll_timeout_atomic(read_ctl, ctl, !!(ctl & BIT(13)) == on,
					2, WAIT_US, false);
}

static bool protected_is(bool on)
{
	u32 req = RD(INFRA, 0x710), ack = RD(INFRA, 0x724);

	return on ? !!(req & ack & AXI) : !((req | ack) & AXI);
}

static int protect_bus(bool on)
{
	bool ok;

	/* Write-one set / clear, do not change any other domain's fence. */
	writel(AXI, base[INFRA] + (on ? 0x714 : 0x718));
	return read_poll_timeout_atomic(protected_is, ok, ok, 2, WAIT_US, false, on);
}

static bool domain_ready(void);
#include "adsp_seq.h"

static bool domain_ready(void)
{
	/* SCP DVFS now parks the mux on MAINPLL/12 instead of 26 MHz.
	 * Keep the selected parent. Never read behind a gated bridge. */
	u32 scp = RD(TOP, 0x10) & 0x870000;

	return (RD(SPM, 0) & BIT(0)) && power_is(true) && read_ctl() == ADSP_ON &&
	       scp_held && (scp == 0 || scp == 0x020000) &&
	       (RD(TOP, 0xe0) & 0x8700) == 0x600 &&
	       (RD(PLL, 0x370) & BIT(0)) && (RD(PLL, 0x37c) & 3) == 1 &&
	       !(RD(SCP, 0x180) & BIT(0));
}

static bool boot_stalled(void)
{
	/* ADSP_A/B_RUNSTALL, AXI idle and neither core in firmware WFI.
	 * Do not read DSP config while the bridge is isolated. */
	return protected_is(false) && domain_ready() &&
	       !(RD(SPM, 0x118) & GENMASK(9, 5)) &&
	       RD(DSP, 0x00) == 0 && (RD(DSP, 0xc) >> 30) == 3 &&
	       (RD(DSP, 0x158) & 7) == BIT(2) &&
	       !RD(DSP, 0x44) && !RD(DSP, 0x48) && !RD(DSP, 0x4c) &&
	       !((RD(DSP, 0x68) | RD(DSP, 0x7c)) & BIT(31));
}

static void unlock_owners(void)
{
	if (scp_held) {
		clk_disable_unprepare(scp_sel);
		scp_held = false;
	}
	while (held)
		device_unlock(&owners[--held]->dev);
}

int ossi_adsp_restore(void)
{
	int ret;

	if (!held)
		return 0;
	ret = resume_dormant();
	/* MT6885 adsp_mt_clr_sw_reset(). Dormant restores the domain, but
	 * SW_RSTN comes back as A_SW_RSTN | B_SW_RSTN (0x11 | 0x22).
	 * Restore the verified boot value only while both cores are stalled.
	 * Never start firmware or touch the clock controls here. */
	if (!ret && protected_is(false) && domain_ready() &&
	    (RD(DSP, 0xc) >> 30) == 3 && RD(DSP, 0) == 0x33) {
		writel(0, base[DSP]);
		udelay(2);
	}
	if (!ret && !boot_stalled())
		ret = -EIO;
	if (ret) {
		fault = true;
		WRITE_ONCE(armed, false);
		pr_err("restore failed %d step=%u ctl=%08x prot=%08x/%08x\n",
		       ret, step, read_ctl(), RD(INFRA, 0x710), RD(INFRA, 0x724));
	} else {
		pr_info("restored ctl=%08x\n", read_ctl());
	}
	unlock_owners();
	return ret;
}

int ossi_adsp_prepare(void)
{
	int ret = -EBUSY;

	if (fault)
		return -EIO;
	if (!READ_ONCE(armed))
		return 0;
	if (!ready || pm_suspend_target_state != PM_SUSPEND_TO_IDLE)
		return -ENODEV;
	if (held)
		return -EBUSY;
	/* DPM has suspended devices. Exclude binding until platform wake.
	 * These are device mutex trylocks, not spinlocks across s2idle. */
	while (held < ARRAY_SIZE(owners)) {
		struct device *dev = &owners[held]->dev;

		if (!device_trylock(dev))
			goto reject;
		held++;
		if (!device_is_registered(dev) || dev->driver || dev->pm_domain)
			goto reject;
	}
	/* PEYM00 adsp_enable_clock(): get SCP before accessing ADSP CG.
	 * Pin the reference until bus protection and reset are restored. */
	if (clk_prepare_enable(scp_sel))
		goto reject;
	scp_held = true;
	if (!boot_stalled())
		goto reject;
	udelay(2);
	if (!boot_stalled())
		goto reject;
	ret = enter_dormant();
	if (ret) {
		int restore = ossi_adsp_restore();

		WRITE_ONCE(armed, false);
		pr_err("dormant failed %d restore=%d\n", ret, restore);
		return restore ?: ret;
	}
	pr_info("dormant ctl=%08x\n", read_ctl());
	return 0;
reject:
	pr_warn("boot handoff rejected owners=%u\n", held);
	WRITE_ONCE(armed, false);
	unlock_owners();
	return ret;
}

static int __init adsp_init_handoff(void)
{
	struct device_node *np;
	static const char * const compat[] = {
		"mediatek,adsp_common", "mediatek,adsp_core_0", "mediatek,adsp_core_1",
	};
	int i;

	if (!of_machine_is_compatible("oplus,21061") || !of_machine_is_compatible("oplus,ossi") ||
	    !of_machine_is_compatible("mediatek,mt6893"))
		return 0;
	/* A future genpd taking domain 18 supersedes this handoff. */
	for_each_compatible_node(np, NULL, "mediatek,mt6893-power-controller") {
		for_each_available_child_of_node_scoped(np, child) {
			u32 id;

			if (!of_property_read_u32(child, "reg", &id) && id == 18) {
				of_node_put(np);
				return 0;
			}
		}
	}
	for (i = 0; i < ARRAY_SIZE(owners); i++) {
		struct device_node *n __free(device_node) = of_find_compatible_node(NULL, NULL, compat[i]);

		if (!n || !(owners[i] = of_find_device_by_node(n)))
			goto fail;
	}
	for (i = 0; i < ARRAY_SIZE(banks); i++) {
		struct device_node *n __free(device_node) = of_find_compatible_node(NULL, NULL, banks[i].compat);
		struct resource r;

		if (!n || of_address_to_resource(n, 0, &r) ||
		    r.start != banks[i].addr || resource_size(&r) < SZ_4K)
			goto fail;
		base[i] = ioremap(r.start, SZ_4K);
		if (!base[i])
			goto fail;
	}
	scp_sel = of_clk_get_by_name(owners[0]->dev.of_node, "clk_top_scp_sel");
	if (IS_ERR(scp_sel))
		goto fail;
	ready = true;
	pr_info("boot handoff available\n");
	return 0;
fail:
	for (i = 0; i < ARRAY_SIZE(banks); i++)
		if (base[i])
			iounmap(base[i]);
	for (i = 0; i < ARRAY_SIZE(owners); i++)
		if (owners[i])
			put_device(&owners[i]->dev);
	pr_warn("handoff unavailable\n");
	return 0;
}
late_initcall(adsp_init_handoff);
