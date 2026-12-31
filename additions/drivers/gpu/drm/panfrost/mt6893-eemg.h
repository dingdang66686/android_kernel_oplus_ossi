/* SPDX-License-Identifier: GPL-2.0-only */
/* MT6893 two-bank GPU EEM. The hardware runs once, not on GPU runtime resume.
 * MediaTek's ENABLE_HT_FT always uses INIT02 rather than monitor voltages.
 * The LVTS guard supplies temperature changes without leaving a detector on.
 */
#include <linux/interrupt.h>
#include <linux/of_address.h>

static unsigned int ossi_eemg_mode;
module_param(ossi_eemg_mode, uint, 0600);
MODULE_PARM_DESC(ossi_eemg_mode, "0 nominal, 1 measure, 2 use previously validated measurement");
static int ossi_eemg_status;
module_param(ossi_eemg_status, int, 0400);
MODULE_PARM_DESC(ossi_eemg_status, "0 nominal, 1 measured, 2 selected, negative errno on failure");

struct ossi_eemg {
	struct mutex lock;
	struct panfrost_devfreq *df;
	bool pending;
	struct ossi_detector bank[2];
	u32 vb;
	bool attempted, measured, selected;
	int error, gpu_temp;
	unsigned long expires;
	struct ossi_opp table[ARRAY_SIZE(ossi_opps)];
};

static int ossi_eemg_freq(struct ossi_detector *det, u32 base)
{
	int i;

	det->num_freq_tbl = ARRAY_SIZE(ossi_avs_idx);
	for (i = 0; i < det->num_freq_tbl; i++) {
		u32 f = ossi_opps[ossi_avs_idx[i]].khz;

		det->freq_tbl[i] = DIV_ROUND_UP(f * 100, base);
		if (f > 675000)
			det->turn_pt++;
	}
	/* PEYM00 uses a single VB anchor and two INIT02 banks. The low
	 * bank skips index 8 and interpolates it from indices 7 and 9.
	 */
	return det->turn_pt == 7 && ossi_opps[ossi_avs_idx[1]].khz == 836000 ? 0 : -EINVAL;
}

static int ossi_eemg_table(struct ossi_eemg *e, int temp, struct ossi_opp *table)
{
	unsigned int i, extra = temp <= 10000 ? 7 : temp <= 25000 ? 4 : 0;

	if (temp < 0 || temp >= 70000 || !e->measured)
		return -ENODATA;
	memcpy(table, ossi_opps, sizeof(e->table));
	for (i = 0; i < ARRAY_SIZE(ossi_avs_idx); i++) {
		struct ossi_detector *det = &e->bank[i < e->bank[0].turn_pt];
		unsigned int raw = det->volt_tbl[i], idx = ossi_avs_idx[i];
		u32 val;

		if (raw < det->VMIN || raw > det->VMAX)
			return -ERANGE;
		/* eemg_set_eemg_volt(), volt_policy=1, no aging or offset.
		 * Never apply an unvalidated VB or repair a reversal by
		 * undercutting the lower frequency's measured voltage.
		 */
		val = i ? 40000 + (raw - det->DVTFIXED) * 625 : e->vb;
		val = clamp(val, 40000 + det->VMIN * 625, 40000 + (det->VMAX - det->DVTFIXED) * 625);
		val = min(val, ossi_opps[idx].volt) + extra * 625;
		if (i && val > table[ossi_avs_idx[i - 1]].volt)
			return -ERANGE;
		table[idx].volt = val;
		table[idx].vsram = max(val, 75000U);
	}
	ossi_avs_interpolate(table);
	for (i = 0; i < ARRAY_SIZE(ossi_opps); i++) {
		u32 val = table[i].volt;

		if (val < 55000 || val > 80000 || val % 625 ||
		    table[i].vsram != max(val, 75000U) ||
		    (i && val > table[i - 1].volt))
			return -ERANGE;
	}
	return 0;
}

static bool ossi_dt_is(struct device_node *np, const char *key, u32 expected)
{
	u32 v;

	return !of_property_read_u32(np, key, &v) && v == expected;
}

static bool ossi_dt_pair(struct device_node *np, const char *key, u32 offset, u32 mask)
{
	u32 pair[2];

	return !of_property_read_u32_array(np, key, pair, 2) &&
	       pair[0] == offset && pair[1] == mask;
}

