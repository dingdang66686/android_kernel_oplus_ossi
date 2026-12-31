// SPDX-License-Identifier: GPL-2.0-only
/* MT6893 shared VCORE and DDR requests through the firmware-managed controller. */
#include <linux/arm-smccc.h>
#include <linux/clk.h>
#include <linux/iopoll.h>
#include <linux/ktime.h>
#include <linux/mfd/mt6397/core.h>
#include <linux/module.h>
#include <linux/regmap.h>
#include <linux/of_address.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/units.h>

#include "ossi_ddr.h"
#include "ossi_ddr_vendor.inc"

static bool ossi_ddr_start = OSSI_DDR_START_DEFAULT;
module_param(ossi_ddr_start, bool, 0400);
MODULE_PARM_DESC(ossi_ddr_start, "Start MT6893 DDR DFS");

#ifdef OSSI_DDR_OWNER
#include "ossi_mm.h"
#include "ossi_vcore.h"

static bool ossi_vcore_dynamic;
module_param(ossi_vcore_dynamic, bool, 0400);
MODULE_PARM_DESC(ossi_vcore_dynamic, "Use the native MT6893 firmware VCORE policy");
#else
#define ossi_vcore_dynamic false
#endif

struct ossi_ddr {
	void __iomem *spm;
	const char *stage;
	long init_rc, uv_rc, start_rc;
	unsigned long dram_type;
	u32 init_flags, peak_uv;
	u32 vcore_table[ARRAY_SIZE(mt6893_voltages)];
	int boot_uv, init_uv, start_uv;
	bool guarded, dynamic;
#ifdef OSSI_DDR_OWNER
	int gear, fault, restore, scp_error;
	bool scp_managed;
	unsigned int waits, timeouts, retries, recoveries;
	unsigned long first_at, retry_at, recovered_at;
	const char *first_phase;
	u32 first_level, first_target, first_req;
	int first_uv;
	bool missed_floor;
	unsigned int mm_uv, changes, scp_rst[2], apu_busy;
	struct device *dev;
	void __iomem *scp[2];
#endif
	struct dramc_dev_t dram;
	struct fmeter_dev_t meter;
	void __iomem *ao, *nao;
	struct mtk_dvfsrc rc;
	struct dvfsrc_devfreq rates;
	unsigned int owned, raises, releases;
	int error;
};

static DEFINE_MUTEX(ddr_lock);
static struct ossi_ddr *ddr;

static unsigned int measure(struct ossi_ddr *d)
{
	u32 start, rate;
	int i;

	for (i = 0; i < 3; i++) {
		start = readl(d->nao + d->meter.shu_lv.offset);
		rate = fmeter_v1(&d->dram);
		if (start == readl(d->nao + d->meter.shu_lv.offset))
			return rate;
	}
	return 0;
}

unsigned int ossi_ddr_rate(void)
{
	guard(mutex)(&ddr_lock);
	return ddr ? measure(ddr) : 0;
}
#ifdef OSSI_DDR_OWNER
EXPORT_SYMBOL_GPL(ossi_ddr_rate);
#endif

/* MT6893 uses one-hot levels in reverse order. Never index a transition. */
static int controller_gear(struct ossi_ddr *d, bool vcore)
{
	const struct dvfsrc_opp *opp;
	u32 raw = dvfsrc_read(&d->rc, DVFSRC_LEVEL);
	unsigned int count = ARRAY_SIZE(dvfsrc_opp_mt6893_lp4);

	if (!is_power_of_2(raw) || ffs(raw) > count)
		return -EAGAIN;
	opp = &dvfsrc_opp_mt6893_lp4[count - ffs(raw)];
	return vcore ? opp->vcore_opp : opp->dram_opp;
}

static int dram_level(struct ossi_ddr *d)
{
	return controller_gear(d, false);
}

static bool running(struct ossi_ddr *d)
{
	u32 ctrl = dvfsrc_read(&d->rc, DVFSRC_BASIC_CONTROL);

	/* Controller and output enabled. No forced current or target OPP. */
	return (ctrl & (BIT(15) | BIT(14) | BIT(8) | BIT(0))) == (BIT(8) | BIT(0));
}

/*
 * The DT VCORE supply on PEYM00 is MT6359P VGPU11, not the MT6315 GPU
 * rail. Use the DA readback (MT6359P_BUCK), never the requested selector.
 */
static int vcore_uv(void)
{
	struct device_node *np __free(device_node) =
		of_find_compatible_node(NULL, NULL, "mediatek,mt6359p");
	struct platform_device *pdev;
	struct mt6397_chip *chip;
	unsigned int enable, sel;
	int uv = -ENODEV;

	if (!np || !of_property_read_bool(np, "oplus,ossi-vcn-only"))
		return -ENODEV;
	pdev = of_find_device_by_node(np);
	if (!pdev)
		return -ENODEV;
	if (device_trylock(&pdev->dev)) {
		chip = dev_get_drvdata(&pdev->dev);
		if (chip && chip->chip_id == MT6359_CHIP_ID && chip->regmap &&
		    !regmap_read(chip->regmap, MT6359P_BUCK_VGPU11_DBG1, &enable) &&
		    (enable & BIT(0)) &&
		    !regmap_read(chip->regmap, MT6359P_BUCK_VGPU11_DBG0, &sel))
			uv = 400000 + (sel & MT6359P_DA_VGPU11_VOSEL_MASK) * 6250;
		device_unlock(&pdev->dev);
	}
	put_device(&pdev->dev);
	return uv;
}

#ifdef OSSI_DDR_OWNER
/* Keep the two read-only observations from sensors/observe.c, A81.
 * This is an exact board-specific idle signature, not a generic SCP ABI.
 */
