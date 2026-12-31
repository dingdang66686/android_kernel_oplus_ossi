// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2019 MediaTek Inc.
 * PEYM00 adaptation of MediaTek 6.6 drivers/soc/mediatek/mtk-mmdvfs.c
 * (set_all_muxes, set_all_clk, regulator_event_notify and DT parsing).
 * Only ACTION_DEFAULT is present. Reject other variants before changing
 * any clock. Unlike the original notifier we must veto an unsafe voltage
 * drop, including a TOPCKGEN update that silently failed.
 */
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/regmap.h>

#include "ossi_mm.h"
#include "ossi_vcore.h"

/* MT6893 top_muxes, in mediatek,support-mux order. Read-only verification.
 * Never write TOPCKGEN except through clk_set_parent().
 */
static const struct {
	const char *name;
	u8 reg, shift, mask;
} selectors[] = {
	{ "disp", 0x20,  0, 15 },
	{ "cam",  0x30, 16, 15 },
	{ "img",  0x20, 16, 15 },
	{ "img2", 0x20, 24, 15 },
	{ "dpe",  0x30,  8,  7 },
	{ "ipe",  0x30,  0, 15 },
	{ "venc", 0xe0, 24, 15 },
	{ "vdec", 0xf0,  0, 15 },
	{ "mdp",  0x20,  8, 15 },
	{ "ccu",  0x30, 24, 15 },
};

static const unsigned int voltages[] = { 575000, 600000, 650000, 725000 };
#define MAX_OPP_NUM ARRAY_SIZE(voltages)
#define NUM_MUXES ARRAY_SIZE(selectors)

struct mmdvfs_mux_data {
	struct clk *mux;
	struct clk *clk_src[MAX_OPP_NUM];
	unsigned long rate[MAX_OPP_NUM];
};

static struct mmdvfs_mux_data muxes[NUM_MUXES];
static struct regmap *topckgen;
/* All changes run under the DVFSRC owner lock, outside clock callbacks. */
static int last_opp_level = -1;
static unsigned int switches, rollbacks;
static int last_error, failed_mux = -1;
static bool registered;
static unsigned int boot_holds;

/* The regulator uses nominal uV. 750 mV also selects the top MM OPP. */
static int opp_level(unsigned int voltage)
{
	int i;

	if (voltage == 750000)
		return MAX_OPP_NUM - 1;
	for (i = MAX_OPP_NUM - 1; i >= 0; i--)
		if (voltage == voltages[i])
			return i;
	return -EINVAL;
}

static int check_parent(unsigned int i, int level)
{
	struct mmdvfs_mux_data *m = &muxes[i];
	struct clk *src = m->clk_src[level];
	unsigned int val;
	int index, ret;

	if (!clk_is_match(clk_get_parent(m->mux), src) ||
	    clk_get_rate(m->mux) != m->rate[level] ||
	    clk_get_rate(src) != m->rate[level])
		return -EIO;

	index = clk_hw_get_parent_index(__clk_get_hw(m->mux));
	if (index < 0 || index > selectors[i].mask)
		return -EIO;
	ret = regmap_read(topckgen, selectors[i].reg, &val);
	if (ret)
		return ret;
	return ((val >> selectors[i].shift) & selectors[i].mask) == index ? 0 : -EIO;
}

static int verify_level(int level)
{
	int i, ret;

	for (i = 0; i < NUM_MUXES; i++) {
		ret = check_parent(i, level);
		if (ret) {
			WRITE_ONCE(failed_mux, i);
			return ret;
		}
	}
	return 0;
}

/* The boot firmware leaves some clocks running with no CCF users.
 * A prepare/unprepare pair or a reparent can otherwise turn them off.
 * The DVFSRC owner stays resident. Retain only enabled handoff clocks
 * and only when first changing an MM parent, never on an equal-level vote.
 */
static struct clk *handoff_clk(unsigned int i)
{
	struct clk *hold[] = {
		muxes[1].clk_src[1], /* MMPLL / 7 */
		muxes[8].clk_src[3], /* TVDPLL */
		muxes[4].mux, muxes[5].mux, muxes[9].mux, /* DPE, IPE, CCU */
	};

	return hold[i];
}

#define HANDOFF_CLKS 5
static unsigned int parked;

/* Only drop references this owner acquired. Keep the selector and voltage
 * untouched. Reacquire the PLL parents before the leaf clocks. */