static int ossi_eemg_bank(struct device_node *np, int bank, const u32 *fuses,
			  u32 vmin, struct ossi_detector *det)
{
	const char *name = bank ? "EEMG_DET_GPU_HI" : "EEMG_DET_GPU";
	struct device_node *node __free(device_node) = of_get_child_by_name(np, name);
	u32 idx = bank ? 15 : 16, data = fuses[idx];
	u32 freq = bank ? 836000 : 675000;

	/* Confirm the binding as well as the layout. EEMINITEN/MONEN
	 * are diagnostic fields only in the MT6893 EEMGPU drivers.
	 */
	if (!node || !data || data == U32_MAX ||
	    !ossi_dt_pair(node, "MDES", idx, 0xff000000) ||
	    !ossi_dt_pair(node, "BDES", idx, 0x00ff0000) ||
	    !ossi_dt_pair(node, "MTDES", idx, 0xff) ||
	    !ossi_dt_pair(node, "DCMDET", 13, 0xff00) ||
	    !ossi_dt_pair(node, "DCBDET", 13, 0xff) ||
	    !ossi_dt_pair(node, "VMIN", 0x218, 7) ||
	    of_property_read_u32_index(node, "VMIN-idx", vmin, &det->VMIN) ||
	    (det->VMIN != 0x18 && det->VMIN != 0x20) ||
	    !ossi_dt_is(node, "ctrl_id", bank) ||
	    !ossi_dt_is(node, "features", bank ? 3 : 2) ||
	    !ossi_dt_is(node, "loo_role", bank + 1) ||
	    !ossi_dt_is(node, "loo_couple", !bank) ||
	    !ossi_dt_is(node, "max_freq_khz", freq) ||
	    !ossi_dt_is(node, "volt_policy", 1) || !ossi_dt_is(node, "AGEM", 0) ||
	    !ossi_dt_is(node, "eemg_v_base", 40000) || !ossi_dt_is(node, "eemg_step", 625) ||
	    !ossi_dt_is(node, "pmic_base", 0) || !ossi_dt_is(node, "pmic_step", 625) ||
	    !ossi_dt_is(node, "low_temp_off", 4) || !ossi_dt_is(node, "extra_low_temp_off", 7) ||
	    !ossi_dt_is(node, "high_temp_off", 0))
		return -EINVAL;

#define OSSI_DET(field, key, val) do { \
	if (!ossi_dt_is(node, key, val)) \
		return -EINVAL; \
	det->field = (val); \
} while (0)
	OSSI_DET(VBOOT, "VBOOT", 0x38);
	OSSI_DET(VMAX, "VMAX", 0x60);
	OSSI_DET(VCO, "VCO", 0x18);
	OSSI_DET(DVTFIXED, "DVTFIXED", bank ? 6 : 1);
	OSSI_DET(DETWINDOW, "DETWINDOW", 0xa28);
	OSSI_DET(DTHI, "DTHI", 1);
	OSSI_DET(DTLO, "DTLO", 0xfe);
	OSSI_DET(DETMAX, "DETMAX", 0xffff);
	OSSI_DET(AGECONFIG, "AGECONFIG", 0x555555);
	OSSI_DET(DCCONFIG, "DCONFIG", 1);
	OSSI_DET(EEMCTL0, "EEMCTL0", 0x540003);
#undef OSSI_DET
	det->VMAX += det->DVTFIXED;
	det->MDES = data >> 24;
	det->BDES = (data >> 16) & 0xff;
	det->MTDES = data & 0xff;
	det->DCBDET = fuses[13] & 0xff;
	det->DCMDET = (fuses[13] >> 8) & 0xff;
	det->loo_role = bank + 1;
	if (!det->MDES || !det->BDES || !det->MTDES || !det->DCBDET || !det->DCMDET)
		return -ENODATA;
	return ossi_eemg_freq(det, freq);
}

static int ossi_eemg_config(struct device_node *np, struct ossi_eemg *e)
{
	struct device_node *cpu __free(device_node) =
		of_find_compatible_node(NULL, NULL, "mediatek,cpufreq-hw");
	const u8 *tag;
	u32 words, off, fuse[18], vb, vmin;
	int i, len, ret;

	if (!of_chosen || (cpu && of_property_present(cpu, "mcl50_load")) ||
	    !ossi_dt_is(np, "eemg-status", 1) || !ossi_dt_is(np, "eemg-initmon-gpu", 15) ||
	    !ossi_dt_is(np, "eemg-clamp-gpu", 0) || !ossi_dt_is(np, "eemg-offset-gpu", 255) ||
	    !ossi_dt_is(np, "thermal-bank", 4) || !ossi_dt_is(np, "gpu-vb", 1) ||
	    !ossi_dt_is(np, "devinfo-fake-ignore", 0x9860) ||
	    !ossi_dt_pair(np, "gpu-vb-efuse", 0x120, 0x1e00000) ||
	    of_property_count_u32_elems(np, "devinfo-idx") != ARRAY_SIZE(fuse))
		return -EINVAL;
	tag = of_get_property(of_chosen, "atag,devinfo", &len);
	if (!tag || len < 4)
		return -ENODATA;
	words = get_unaligned_le32(tag);
	tag += 4;
	if (words <= 0x218 / 4 || words > (len - 4) / 4 ||
	    (get_unaligned_le32(tag + 0x78) & 255) != 0x40 ||
	    (get_unaligned_le32(tag + 0x114) & 0x30))
		return -ENODATA;
	for (i = 0; i < ARRAY_SIZE(fuse); i++) {
		if (of_property_read_u32_index(np, "devinfo-idx", i, &off) ||
		    off != 0xc8 + i * 4)
			return -EINVAL;
		fuse[i] = get_unaligned_le32(tag + off);
		if (!(BIT(i) & 0x9860) && (!fuse[i] || fuse[i] == U32_MAX))
			return -ENODATA;
	}
	vb = (get_unaligned_le32(tag + 0x120) >> 21) & 15;
	vmin = get_unaligned_le32(tag + 0x218) & 7;
	if (vb >= 7 || of_property_read_u32_index(np, "gpu-vb-opp0", vb, &e->vb) ||
	    e->vb < 70000 || e->vb > 80000 || e->vb % 625)
		return -ERANGE;
	for (i = 0; i < ARRAY_SIZE(e->bank); i++) {
		ret = ossi_eemg_bank(np, i, fuse, vmin, &e->bank[i]);
		if (ret)
			return ret;
	}
	return 0;
}