static int scp_idle(struct ossi_ddr *d)
{
	struct device_node *np __free(device_node) =
		of_find_node_by_path("/soc/scp@10700000");
	struct platform_device *p;
	int i, ret = -EBUSY;

	if (!np || !of_device_is_compatible(np, "mediatek,scp"))
		return -ENODEV;
	p = of_find_device_by_node(np);
	if (p) {
		if (!device_trylock(&p->dev)) {
			put_device(&p->dev);
			return -EBUSY;
		}
		if (p->dev.driver)
			goto unlock;
	} else {
		const char *status;
		int len;

		/* A208 live DT disables the node before platform population.
		 * Missing devices for enabled or unknown nodes remain unsafe.
		 */
		/* LK writes exactly eight bytes here, without a trailing NUL. */
		status = of_get_property(np, "status", &len);
		if (!status || (len != 8 && len != 9) || memcmp(status, "disabled", len))
			return -ENODEV;
	}
	if (mt6873_get_vcp_level(&d->rc))
		goto unlock;
	for (i = 0; i < 2; i++) {
		void __iomem *base = d->scp[i];

		if (!base) {
			struct resource r;

			if (of_address_to_resource(np, i + 3, &r) ||
			    r.start != 0x10730000 + i * 0x10000 || resource_size(&r) != SZ_4K)
				goto unlock;
			base = devm_ioremap(d->dev, r.start, resource_size(&r));
			if (!base)
				goto unlock;
			d->scp[i] = base;
		}
		d->scp_rst[i] = readl(base);
		if (d->scp_rst[i] != 0xff00 || readl(base + 4) != 0xff00 ||
		    readl(base + 0x70) || readl(base + 0x80))
			goto unlock;
	}
	if (!mt6873_get_vcp_level(&d->rc))
		ret = 0;
unlock:
	if (p) {
		device_unlock(&p->dev);
		put_device(&p->dev);
	}
	return ret;
}
#endif

static bool fixed_vcore(struct ossi_ddr *d)
{
	u32 required = SPM_FLAG_RUN_COMMON_SCENARIO | SPM_FLAG_DISABLE_VCORE_DVS;
	u32 mask = required | SPM_FLAG_DISABLE_VCORE_DFS | SPM_FLAG_DISABLE_COMMON_SCENARIO;

	return (readl(d->spm + SPM_SW_FLAG_0) & mask) == required;
}

static bool mode_valid(struct ossi_ddr *d)
{
	u32 mask = SPM_FLAG_RUN_COMMON_SCENARIO | SPM_FLAG_DISABLE_COMMON_SCENARIO |
		   SPM_FLAG_DISABLE_VCORE_DFS | SPM_FLAG_DISABLE_VCORE_DVS;

	if (!d->dynamic)
		return fixed_vcore(d);
	return (readl(d->spm + SPM_SW_FLAG_0) & mask) == SPM_FLAG_RUN_COMMON_SCENARIO;
}

#ifdef OSSI_DDR_OWNER
/* Client floors are retained even when their drivers precede the provider. */
static unsigned int votes[OSSI_CLIENT_COUNT];
static unsigned int seen, floor_uv = 725000;
static const struct ossi_vcore_ops *mm;
static int mm_error = -ENODATA;

static int uv_gear(unsigned int uv)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(mt6893_voltages); ++i)
		if (mt6893_voltages[i] == uv)
			return i;
	return -EINVAL;
}

static unsigned int aggregate(void)
{
	unsigned int uv = floor_uv;
	int i;

	if (seen != BIT(OSSI_CLIENT_COUNT) - 1 || !mm)
		return 750000;
	for (i = 0; i < OSSI_CLIENT_COUNT; ++i)
		uv = max(uv, votes[i]);
	return uv;
}

/* DDR can keep the physical voltage above the MM floor. Never speed up
 * a media clock on the strength of that temporary hardware request.
 */
static bool rail_matches(struct ossi_ddr *d, int hw)
{
	return running(d) && mode_valid(d) &&
	       mt6873_get_vcore_level(&d->rc) == d->gear &&
	       mt6873_get_dram_level(&d->rc) == d->owned &&
	       !dvfsrc_read(&d->rc, DVFSRC_TARGET_LEVEL) &&
	       controller_gear(d, true) == hw && dram_level(d) >= (int)d->owned;
}

static bool rail_ready(struct ossi_ddr *d)
{
	int hw = controller_gear(d, true);
	int uv;

	if (hw < d->gear || hw >= ARRAY_SIZE(mt6893_voltages) ||
	    !rail_matches(d, hw))
		return false;
	uv = vcore_uv();
	return uv == mt6893_voltages[hw] && rail_matches(d, hw);
}

static void report_transition(struct ossi_ddr *d, const char *phase, bool timeout)
{
	u32 level = dvfsrc_read(&d->rc, DVFSRC_LEVEL);
	u32 target = dvfsrc_read(&d->rc, DVFSRC_TARGET_LEVEL);
	u32 req = dvfsrc_read(&d->rc, DVFSRC_SW_REQ);
	int uv = vcore_uv();

	if (!timeout)
		d->waits++;
	else if (!d->timeouts++) {
		d->first_at = ktime_get_seconds();
		d->first_phase = phase;
		d->first_level = level;
		d->first_target = target;
		d->first_req = req;
		d->first_uv = uv;
	}
	pr_warn_ratelimited("ossi-dvfsrc %s gear=%d dram=%u level=%#x target=%#x req=%#x uv=%d flag=%#x\n",
			    phase, d->gear, d->owned, level, target, req, uv,
			    readl(d->spm + SPM_SW_FLAG_0));
}