int ossi_mm_handoff(bool sleep)
{
	int i, ret;

	if (!registered || last_opp_level != 0)
		return -EBUSY;
	if (sleep) {
		if (parked)
			return -EALREADY;
		ret = verify_level(last_opp_level);
		if (ret)
			return ret;
		for (i = HANDOFF_CLKS - 1; i >= 0; i--) {
			if (!(boot_holds & BIT(i)))
				continue;
			clk_disable_unprepare(handoff_clk(i));
			parked |= BIT(i);
			WRITE_ONCE(boot_holds, boot_holds & ~BIT(i));
		}
	} else {
		for (i = 0; i < HANDOFF_CLKS; i++) {
			if (!(parked & BIT(i)))
				continue;
			ret = clk_prepare_enable(handoff_clk(i));
			if (ret)
				return ret;
			parked &= ~BIT(i);
			WRITE_ONCE(boot_holds, boot_holds | BIT(i));
		}
		return verify_level(last_opp_level);
	}
	return 0;
}

static int retain_handoff(void)
{
	int i, ret;

	for (i = 0; i < HANDOFF_CLKS; i++) {
		struct clk *c = handoff_clk(i);

		if (boot_holds & BIT(i))
			continue;
		if (i < 2) {
			struct clk *pll = clk_get_parent(c);

			if (!pll)
				return -ENODEV;
			/* Releasing MDP can already have stopped TVDPLL.
			 * There is no boot reference to retain in that case.
			 * CCF will prepare it before selecting it for MDP.
			 */
			if (i == 1 && !clk_hw_is_prepared(__clk_get_hw(pll)))
				continue;
			if (!clk_hw_is_prepared(__clk_get_hw(pll)))
				return -ENODEV;
		} else if (!__clk_is_enabled(c)) {
			continue;
		}
		ret = clk_prepare_enable(c);
		if (ret)
			return ret;
		WRITE_ONCE(boot_holds, boot_holds | BIT(i));
	}
	return 0;
}

/* Same prepare/parent/unprepare sequence and DT ordering as the BSP.
 * On rollback, attempt every changed mux even after an individual error.
 */
static int set_all_muxes(int level, bool restoring)
{
	int i, ret;

	for (i = 0; i < NUM_MUXES; i++) {
		struct clk *mux = muxes[i].mux;
		struct clk *clk_src = muxes[i].clk_src[level];

		if (clk_is_match(clk_get_parent(mux), clk_src))
			continue;
		ret = clk_prepare_enable(mux);
		if (!ret) {
			ret = clk_set_parent(mux, clk_src);
			if (!ret)
				ret = check_parent(i, level);
			if (!ret && i == 8 && level == 3) {
				struct clk *pll = clk_get_parent(clk_src);

				if (!pll || !clk_hw_is_prepared(__clk_get_hw(pll)))
					ret = -EIO;
			}
			clk_disable_unprepare(mux);
		}
		if (ret) {
			WRITE_ONCE(failed_mux, i);
			if (!restoring)
				return ret;
		}
	}
	return verify_level(level);
}

static int set_all_clk(int old, int target)
{
	int ret;

	if (old < 0 || target < 0)
		return -EINVAL;
	if (last_opp_level != old)
		return -EUCLEAN;
	ret = verify_level(old);
	if (ret)
		return -EUCLEAN;
	if (target == old)
		return 0;
	if (!switches) {
		ret = retain_handoff();
		if (ret)
			return ret;
	}
	ret = set_all_muxes(target, false);
	if (ret) {
		WRITE_ONCE(rollbacks, rollbacks + 1);
		if (set_all_muxes(old, true))
			return -EUCLEAN;
		return ret;
	}
	WRITE_ONCE(last_opp_level, target);
	WRITE_ONCE(switches, switches + 1);
	return 0;
}

static int mm_event(int ret)
{
	if (ret)
		WRITE_ONCE(last_error, ret);
	return ret;
}

/* PRE_VOLTAGE_CHANGE: never authorize a reduction with a stale parent. */
static int mm_pre(unsigned int old_uv, unsigned int new_uv)
{
	int old = opp_level(old_uv), next = opp_level(new_uv);

	if (old < 0 || next < 0)
		return mm_event(-EINVAL);
	return mm_event(set_all_clk(old, min(old, next)));
}

/* VOLTAGE_CHANGE: the owner has confirmed the target voltage. */
static int mm_post(unsigned int old_uv, unsigned int new_uv)
{
	int old = opp_level(old_uv), next = opp_level(new_uv);
	int ret;

	if (old < 0 || next < 0)
		return mm_event(-EINVAL);
	if (last_opp_level == -1) {
		if (old_uv != 750000 || new_uv != old_uv)
			return mm_event(-EINVAL);
		ret = verify_level(old);
		if (!ret)
			WRITE_ONCE(last_opp_level, old);
		return mm_event(ret);
	}
	return mm_event(set_all_clk(min(old, next), next));
}