/* The selected bank stays unchanged through the entire IRQ transaction.
 * Mask the exclusive level IRQ in the handler and inspect it synchronously.
 */
static irqreturn_t ossi_eemg_irq(int irq, void *data)
{
	disable_irq_nosync(irq);
	complete(data);
	return IRQ_HANDLED;
}

static int ossi_eemg_measure(void __iomem *base, int irq, struct ossi_eemg *e)
{
	DECLARE_COMPLETION_ONSTACK(done);
	u32 saved, sel, sts, v30, v74;
	int ret, i;

	ret = request_irq(irq, ossi_eemg_irq, IRQF_TRIGGER_HIGH | IRQF_NO_AUTOEN,
			  "mt6893-eemg", &done);
	if (ret)
		return ret;
	saved = readl(base + EEMGCORESEL);
	if (saved == U32_MAX || (readl(base + EEMGODINTST) & 3) != 3) {
		ret = -EBUSY;
		goto out;
	}
	for (i = 0; i < ARRAY_SIZE(e->bank); i++) {
		/* base_ops_switch_bank_gpu(), INIT02. Do not use the
		 * shared infra reset or change LVTS clocks or hardware trips.
		 */
		sel = ((saved & ~7U) | i | 0x0fff0000) & 0x0ffffeff;
		writel(sel, base + EEMGCORESEL);
		if ((readl(base + EEMGCORESEL) & 7) != i ||
		    readl(base + EEMGEN) || readl(base + EEMGINTEN)) {
			ret = -EBUSY;
			break;
		}
		ret = ossi_init02(base, &e->bank[i]);
		if (!ret) {
			udelay(200);
			reinit_completion(&done);
			enable_irq(irq);
			if (!wait_for_completion_timeout(&done, msecs_to_jiffies(20))) {
				disable_irq(irq);
				ret = -ETIMEDOUT;
			}
		}
		sts = readl(base + EEMGINTSTS);
		if (!ret && (sts != 1 || readl(base + EEMGEN) != 5 ||
			     (readl(base + EEMGODINTST) & BIT(i))))
			ret = -EIO;
		v30 = readl(base + EEMG_VOP30);
		v74 = readl(base + EEMG_VOP74);
		writel(0, base + EEMGEN);
		writel(0, base + EEMGINTEN);
		writel(~0U, base + EEMGINTSTS);
		if (readl(base + EEMGEN) || readl(base + EEMGINTEN) ||
		    readl(base + EEMGINTSTS))
			ret = -EIO;
		if (ret) {
			pr_warn("MT6893 EEMG bank %d failed %d, status %#x\n", i, ret, sts);
			break;
		}
		/* Prevent unsigned underflow or divide-by-zero in the vendor
		 * interpolation for the omitted low-bank sample.
		 */
		if (!v30 || !v74 || (!i && (v30 & 255) < ((v30 >> 8) & 255))) {
			ret = -ERANGE;
			break;
		}
		ossi_vop(&e->bank[i], v30, v74);
	}
	writel(saved, base + EEMGCORESEL);
	if (readl(base + EEMGCORESEL) != saved)
		ret = -EIO;
out:
	free_irq(irq, &done);
	return ret;
}