static int rail_confirm(struct ossi_ddr *d)
{
	bool ready;
	int ret;

	ret = read_poll_timeout(rail_ready, ready, ready, 10, 2000, true, d);
	if (!ret)
		return 0;
	/* A preempted reader may have sampled only the transition. Keep
	 * clocks at the lower rate and require the same physical proof.
	 */
	report_transition(d, "rail-wait", false);
	ret = read_poll_timeout(rail_ready, ready, ready, 50, 8000, true, d);
	if (ret)
		report_transition(d, "rail-timeout", true);
	return ret;
}

static int set_gear(struct ossi_ddr *d, int gear)
{
	if (gear < 0 || gear >= ARRAY_SIZE(mt6893_voltages))
		return -EINVAL;
	if (mt6873_get_vcore_level(&d->rc) != d->gear)
		return -EBUSY;
	mt6873_set_vcore_level(&d->rc, gear);
	d->gear = gear;
	d->guarded = gear == 4;
	return rail_confirm(d);
}

/* Pin at the boot OPP after a fault. A failed restore cannot authorize an
 * increase of any media clock. Preserve another owner's AP field.
 */
static int hold_boot(struct ossi_ddr *d, int err)
{
	int ret;

	d->retry_at = 0;
	if (!d->fault)
		d->fault = err;
	if (!running(d)) {
		d->restore = -EHOSTDOWN;
		return d->restore;
	}
	ret = set_gear(d, 4);
	if (!ret && mm) {
		ret = mm->post(d->mm_uv, 750000);
		if (!ret)
			d->mm_uv = 750000;
	}
	d->restore = ret;
	/* Only a fully restored run-time timeout is eligible. A second
	 * fault in the next minute stays latched, as do ownership errors.
	 */
	if (!ret && err == -ETIMEDOUT && d->fault == err && mm && d->timeouts &&
	    (!d->recoveries || ktime_get_seconds() - d->recovered_at >= 60))
		d->retry_at = ktime_get_seconds() + 2;
	return ret;
}

/* Called under ddr_lock on a new client vote. Never replay a stale DDR
 * floor. Check the boot rail and all physical clock parents first.
 */
static bool resume_votes(struct ossi_ddr *d)
{
	if (!d->retry_at || ktime_get_seconds() < d->retry_at || d->owned)
		return false;
	d->retry_at = 0;
	if (d->fault != -ETIMEDOUT || (d->error && d->error != -ETIMEDOUT) ||
	    d->restore || !mm || !d->guarded || d->gear != 4 || d->mm_uv != 750000 ||
	    mt6873_get_dram_level(&d->rc) || rail_confirm(d) ||
	    mm->post(750000, 750000))
		return false;
	d->fault = d->error = 0;
	d->recovered_at = ktime_get_seconds();
	d->recoveries++;
	return true;
}

/*
 * MT6893 apusys/power/2.5/common/apu-rpc.c checks these two SPM bits
 * in apu_mtcmos_off(). No APU driver on this board. Do not touch RPC.
 */
static unsigned int apu_busy(struct ossi_ddr *d)
{
	return (readl(d->spm + SPM_OTHER_PWR_STATUS) & BIT(5)) |
	       (readl(d->spm + SPM_CROSS_WAKE_M01_REQ) & WAKEUP_APU);
}

static int apply_votes(struct ossi_ddr *d)
{
	unsigned int old, target;
	int ret;

	if (!d || !d->dynamic)
		return 0;
	if (d->fault && !resume_votes(d))
		return d->restore ?: (d->gear == 4 && d->mm_uv == 750000 ?
				      rail_confirm(d) : d->fault);
	if (mt6873_get_vcore_level(&d->rc) != d->gear ||
	    !running(d) || !mode_valid(d)) {
		ret = -EBUSY;
		goto fault;
	}
	old = d->mm_uv;
	target = aggregate();
	if (target == old)
		return 0;
	if (target < old) {
		/* Once SCP DVFS owns the vote, the cores can run. No
		 * independent VCP request is allowed on this platform. */
		d->scp_error = d->scp_managed ?
			(mt6873_get_vcp_level(&d->rc) ? -EBUSY : 0) : scp_idle(d);
		d->apu_busy = apu_busy(d);
		if (d->scp_error)
			seen &= ~BIT(OSSI_SCP);
		if (d->scp_error || d->apu_busy) {
			target = 750000;
			if (target == old)
				return 0;
		}
	}
	ret = rail_confirm(d);
	if (ret)
		goto fault;
	ret = mm->pre(old, target);
	if (ret)
		goto fault;
	ret = set_gear(d, uv_gear(target));
	if (!ret)
		ret = mm->post(old, target);
	if (ret) {
		/* Roll back clocks only once the higher rail is confirmed. */
		d->fault = ret;
		d->restore = set_gear(d, 4);
		if (!d->restore)
			d->restore = mm->abort(old, target);
		if (d->restore)
			return d->restore;
		goto fault;
	}
	d->mm_uv = target;
	d->changes++;
	return 0;
fault:
	hold_boot(d, ret);
	return ret;
}

/* s2idle noirq handoff. The voltage controller and DRAM stay live.
 * No PMIC transactions or regulator calls once I2C is suspended. */
static bool media_parked;

int ossi_media_park(bool sleep)
{
	int ret;

	guard(mutex)(&ddr_lock);
	if (sleep) {
		if (!ddr || !ddr->dynamic || !mm || media_parked ||
		    ddr->fault || ddr->restore || ddr->owned || ddr->gear ||
		    ddr->mm_uv != 575000 || aggregate() != 575000 ||
		    votes[OSSI_DISP] || votes[OSSI_MDP] || votes[OSSI_SCP] > 575000 ||
		    (ddr->scp_managed ? mt6873_get_vcp_level(&ddr->rc) :
		     scp_idle(ddr)) || apu_busy(ddr))
			return -EBUSY;
	} else if (!media_parked) {
		return 0;
	}
	ret = ossi_mm_handoff(sleep);
	if (!ret)
		media_parked = sleep;
	return ret;
}
EXPORT_SYMBOL_GPL(ossi_media_park);