/* ABORT_VOLTAGE_CHANGE: the old voltage is available again. */
static int mm_abort(unsigned int old_uv, unsigned int new_uv)
{
	int old = opp_level(old_uv), next = opp_level(new_uv);

	if (old < 0 || next < 0 || (last_opp_level != old && last_opp_level != next))
		return mm_event(-EUCLEAN);
	return mm_event(set_all_clk(last_opp_level, old));
}

static const struct ossi_vcore_ops mm_ops = {
	.pre = mm_pre,
	.post = mm_post,
	.abort = mm_abort,
};

static int get_mux(struct device_node *np, unsigned int i)
{
	struct mmdvfs_mux_data *m = &muxes[i];
	const char *name, *parent;
	char prop[48];
	u64 hz;
	u32 uv;
	int j;

	if (of_property_read_string_index(np, "mediatek,support-mux", i, &name) ||
	    strcmp(name, selectors[i].name))
		return -EINVAL;

	m->mux = of_clk_get_by_name(np, name);
	if (IS_ERR(m->mux))
		return PTR_ERR(m->mux);
	snprintf(prop, sizeof(prop), "mediatek,mux-%s", name);
	if (of_property_count_strings(np, prop) != MAX_OPP_NUM)
		return -EINVAL;

	for (j = 0; j < MAX_OPP_NUM; j++) {
		struct device_node *opp __free(device_node) = NULL;
		char path[48];

		if (of_property_read_string_index(np, prop, j, &parent))
			return -EINVAL;
		m->clk_src[j] = of_clk_get_by_name(np, parent);
		if (IS_ERR(m->clk_src[j]))
			return PTR_ERR(m->clk_src[j]);
		if (!clk_has_parent(m->mux, m->clk_src[j]))
			return -EINVAL;
		snprintf(path, sizeof(path), "/soc/opp-table-%s/opp-%d", name, j);
		opp = of_find_node_by_path(path);
		if (!opp || of_property_read_u32(opp, "opp-microvolt", &uv) ||
		    uv != voltages[j] || of_property_read_u64(opp, "opp-hz", &hz))
			return -EINVAL;
		/* OPP tables use integer MHz, e.g. 249 MHz for 249.6 MHz. */
		m->rate[j] = clk_get_rate(m->clk_src[j]);
		if (!m->rate[j] || m->rate[j] < hz || m->rate[j] - hz >= 1000000 ||
		    (j && m->rate[j] <= m->rate[j - 1]))
			return -ERANGE;
	}
	return 0;
}

void ossi_mm_exit(void)
{
	int i, j;

	if (WARN_ON_ONCE(boot_holds))
		return;
	if (registered)
		ossi_vcore_unregister(&mm_ops);
	registered = false;
	for (i = 0; i < NUM_MUXES; i++) {
		struct mmdvfs_mux_data *m = &muxes[i];

		for (j = 0; j < MAX_OPP_NUM; j++)
			if (!IS_ERR_OR_NULL(m->clk_src[j]))
				clk_put(m->clk_src[j]);
		if (!IS_ERR_OR_NULL(m->mux))
			clk_put(m->mux);
		memset(m, 0, sizeof(*m));
	}
	WRITE_ONCE(last_opp_level, -1);
}

int ossi_mm_init(void)
{
	struct device_node *np __free(device_node) =
		of_find_compatible_node(NULL, NULL, "mediatek,mmdvfs");
	int i, ret;

	if (registered)
		return -EALREADY;
	if (!np || !of_device_is_available(np) ||
	    of_property_count_strings(np, "mediatek,support-mux") != NUM_MUXES ||
	    of_property_present(np, "mediatek,action") ||
	    of_property_present(np, "mediatek,disp-parallel") ||
	    of_property_present(np, "mediatek,support-hopping"))
		return mm_event(-EINVAL);

	topckgen = syscon_regmap_lookup_by_compatible("mediatek,mt6893-topckgen");
	if (IS_ERR(topckgen))
		return mm_event(PTR_ERR(topckgen));
	for (i = 0; i < NUM_MUXES; i++) {
		ret = get_mux(np, i);
		if (ret) {
			WRITE_ONCE(failed_mux, i);
			goto fail;
		}
	}
	ret = ossi_vcore_register(&mm_ops);
	if (!ret) {
		registered = true;
		return 0;
	}
fail:
	ossi_mm_exit();
	return mm_event(ret);
}

static int mm_status(char *buf, const struct kernel_param *kp)
{
	return sysfs_emit(buf, "level=%d switches=%u rollbacks=%u last_error=%d failed_mux=%d held=%#x\n",
			  READ_ONCE(last_opp_level), READ_ONCE(switches), READ_ONCE(rollbacks),
			  READ_ONCE(last_error), READ_ONCE(failed_mux), READ_ONCE(boot_holds));
}

static const struct kernel_param_ops status_ops = { .get = mm_status };
module_param_cb(ossi_mm_status, &status_ops, NULL, 0400);
