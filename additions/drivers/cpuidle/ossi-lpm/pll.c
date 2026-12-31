// SPDX-License-Identifier: GPL-2.0
/*
 * MT6893/PEYM00. Reuse the existing CCF PLL and mux operations, including
 * reset-bar sequencing and the CLK_CFG update latch. Read-only MMIO checks
 * follow MT6885 clkchk, clk-mt6885-pg and MT6893 GPUFreq clock parking.
 */
#define pr_fmt(fmt) "ossi-pll: " fmt
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/export.h>
#include <linux/io.h>
#include <linux/mutex.h>
#include <linux/of_address.h>
#include <linux/suspend.h>
#include "../../clk/mediatek/ossi/mt6893-clk.h"
#include "disp.h"
#include "pll.h"

static DEFINE_MUTEX(disp_lock);
static struct clk *disp;
static bool disp_parked;

int ossi_disp_clock_register(struct clk *shared)
{
	guard(mutex)(&disp_lock);
	if (disp || strcmp(__clk_get_name(shared), "disp_ck"))
		return -EINVAL;
	disp = shared;
	return 0;
}
EXPORT_SYMBOL_GPL(ossi_disp_clock_register);

bool ossi_disp_clock_unregister(struct clk *shared)
{
	guard(mutex)(&disp_lock);
	if (WARN_ON(disp != shared))
		return false;
	disp = NULL;
	return !disp_parked;
}
EXPORT_SYMBOL_GPL(ossi_disp_clock_unregister);

enum { MFG, MSDC, UNIV, MM, NR_PLL };
static struct {
	unsigned int id, con0;
	struct clk *clk;
	u32 pcw;
	bool held;
} pll[NR_PLL] = {
	[MFG]  = { CLK_APMIXED_MFGPLL,  0x268 },
	[MSDC] = { CLK_APMIXED_MSDCPLL, 0x350 },
	[UNIV] = { CLK_APMIXED_UNIVPLL, 0x308 },
	[MM]   = { CLK_APMIXED_MMPLL,   0x360 },
};
#define FIRST CLK_TOP_AXI_SEL
#define LAST CLK_TOP_DVFSRC_SEL
static struct {
	struct clk *clk, *old;
	u8 before;
} mux[LAST - FIRST + 1];
static struct clk *osc, *sub;
static void __iomem *spm, *top, *analog;
static bool ready, active, fault;

/* stage.py checks the consecutive CLK_CFG byte layout against the provider. */
static u8 cfg(int id)
{
	unsigned int i = id - FIRST;

	return readl(top + (1 + i / 4) * 0x10) >> ((i % 4) * 8);
}

static int disp_clock_park(bool suspend)
{
	int ret;

	guard(mutex)(&disp_lock);
	if (disp_parked == suspend)
		return 0;
	if (!disp)
		return -ENODEV;
	if (suspend) {
		if (!ossi_disp_off() || __clk_get_enable_count(disp) != 1 ||
		    (cfg(CLK_TOP_DISP_SEL) & BIT(7)))
			return -EBUSY;
		clk_disable_unprepare(disp);
	} else {
		ret = clk_prepare_enable(disp);
		if (ret)
			return ret;
	}
	disp_parked = suspend;
	return !!(cfg(CLK_TOP_DISP_SEL) & BIT(7)) == suspend ? 0 : -EIO;
}

static bool pll_on(int i)
{
	void __iomem *base = analog + pll[i].con0;
	u32 mask = BIT(0);

	if (i == UNIV || i == MM)
		mask |= BIT(23); /* RST_BAR */
	return (readl(base) & mask) == mask && (readl(base + 12) & 3) == 1;
}

static bool pll_valid(int i)
{
	return pll_on(i) && (readl(analog + pll[i].con0 + 4) & ~BIT(31)) == pll[i].pcw;
}

static int take(int i)
{
	int ret;

	if (!pll[i].held) {
		ret = clk_prepare_enable(pll[i].clk);
		if (ret)
			return ret;
		pll[i].held = true;
	}
	return pll_valid(i) ? 0 : -EIO;
}

static void drop(int i)
{
	if (pll[i].held) {
		clk_disable_unprepare(pll[i].clk);
		pll[i].held = false;
	}
}

/* GPUFreq and the boot MSDC muxes depend on already-running PLLs even at
 * CCF count zero. Adopt one reference for each once, never one per cycle.
 * The temporary multimedia holds pass back to their real owners on finish.
 */
void ossi_pll_finish(void)
{
	if (fault || active)
		return;
	for (int i = UNIV; i <= MM; i++)
		if (pll[i].held && __clk_get_enable_count(pll[i].clk) > 1)
			drop(i);
}