int ossi_vcore_vote(enum ossi_client id, unsigned int uv)
{
	guard(mutex)(&ddr_lock);
	if (media_parked)
		return -EBUSY;
	if ((unsigned int)id >= OSSI_CLIENT_COUNT || (uv && uv_gear(uv) < 0))
		return -EINVAL;
	if (id == OSSI_SCP) {
		if (!ddr || !ddr->dynamic || !mm || ddr->fault)
			return -EPERM;
		/* First nonzero request precedes the SCP platform probe
		 * and reset release. Keep tracking this floor across PM. */
		if (!ddr->scp_managed && uv) {
			ddr->scp_error = scp_idle(ddr);
			if (ddr->scp_error)
				return ddr->scp_error;
			ddr->scp_managed = true;
		}
		if (ddr->scp_error || (ddr->scp_managed && !uv))
			return -EPERM;
	}
	votes[id] = uv;
	seen |= BIT(id);
	return apply_votes(ddr);
}
EXPORT_SYMBOL_GPL(ossi_vcore_vote);

int ossi_vcore_register(const struct ossi_vcore_ops *ops)
{
	int ret;

	guard(mutex)(&ddr_lock);
	if (mm || !ddr || !ddr->dynamic || ddr->fault || ddr->gear != 4)
		return -EBUSY;
	if (!ops || !ops->pre || !ops->post || !ops->abort)
		return -EINVAL;
	ret = rail_confirm(ddr);
	if (!ret)
		ret = ops->post(750000, 750000);
	if (ret)
		return ret;
	mm = ops;
	return 0;
}

void ossi_vcore_unregister(const struct ossi_vcore_ops *ops)
{
	guard(mutex)(&ddr_lock);
	if (mm && mm == ops) {
		if (ddr && ddr->dynamic)
			hold_boot(ddr, -ESHUTDOWN);
		mm = NULL;
	}
}

static int change_floor(unsigned int uv)
{
	unsigned int old;
	int ret;

	guard(mutex)(&ddr_lock);
	if (media_parked)
		return -EBUSY;
	if (!ddr || !ddr->dynamic || ddr->fault || !mm ||
	    seen != BIT(OSSI_CLIENT_COUNT) - 1)
		return -EAGAIN;
	if (uv_gear(uv) < 0)
		return -EINVAL;
	old = floor_uv;
	floor_uv = uv;
	ret = apply_votes(ddr);
	if (ret || ddr->scp_error || ddr->apu_busy) {
		floor_uv = old;
		return ret ?: ddr->scp_error ?: -EBUSY;
	}
	return 0;
}
#endif

static int query_vcore(struct ossi_ddr *d)
{
	struct arm_smccc_res res;
	unsigned long last = 0;
	int i;

	/* MT6893 dvfsrc-helper reports the five gears in ascending order. */
	for (i = 0; i < ARRAY_SIZE(d->vcore_table); i++) {
		arm_smccc_smc(MTK_SIP_VCOREFS_CONTROL, MTK_SIP_VCOREFS_GET_VCORE_UV,
			      i, 0, 0, 0, 0, 0, &res);
		d->uv_rc = (long)res.a0;
		if (res.a0 || res.a1 < 550000 || res.a1 > 750000 ||
		    res.a1 < last || res.a1 % 6250)
			return -ERANGE;
		last = res.a1;
		d->vcore_table[i] = res.a1;
	}
	d->peak_uv = last;
	return 0;
}

static bool ready_to_vote(struct ossi_ddr *d)
{
	return running(d) && dram_level(d) >= 0 && mode_valid(d);
}

/*
 * INIT holds the boot OPP until START. X2 bit 0 inhibits VCORE DVS
 * independently of DDR DFS. Keep the boot floor before enabling DVS.
 */