static int ossi_eemg_start(struct ossi_eemg *e)
{
	struct device_node *np __free(device_node) =
		of_find_compatible_node(NULL, NULL, "mediatek,eemgpu_fsm");
	struct platform_device *pdev;
	struct resource res;
	void __iomem *base;
	u32 spi[4];
	int irq, ret;

	if (!np || !of_device_is_available(np) || of_address_to_resource(np, 0, &res) ||
	    res.start != 0x1100b000 || resource_size(&res) != 0x1000 ||
	    of_property_read_u32_array(np, "interrupts", spi, 4) ||
	    spi[0] || spi[1] != 167 || spi[2] != 4 || spi[3])
		return -ENODEV;
	ret = ossi_eemg_config(np, e);
	if (ret)
		return ret;
	pdev = of_find_device_by_node(np);
	if (!pdev)
		return -ENODEV;
	irq = platform_get_irq(pdev, 0);
	put_device(&pdev->dev);
	if (irq <= 0)
		return irq ?: -ENXIO;
	res.start += 0xc00;
	if (!request_mem_region(res.start, resource_size(&res), "mt6893-eemg"))
		return -EBUSY;
	base = ioremap(res.start, resource_size(&res));
	ret = base ? ossi_eemg_measure(base, irq, e) : -ENOMEM;
	if (base)
		iounmap(base);
	release_mem_region(res.start, resource_size(&res));
	return ret;
}

/* Caller holds the bound LVTS device lock. The maximum of both actual
 * GPU channels implements MT6893 thermal-bank 4. No fallback sensor.
 */
static int ossi_eemg_sample(struct ossi_eemg *e, unsigned int mode)
{
	static const char * const names[] = { "lvts-ts5-0", "lvts-ts5-1" };
	struct ossi_opp table[ARRAY_SIZE(ossi_opps)];
	struct thermal_zone_device *tz;
	int i, temp, peak = 0, ret;

	if (e->error)
		return e->error;
	for (i = 0; i < ARRAY_SIZE(names); i++) {
		tz = thermal_zone_get_zone_by_name(names[i]);
		if (IS_ERR(tz) || thermal_zone_get_temp(tz, &temp) || temp < 0 || temp >= 70000)
			return -EAGAIN;
		peak = max(peak, temp);
	}
	if (!e->attempted) {
		if (mode != 1)
			return -EACCES;
		e->attempted = true;
		ret = ossi_eemg_start(e);
		if (ret)
			return ret;
		e->measured = true;
	}
	e->gpu_temp = peak;
	ret = ossi_eemg_table(e, peak, table);
	if (ret)
		return ret;
	if (!e->expires)
		pr_info("MT6893 EEMG INIT02 validated at %d mC, 886/836/675/350 MHz: %u/%u/%u/%u uV\n",
			peak, table[0].volt * 10, table[8].volt * 10,
			table[24].volt * 10, table[40].volt * 10);
	guard(mutex)(&e->lock);
	if (e->selected != (mode == 2) ||
	    (e->selected && memcmp(e->table, table, sizeof(table))))
		e->pending = true;
	memcpy(e->table, table, sizeof(table));
	e->expires = jiffies + msecs_to_jiffies(1000);
	e->selected = mode == 2;
	return mode;
}

static void ossi_eemg_refresh(struct ossi_eemg *e, bool valid)
{
	unsigned int mode = READ_ONCE(ossi_eemg_mode);
	int status = 0;

	if (!e)
		return;
	if (mode == 1 || mode == 2)
		status = valid ? ossi_eemg_sample(e, mode) : -EAGAIN;
	if (status <= 0) {
		e->gpu_temp = 0;
		guard(mutex)(&e->lock);
		e->pending |= e->selected;
		e->selected = false;
		if (e->attempted && status < 0 && (status != -EAGAIN || !e->measured))
			e->error = status;
	}
	if (status != READ_ONCE(ossi_eemg_status)) {
		if (status != -EAGAIN)
			pr_info("MT6893 EEMG status %d\n", status);
		WRITE_ONCE(ossi_eemg_status, status);
	}
}

static bool ossi_eemg_lookup(struct ossi_eemg *e, const struct ossi_opp *opp,
			      struct ossi_opp *out)
{
	if (!e || READ_ONCE(ossi_eemg_mode) != 2)
		return false;
	guard(mutex)(&e->lock);
	if (!e->selected || time_after_eq(jiffies, e->expires))
		return false;
	*out = e->table[opp - ossi_opps];
	return true;
}

static void ossi_eemg_pause(struct ossi_eemg *e)
{
	if (!e)
		return;
	guard(mutex)(&e->lock);
	e->pending |= e->selected;
	e->selected = false;
}

/* Once LVTS and the table lock have been dropped, request one devfreq
 * update on a table transition. Even a fixed-rate governor must reapply
 * the PMIC target. The lock order in ->target is devfreq then EEMG.
 */
static void ossi_eemg_retarget(struct ossi_eemg *e)
{
	struct devfreq *df;

	if (!e || !e->pending)
		return;
	df = e->df->devfreq;
	if (!df)
		return;
	guard(mutex)(&df->lock);
	if (!atomic_read(&df->suspend_count) && !update_devfreq(df))
		e->pending = false;
}