int ossi_pll_hold(void)
{
	u32 domains;
	int i, ret;

	if (!ready || fault || active || !ossi_disp_off() ||
	    READ_ONCE(pm_suspend_target_state) != PM_SUSPEND_TO_IDLE)
		return -EAGAIN;
	/* Both status copies after dpm_suspend_noirq. GFX, ISP through MDP,
	 * DISP, camera/raw, APU RPC and its AP wake request must be quiet. */
	domains = readl(spm + 0x16c) | readl(spm + 0x170);
	if ((domains & (GENMASK(8, 2) | GENMASK(20, 12) | GENMASK(26, 23))) ||
	    (readl(spm + 0x178) & BIT(5)) || (readl(spm + 0x670) & BIT(0))) {
		pr_info_ratelimited("domains busy %08x\n", domains);
		return -EBUSY;
	}
	if (!(readl(analog + 0x340) & BIT(0)) || clk_get_rate(sub) != 218400000 ||
	    clk_get_rate(osc) != 26000000)
		return -EIO;
	for (i = 0; i < NR_PLL; i++) {
		if (!pll_on(i))
			return -EAGAIN;
		pll[i].pcw = readl(analog + pll[i].con0 + 4) & ~BIT(31);
	}
	for (i = 0; i < NR_PLL; i++) {
		ret = take(i);
		if (ret) {
			ossi_pll_finish();
			return ret;
		}
	}
	active = true;
	return 0;
}

static int source(struct clk_hw *hw)
{
	for (; hw; hw = clk_hw_get_parent(hw))
		for (int i = 0; i < NR_PLL; i++)
			if (hw == __clk_get_hw(pll[i].clk))
				return i;
	return -1;
}

/* Only park providers seen live with no active client on PEYM00. SPI, UFS,
 * USB and all other unrecognised live users veto the transaction. */
static int park(int id)
{
	typeof(*mux) *m = &mux[id - FIRST];
	struct clk_hw *hw = __clk_get_hw(m->clk);
	u8 v = cfg(id);
	struct clk_hw *actual = clk_hw_get_parent_by_index(hw, v & 0xf);
	int sel = source(actual), ret;
	struct clk *to = osc;

	if (sel < 0 && source(clk_hw_get_parent(hw)) < 0)
		return 0;
	if (!actual || actual != clk_hw_get_parent(hw) || __clk_get_enable_count(m->clk))
		return -EBUSY;
	if (v & BIT(7)) {
		if (!clk_hw_is_prepared(hw))
			return 0;
		/* i2c-mt65xx prepares the AP wrapper clocks for its lifetime;
		 * move that inactive prepare reference, never put a client. */
		if (id != CLK_TOP_I2C_SEL || sel != UNIV)
			return -EBUSY;
	} else {
		if (clk_hw_is_prepared(hw))
			return -EBUSY;
		switch (id) {
		case CLK_TOP_MFG_SEL:
			if (sel != MFG || v != 1)
				return -EBUSY;
			to = sub;
			break;
		case CLK_TOP_MSDC50_0_SEL:
		case CLK_TOP_MSDC30_1_SEL:
			if (sel != MSDC)
				return -EBUSY;
			break;
		case CLK_TOP_DSP_SEL ... CLK_TOP_IPU_IF_SEL:
		case CLK_TOP_CAMTM_SEL:
		case CLK_TOP_CAMTG6_SEL:
			if (sel != UNIV)
				return -EBUSY;
			break;
		default:
			return -EBUSY;
		}
	}
	m->before = v;
	m->old = clk_get_parent(m->clk);
	ret = clk_set_parent(m->clk, to);
	if (ret)
		return ret;
	if (cfg(id) != ((v & BIT(7)) | (to == sub ? 3 : 0)) ||
	    !clk_is_match(clk_get_parent(m->clk), to))
		return -EIO;
	return 0;
}

int ossi_pll_restore(void)
{
	int i, ret = 0;

	if (!active)
		return 0;
	for (i = NR_PLL - 1; i >= 0; i--)
		if (take(i) && take(i))
			ret = -EIO;
	for (i = ARRAY_SIZE(mux) - 1; i >= 0; i--) {
		typeof(*mux) *m = mux + i;
		int p;

		if (!m->old)
			continue;
		p = source(__clk_get_hw(m->old));
		if (p < 0 || !pll_valid(p) || clk_set_parent(m->clk, m->old) ||
		    cfg(FIRST + i) != m->before ||
		    !clk_is_match(clk_get_parent(m->clk), m->old)) {
			pr_err("%s restore failed\n", __clk_get_name(m->clk));
			ret = -EIO;
			continue;
		}
		m->old = NULL;
	}
	if ((disp_parked && !pll_valid(UNIV)) || disp_clock_park(false) ||
	    (cfg(CLK_TOP_DISP_SEL) & BIT(7)))
		ret = -EIO;
	if (ret) {
		fault = true;
		pr_err("restore failed, retain PLL references\n");
	} else {
		active = false;
	}
	return ret;
}