static int start_controller(struct ossi_ddr *d)
{
	struct arm_smccc_res res;
	bool ready;
	int ret;

	d->stage = "precheck";
	d->boot_uv = vcore_uv();
	if (d->boot_uv != 750000 || measure(d) != 3733 ||
	    dvfsrc_read(&d->rc, DVFSRC_BASIC_CONTROL) != 8 ||
	    dvfsrc_read(&d->rc, DVFSRC_LEVEL) ||
	    dvfsrc_read(&d->rc, DVFSRC_TARGET_LEVEL) ||
	    mt6873_get_dram_level(&d->rc) || mt6873_get_vcore_level(&d->rc))
		return -EPERM;

	d->stage = "init";
	arm_smccc_smc(MTK_SIP_VCOREFS_CONTROL, MTK_SIP_DVFSRC_INIT, !ossi_vcore_dynamic, 0,
		      0, 0, 0, 0, &res);
	d->init_rc = (long)res.a0;
	d->dram_type = res.a1;
	d->init_flags = readl(d->spm + SPM_SW_FLAG_0);
	d->init_uv = vcore_uv();
	if (res.a0 || res.a1 || d->init_uv != d->boot_uv)
		return -EIO;
	d->stage = "vcore";
	ret = query_vcore(d);
	if (ret)
		return ret;
	if (ossi_vcore_dynamic &&
	    memcmp(mt6893_voltages, d->vcore_table, sizeof(mt6893_voltages)))
		return -ERANGE;
	d->stage = "rates";
	ret = dvfsrc_init_freq_info(&d->rates);
	if (ret)
		return ret;
	d->stage = "guard";
	if (mt6873_get_dram_level(&d->rc) || mt6873_get_vcore_level(&d->rc))
		return -EBUSY;
	/*
	 * Firmware may publish SPM flags only at START. In that case install
	 * the stock highest VCORE vote before allowing it to drop its lock.
	 * Never clear this guard if fixed-voltage operation is unconfirmed.
	 */
	if (ossi_vcore_dynamic || !fixed_vcore(d)) {
		if (d->peak_uv != d->boot_uv)
			return -EPERM;
		mt6873_set_vcore_level(&d->rc, 4);
		if (mt6873_get_vcore_level(&d->rc) != 4)
			return -EIO;
		d->guarded = true;
	}
	if (vcore_uv() != d->boot_uv)
		return -EIO;
	d->stage = "start";
	arm_smccc_smc(MTK_SIP_VCOREFS_CONTROL, MTK_SIP_DVFSRC_START, 0, 0,
		      0, 0, 0, 0, &res);
	d->start_rc = (long)res.a0;
	if (res.a0)
		return -EIO;
	d->stage = "confirm";
	d->dynamic = ossi_vcore_dynamic;
	ret = read_poll_timeout(ready_to_vote, ready, ready, 20, 2000, true, d);
	d->start_uv = vcore_uv();
	if (ret || d->start_uv != d->boot_uv || mt6873_get_dram_level(&d->rc))
		return -EIO;
#ifdef OSSI_DDR_OWNER
	if (d->dynamic) {
		d->gear = 4;
		d->mm_uv = 750000;
		d->scp_error = -ENODATA;
		return rail_confirm(d);
	}
#endif
	if (d->guarded) {
		if (mt6873_get_vcore_level(&d->rc) != 4)
			return -EBUSY;
		mt6873_set_vcore_level(&d->rc, 0);
		usleep_range(100, 200);
		if (!fixed_vcore(d) || vcore_uv() != d->boot_uv) {
			if (!mt6873_get_vcore_level(&d->rc))
				mt6873_set_vcore_level(&d->rc, 4);
			return -EIO;
		}
		if (mt6873_get_vcore_level(&d->rc))
			return -EBUSY;
		d->guarded = false;
	}
	return 0;
}

/* Only the AP PM QoS field of SW_REQ3 is ours, and only if empty at probe. */
static int withdraw(struct ossi_ddr *d)
{
	if (!d->owned)
		return 0;
	if (mt6873_get_dram_level(&d->rc) != d->owned) {
		d->owned = 0;
		return -EBUSY;
	}
	mt6873_set_dram_level(&d->rc, 0);
	if (mt6873_get_dram_level(&d->rc))
		return -EIO;
	d->owned = 0;
	d->releases++;
	return 0;
}

int ossi_ddr_vote(unsigned int mtps)
{
	unsigned long hz = (unsigned long)mtps * HZ_PER_MHZ;
	int ret, current_level, level;

	guard(mutex)(&ddr_lock);
#ifdef OSSI_DDR_OWNER
	if (media_parked)
		return -EBUSY;
#endif
	if (!ddr)
		return -ENODEV;
	if (!mtps) {
		ret = withdraw(ddr);
		if (ret)
			ddr->error = ret;
		return ret;
	}
#ifdef OSSI_DDR_OWNER
	if (ddr->dynamic && ddr->retry_at && resume_votes(ddr)) {
		ret = apply_votes(ddr);
		if (ret)
			return ret;
	}
#endif
	if (ddr->error)
		return ddr->error;
	if (ddr->rates.freq_count != ARRAY_SIZE(ddr->rates.freq_table))
		return -EINVAL;
	if (hz > ddr->rates.freq_table[ddr->rates.freq_count - 1])
		return -ERANGE;
	level = dvfsrc_find_freq_level(&ddr->rates, hz);
	if (!level)
		return withdraw(ddr);
	if (mt6873_get_dram_level(&ddr->rc) != ddr->owned) {
		ddr->owned = 0;
		ddr->error = -EBUSY;
		return -EBUSY;
	}
	if (!running(ddr) || (ddr->spm && !mode_valid(ddr))) {
		ret = -EHOSTDOWN;
		goto fail;
	}
#ifdef OSSI_DDR_OWNER
	if (ddr->dynamic && (ddr->fault || mt6873_get_vcore_level(&ddr->rc) != ddr->gear)) {
		ret = ddr->fault ?: -EBUSY;
		goto fail;
	}
#endif
	if (ddr->owned == level)
		return 0;
	if (ddr->spm && !ddr->dynamic && level > ddr->owned) {
		int uv = vcore_uv();

		/* Busy PMIC reads can be retried. Do not raise on a stale sample. */
		if (uv < 0)
			return -EAGAIN;
		if (uv != ddr->boot_uv || uv < ddr->peak_uv) {
			ret = -ERANGE;
			goto fail;
		}
	}
	mt6873_set_dram_level(&ddr->rc, level);
	ddr->owned = level;
	if (mt6873_get_dram_level(&ddr->rc) != level) {
		ret = -EIO;
		goto fail;
	}
	/* Same condition and timeout as dvfsrc_wait_for_dram_level(). */
	ret = read_poll_timeout(dram_level, current_level, current_level >= level,
				10, 1000, true, ddr);
#ifdef OSSI_DDR_OWNER
	if (ret && ddr->dynamic) {
		report_transition(ddr, "dram-wait", false);
		ret = read_poll_timeout(dram_level, current_level, current_level >= level,
					30, 3000, true, ddr);
		if (ret)
			report_transition(ddr, "dram-timeout", true);
	}
	/* The selected hardware OPP couples both rails. Verify the matching
	 * PMIC gear, including voltages raised by the DDR request itself.
	 */
	if (!ret && ddr->dynamic)
		ret = rail_confirm(ddr);
#endif
	if (!ret) {
#ifdef OSSI_DDR_OWNER
		ddr->missed_floor = false;
#endif
		ddr->raises++;
		return 0;
	}
fail:
#ifdef OSSI_DDR_OWNER
	if (ddr->dynamic && !ddr->fault) {
		int release = withdraw(ddr);

		/* DDR is a performance floor. If just this request timed out,
		 * let the next fresh vote retry after verifying the old rail.
		 * Do not poison unrelated MM clients for one late transition.
		 */
		if (!release && ret == -ETIMEDOUT && !ddr->missed_floor &&
		    mm && !rail_confirm(ddr)) {
			ddr->missed_floor = true;
			ddr->retries++;
			return -EAGAIN;
		}
		hold_boot(ddr, ret);
		if (release || ddr->missed_floor)
			ddr->retry_at = 0;
		ddr->error = release ?: ret;
		return ddr->error;
	}
#endif
	ddr->error = withdraw(ddr) ?: ret;
	return ddr->error;
}
#ifdef OSSI_DDR_OWNER
EXPORT_SYMBOL_GPL(ossi_ddr_vote);
#endif

#ifdef OSSI_DDR_OWNER
static int floor_set(const char *val, const struct kernel_param *kp)
{
	unsigned int uv;
	int ret = kstrtouint(val, 10, &uv);

	return ret ?: change_floor(uv);
}

static int floor_get(char *buf, const struct kernel_param *kp)
{
	guard(mutex)(&ddr_lock);
	return sysfs_emit(buf, "%u\n", floor_uv);
}

static const struct kernel_param_ops floor_ops = { .get = floor_get, .set = floor_set };
module_param_cb(ossi_vcore_floor_uv, &floor_ops, NULL, 0600);
#endif

static int ddr_status(char *buf, const struct kernel_param *kp)
{
	int n, i;

	guard(mutex)(&ddr_lock);
	if (!ddr)
		return sysfs_emit(buf, "unavailable\n");
	n = sysfs_emit(buf, "mtps=%u owned=%u raises=%u releases=%u error=%d",
		       measure(ddr), ddr->owned, ddr->raises, ddr->releases, ddr->error);
	if (!IS_ERR_OR_NULL(ddr->rc.regs))
		n += sysfs_emit_at(buf, n, " req=%u level=%d ctrl=%#x raw=%#x",
				   mt6873_get_dram_level(&ddr->rc), dram_level(ddr),
				   dvfsrc_read(&ddr->rc, DVFSRC_BASIC_CONTROL),
				   dvfsrc_read(&ddr->rc, DVFSRC_LEVEL));
	if (ddr->spm) {
		n += sysfs_emit_at(buf, n, " stage=%s flag=%#x init_flag=%#x vcore=%d",
				   ddr->stage, readl(ddr->spm + SPM_SW_FLAG_0),
				   ddr->init_flags, vcore_uv());
		n += sysfs_emit_at(buf, n, " boot_uv=%d init_uv=%d start_uv=%d peak_uv=%u",
				   ddr->boot_uv, ddr->init_uv, ddr->start_uv, ddr->peak_uv);
		n += sysfs_emit_at(buf, n, " guard=%u init_rc=%ld type=%lu uv_rc=%ld",
				   ddr->guarded, ddr->init_rc, ddr->dram_type, ddr->uv_rc);
		n += sysfs_emit_at(buf, n, " rates_rc=%ld start_rc=%ld vreq=%u",
				   ddr->rates.smc_rc, ddr->start_rc,
				   mt6873_get_vcore_level(&ddr->rc));
	}
#ifdef OSSI_DDR_OWNER
	n += sysfs_emit_at(buf, n, " waits=%u timeouts=%u retries=%u recoveries=%u retry_at=%lu",
			   ddr->waits, ddr->timeouts, ddr->retries, ddr->recoveries, ddr->retry_at);
	if (ddr->first_phase)
		n += sysfs_emit_at(buf, n, " first=%s at=%lu first_raw=%#x first_target=%#x first_req=%#x first_uv=%d",
				   ddr->first_phase, ddr->first_at, ddr->first_level,
				   ddr->first_target, ddr->first_req, ddr->first_uv);
#endif
	for (i = 0; i < ddr->rates.freq_count && i < ARRAY_SIZE(ddr->rates.freq_table); i++)
		n += sysfs_emit_at(buf, n, "%s%lu", i ? "," : " rates=",
				   ddr->rates.freq_table[i] / HZ_PER_MHZ);
	return n + sysfs_emit_at(buf, n, "\n");
}

static const struct kernel_param_ops ddr_ops = { .get = ddr_status };
module_param_cb(ossi_ddr_status, &ddr_ops, NULL, 0400);

/*
 * Observe the same mux order used by mtk-mmdvfs.c. Include gated clocks
 * because their clients may unmask them before requesting a new parent.
 * No clock or voltage is modified here. Missing parents veto any estimate.
 */
static int media_gear(struct device_node *np, const char *name, unsigned long *rate)
{
	struct clk *mux, *parent, *src;
	char prop[48];
	const char *source;
	int i, gear = -ENODATA;

	if (snprintf(prop, sizeof(prop), "mediatek,mux-%s", name) >= sizeof(prop) ||
	    of_property_count_strings(np, prop) != 4)
		return -EINVAL;
	mux = of_clk_get_by_name(np, name);
	if (IS_ERR(mux))
		return PTR_ERR(mux);
	parent = clk_get_parent(mux);
	*rate = clk_get_rate(mux);
	if (!parent || !*rate)
		goto out;
	for (i = 0; i < 4; i++) {
		if (of_property_read_string_index(np, prop, i, &source))
			break;
		src = of_clk_get_by_name(np, source);
		if (IS_ERR(src))
			continue;
		if (clk_is_match(parent, src))
			gear = i;
		clk_put(src);
	}
	if (!clk_is_match(parent, clk_get_parent(mux)))
		gear = -EAGAIN;
out:
	clk_put(mux);
	return gear;
}