int ossi_pll_prepare(void)
{
	int i, ret, n = 0;

	if (!active || fault)
		return -EAGAIN;
	ret = disp_clock_park(true);
	if (ret)
		goto unwind;
	for (i = FIRST; i <= LAST; i++) {
		ret = park(i);
		if (ret) {
			pr_info_ratelimited("skip %s cfg=%02x err=%d\n",
					    __clk_get_name(mux[i - FIRST].clk), cfg(i), ret);
			goto unwind;
		}
		n += !!mux[i - FIRST].old;
	}
	for (i = 0; i < NR_PLL; i++) {
		if (__clk_get_enable_count(pll[i].clk) != 1) {
			ret = -EBUSY;
			goto unwind;
		}
	}
	for (i = 0; i < NR_PLL; i++) {
		drop(i);
		if ((readl(analog + pll[i].con0) & BIT(0)) ||
		    (readl(analog + pll[i].con0 + 12) & 3) != 2) {
			pr_info_ratelimited("%s remained on\n", __clk_get_name(pll[i].clk));
			ret = -EBUSY;
			goto unwind;
		}
	}
	pr_info_ratelimited("parked=%d off=mfg,msdc,univ,mm\n", n);
	return 0;
unwind:
	return ossi_pll_restore() ? -ENOTRECOVERABLE : ret;
}

static int __init get_clk(struct device_node *np, unsigned int id, struct clk **out)
{
	struct of_phandle_args spec = { .np = np, .args_count = 1, .args = { id } };
	struct clk *c = of_clk_get_from_provider(&spec);

	if (IS_ERR(c))
		return PTR_ERR(c);
	*out = c;
	return 0;
}

static void __iomem *__init map(struct device_node *np, u32 addr)
{
	struct resource r;

	if (!np || of_address_to_resource(np, 0, &r) ||
	    r.start != addr || resource_size(&r) < SZ_4K)
		return NULL;
	return of_iomap(np, 0);
}

static int __init ossi_pll_init(void)
{
	struct device_node *ap __free(device_node) =
		of_find_compatible_node(NULL, NULL, "mediatek,mt6893-apmixedsys");
	struct device_node *ck __free(device_node) =
		of_find_compatible_node(NULL, NULL, "mediatek,mt6893-topckgen");
	struct device_node *pm __free(device_node) =
		of_find_compatible_node(NULL, NULL, "mediatek,sleep");
	struct device_node *mmc;
	int i, ret = -ENODEV;

	if (!of_machine_is_compatible("oplus,21061"))
		return 0;
	for_each_compatible_node(mmc, NULL, "mediatek,mt6779-mmc") {
		if (of_device_is_available(mmc)) {
			of_node_put(mmc);
			return 0;
		}
	}
	top = map(ck, 0x10000000);
	analog = map(ap, 0x1000c000);
	spm = map(pm, 0x10006000);
	if (!top || !analog || !spm)
		goto out;
	for (i = 0; i < NR_PLL; i++) {
		ret = get_clk(ap, pll[i].id, &pll[i].clk);
		if (ret)
			goto out;
	}
	for (i = FIRST; i <= LAST; i++) {
		ret = get_clk(ck, i, &mux[i - FIRST].clk);
		if (ret)
			goto out;
	}
	ret = get_clk(ck, CLK_TOP_TCK_26M_MX9, &osc);
	if (!ret)
		ret = get_clk(ck, CLK_TOP_MAINPLL_D5_D2, &sub);
	if (!ret) {
		ready = true;
		return 0;
	}
out:
	pr_warn("handoff unavailable: %d\n", ret);
	for (i = 0; i < NR_PLL; i++)
		clk_put(pll[i].clk);
	for (i = 0; i < ARRAY_SIZE(mux); i++)
		clk_put(mux[i].clk);
	clk_put(osc);
	if (top)
		iounmap(top);
	if (analog)
		iounmap(analog);
	if (spm)
		iounmap(spm);
	return 0;
}
late_initcall_sync(ossi_pll_init);