static int vcore_status(char *buf, const struct kernel_param *kp)
{
	struct device_node *np __free(device_node) =
		of_find_compatible_node(NULL, NULL, "mediatek,mmdvfs");
	int n, i, count, gear, highest = 0;
	bool known = true;
	const char *name;

	{
		guard(mutex)(&ddr_lock);
		if (!ddr || !ddr->spm)
			return sysfs_emit(buf, "unavailable\n");
		n = sysfs_emit(buf, "fixed=%u measured_uv=%d ap=%u scp=%u hw=%d\n",
			       fixed_vcore(ddr), vcore_uv(), mt6873_get_vcore_level(&ddr->rc),
			       mt6873_get_vcp_level(&ddr->rc), controller_gear(ddr, true));
#ifdef OSSI_DDR_OWNER
		n += sysfs_emit_at(buf, n,
				   "dynamic=%u guard=%u floor=%u mm=%u mm_error=%d mask=%#x votes=%u,%u,%u\n",
				   ddr->dynamic, ddr->guarded, floor_uv, ddr->mm_uv, mm_error,
				   seen, votes[OSSI_DISP], votes[OSSI_MDP], votes[OSSI_SCP]);
		n += sysfs_emit_at(buf, n,
				   "scp_reset=%#x,%#x scp_error=%d apu_busy=%#x fault=%d restore=%d changes=%u\n",
				   ddr->scp_rst[0], ddr->scp_rst[1], ddr->scp_error,
				   ddr->apu_busy, ddr->fault, ddr->restore, ddr->changes);
#endif
		for (i = 0; i < ARRAY_SIZE(mt6893_voltages); i++)
			n += sysfs_emit_at(buf, n, "gear=%d nominal_uv=%u firmware_uv=%u\n",
					   i, mt6893_voltages[i], ddr->vcore_table[i]);
	}

	/* Never acquire the CCF prepare lock inside the vote critical section. */
	count = of_property_count_strings(np, "mediatek,support-mux");
	if (count != 10)
		return n + sysfs_emit_at(buf, n, "media_floor_uv=unknown\n");
	for (i = 0; i < count; i++) {
		unsigned long hz = 0;

		if (of_property_read_string_index(np, "mediatek,support-mux", i, &name))
			return n + sysfs_emit_at(buf, n, "media_floor_uv=unknown\n");
		gear = media_gear(np, name, &hz);
		if (gear < 0)
			known = false;
		else
			highest = max(highest, gear);
		n += sysfs_emit_at(buf, n, "mux=%.16s hz=%lu gear=%d\n", name, hz, gear);
	}
	if (!known)
		return n + sysfs_emit_at(buf, n, "media_floor_uv=unknown\n");
	return n + sysfs_emit_at(buf, n, "media_floor_uv=%u\n", mt6893_voltages[highest]);
}

static const struct kernel_param_ops vcore_ops = { .get = vcore_status };
module_param_cb(ossi_vcore_status, &vcore_ops, NULL, 0400);

static void release_ddr(void *data)
{
	guard(mutex)(&ddr_lock);
	if (ddr == data) {
		if (withdraw(ddr))
			pr_warn("Panfrost: DDR floor ownership changed\n");
		ddr = NULL;
	}
}

static void __iomem *ddr_map(struct device *dev, struct device_node *np,
			     int index, resource_size_t base, size_t size)
{
	struct resource r;

	if (of_address_to_resource(np, index, &r) ||
	    r.start != base || resource_size(&r) != size)
		return ERR_PTR(-EINVAL);
	return devm_ioremap_resource(dev, &r);
}

static int meter_init(struct device *dev, struct ossi_ddr *d)
{
	struct device_node *np __free(device_node) =
		of_find_compatible_node(NULL, NULL, "mediatek,mt6885-dramc");
	struct platform_device *pdev;
	struct fmeter_dev_t *m = &d->meter;
	u32 version;
	int ret;

	if (!np || !of_device_is_available(np) ||
	    of_property_read_u32(np, "fmeter-version", &version) || version != 1)
		return -ENODEV;
	pdev = of_find_device_by_node(np);
	if (!pdev)
		return -ENODEV;
	ret = fmeter_v1_init(pdev, m, version);
	put_device(&pdev->dev);
	if (ret || m->shu_of != 0x700 || m->crystal_freq != 52 ||
	    m->shu_lv.offset != 0x50c || m->pll_id.offset != m->shu_lv.offset)
		return -EINVAL;
	/* Channel zero of the four-channel DDRPHY, AO and non-AO windows. */
	d->ao = ddr_map(dev, np, 8, 0x10238000, SZ_8K);
	if (IS_ERR(d->ao))
		return PTR_ERR(d->ao);
	d->nao = ddr_map(dev, np, 12, 0x10236000, SZ_4K);
	if (IS_ERR(d->nao))
		return PTR_ERR(d->nao);
	d->dram.ddrphy_chn_base_ao = &d->ao;
	d->dram.ddrphy_chn_base_nao = &d->nao;
	d->dram.fmeter_dev_ptr = m;
	return 0;
}

static int vote_init(struct device *dev, struct ossi_ddr *d)
{
	static const struct dvfsrc_soc_data data = { .regs = mt6873_regs };
	struct device_node *np __free(device_node) =
		of_find_compatible_node(NULL, NULL, "mediatek,mt6893-dvfsrc");
	int ret;

	if (!np || !of_device_is_available(np))
		return -ENODEV;
	d->rc.dvd = &data;
	spin_lock_init(&d->rc.req_lock);
	d->rc.regs = ddr_map(dev, np, 0, 0x10012000, SZ_4K);
	if (IS_ERR(d->rc.regs))
		return PTR_ERR(d->rc.regs);
	if (ossi_ddr_start) {
		struct resource r;

		if (of_address_to_resource(np, 1, &r) ||
		    r.start != 0x10006000 || resource_size(&r) != SZ_4K ||
		    of_property_present(np, "dvfsrc-flag") ||
		    of_property_present(np, "dvfsrc-vmode") ||
		    of_property_present(np, "dvfsrc-bringup"))
			return -EINVAL;
		d->spm = devm_ioremap(dev, r.start, resource_size(&r));
		if (!d->spm)
			return -ENOMEM;
		d->init_rc = d->uv_rc = d->rates.smc_rc = d->start_rc = -ENODATA;
		d->stage = "existing";
		if (!running(d)) {
			ret = start_controller(d);
			if (ret)
				return ret;
			d->stage = "ready";
			return 0;
		}
		d->boot_uv = vcore_uv();
		if (!fixed_vcore(d) || d->boot_uv != 750000)
			return -EPERM;
		ret = query_vcore(d);
		if (ret)
			return ret;
	}
	if (!running(d))
		return -EHOSTDOWN;
	if (mt6873_get_dram_level(&d->rc))
		return -EBUSY;
	ret = dvfsrc_init_freq_info(&d->rates);
	if (ret)
		return ret;
	if (dram_level(d) < 0 || !measure(d))
		return -EAGAIN;
	return 0;
}

#ifdef OSSI_DDR_OWNER
static int ossi_ddr_init(struct device *dev)
#else
int ossi_ddr_init(struct device *dev)
#endif
{
	struct ossi_ddr *d;
	int ret;

	if (!of_machine_is_compatible("oplus,ossi"))
		return -ENODEV;
	d = devm_kzalloc(dev, sizeof(*d), GFP_KERNEL);
	if (!d)
		return -ENOMEM;
#ifdef OSSI_DDR_OWNER
	d->dev = dev;
#endif
	ret = meter_init(dev, d);
	if (ret)
		return ret;
	d->error = vote_init(dev, d);
	if (d->error) {
		d->rates.freq_count = 0;
		d->dynamic = false;
	}
	ret = devm_add_action_or_reset(dev, release_ddr, d);
	if (ret)
		return ret;
	guard(mutex)(&ddr_lock);
	if (ddr)
		return -EBUSY;
	ddr = d;
	dev_info(dev, "DDR rate %u MT/s, vote setup %d\n", measure(d), d->error);
	return d->error;
}

#ifdef OSSI_DDR_OWNER
static DEFINE_MUTEX(owner_lock);
static struct platform_device *provider;

static int ossi_probe(struct platform_device *pdev)
{
	struct device_node *np __free(device_node) =
		of_find_node_by_path("/soc/dvfsrc@10012000");

	guard(mutex)(&owner_lock);
	if (provider || !np || pdev->dev.of_node != np || !of_machine_is_compatible("oplus,ossi"))
		return -ENODEV;
	provider = pdev;
	return 0;
}

/* Early genpd clients can already vote. Wait until the previous handoff
 * point for PMIC, clocks and firmware, and keep ownership across GPU reprobes.
 */
int ossi_ddr_attach(void)
{
	int ret;

	guard(mutex)(&owner_lock);
	if (!provider)
		return -ENODEV;
	{
		guard(mutex)(&ddr_lock);
		if (ddr)
			return ddr->error;
	}
	ret = ossi_ddr_init(&provider->dev);
	if (ret || !ddr->dynamic)
		return ret;
	ret = ossi_mm_init();
	{
		guard(mutex)(&ddr_lock);
		mm_error = ret;
		if (!ret && mm) {
			ddr->apu_busy = apu_busy(ddr);
			ddr->scp_error = scp_idle(ddr);
			if (!ddr->scp_error) {
				votes[OSSI_SCP] = 0;
				seen |= BIT(OSSI_SCP);
			}
			ret = apply_votes(ddr);
		}
	}
	if (ret)
		dev_warn(&provider->dev, "VCORE handoff error %d; held at boot floor\n", ret);
	return 0;
}
EXPORT_SYMBOL_GPL(ossi_ddr_attach);

static void ossi_shutdown(struct platform_device *pdev)
{
	guard(mutex)(&owner_lock);
	guard(mutex)(&ddr_lock);
	if (!ddr)
		return;
	if (ddr->dynamic && hold_boot(ddr, -ESHUTDOWN))
		dev_warn(&pdev->dev, "VCORE boot floor unconfirmed\n");
	withdraw(ddr);
}

static void ossi_remove(struct platform_device *pdev)
{
	ossi_shutdown(pdev);
	guard(mutex)(&owner_lock);
	provider = NULL;
}

static const struct of_device_id ossi_match[] = {
	{ .compatible = "mediatek,mt6893-dvfsrc" },
	{}
};
MODULE_DEVICE_TABLE(of, ossi_match);

static struct platform_driver ossi_driver = {
	.probe = ossi_probe,
	.remove = ossi_remove,
	.shutdown = ossi_shutdown,
	.driver = {
		.name = "ossi-dvfsrc",
		.of_match_table = ossi_match,
		.suppress_bind_attrs = true,
	},
};

/* INIT and START are irreversible until reset. No module removal hook. */
static int __init ossi_driver_init(void)
{
	return platform_driver_register(&ossi_driver);
}
module_init(ossi_driver_init);

MODULE_DESCRIPTION("PEYM00 MT6893 shared VCORE and DDR DVFSRC provider");
MODULE_LICENSE("GPL");
#endif
