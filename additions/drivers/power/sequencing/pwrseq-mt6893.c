// SPDX-License-Identifier: GPL-2.0-only
/* MT6893 connectivity power sequencing with MT6359P.
 * The common rails precede the CONN domain. RF requests come later,
 * after the ConnInfra chip ID and analogue-die setup.
 */
#include <linux/delay.h>
#include <linux/mfd/mt6359/registers.h>
#include <linux/mfd/mt6359p/registers.h>
#include <linux/mfd/mt6397/core.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pwrseq/provider.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>

#define SPM_RC_CENTRAL_CFG1	0x504
#define VS2_SLEEP		0x188e
#define VS2_VOTER		0x18aa
#define VS2_VOTER_SET		0x18ac
#define VS2_VOTER_CLR		0x18ae
#define VS2_BT			BIT(4)
#define VS2_TARGET		MT6359_RG_BUCK_VS2_VOSEL_ADDR
#define VS2_FEEDBACK		MT6359_DA_VS2_VOSEL_ADDR
#define VS2_SEL			GENMASK(6, 0)
#define VS2_CONN_SEL		0x35
#define VS2_IDLE_SEL		0x2c
#define VS2_BT_SLEEP_SEL	0x2e
#define VCN13_TRIM		GENMASK(3, 0)
#define VCN13_BT_TRIM		7
#define VCN_LP			BIT(1)

enum vcn_id { VCN18, VCN13, VCN33_1, VCN33_2, VCN_COUNT };

struct vcn_desc {
	const char *name;
	unsigned int con, en, cfg, rc_mask, uv;
};

/* Use the actual OP_EN and OP_CFG registers, not their write-one aliases. */
static const struct vcn_desc rails[] = {
	[VCN18]   = { "vcn18", MT6359P_LDO_VCN18_CON0, 0x1c34, 0x1c3a, GENMASK(7, 4), 1800000 },
	[VCN13]   = { "vcn13", MT6359P_LDO_VCN13_CON0, 0x1c22, 0x1c28, GENMASK(7, 4), 1300000 },
	[VCN33_1] = { "vcn33_1", MT6359P_LDO_VCN33_1_CON0, 0x1be8, 0x1bee, GENMASK(6, 5), 3300000 },
	[VCN33_2] = { "vcn33_2", MT6359P_LDO_VCN33_2_CON0, 0x1c0e, 0x1c14, BIT(6), 3300000 },
};

struct vcn_state {
	unsigned int en, cfg, con;
};

struct mt6893_seq {
	struct device *dev;
	struct regmap *pmic;
	struct regmap *spm;
	struct regulator *supply[VCN_COUNT];
	struct vcn_state initial[VCN_COUNT];
	unsigned int saved_target;
	bool rc;
	bool fault;
};

static int read_state(struct mt6893_seq *seq, enum vcn_id id, struct vcn_state *s)
{
	const struct vcn_desc *r = &rails[id];
	int ret;

	ret = regmap_read(seq->pmic, r->en, &s->en);
	if (!ret)
		ret = regmap_read(seq->pmic, r->cfg, &s->cfg);
	if (!ret)
		ret = regmap_read(seq->pmic, r->con, &s->con);
	return ret;
}

static int check_input(struct mt6893_seq *seq, bool probe)
{
	unsigned int rc, target, sleep, actual, vote;
	int ret;

	ret = regmap_read(seq->spm, SPM_RC_CENTRAL_CFG1, &rc);
	if (!ret)
		ret = regmap_read(seq->pmic, MT6359_RG_BUCK_VS2_VOSEL_ADDR, &target);
	if (!ret)
		ret = regmap_read(seq->pmic, VS2_SLEEP, &sleep);
	if (!ret)
		ret = regmap_read(seq->pmic, VS2_VOTER, &vote);
	if (!ret)
		ret = regmap_read(seq->pmic, MT6359_DA_VS2_VOSEL_ADDR, &actual);
	if (ret)
		return ret;
	target &= MT6359_RG_BUCK_VS2_VOSEL_MASK;
	actual &= MT6359_DA_VS2_VOSEL_MASK;
	rc &= BIT(0);
	dev_info(seq->dev, "rc=%u VS2 target=%#x sleep=%#x vote=%#x actual=%#x\n",
		 rc, target, sleep & 0x7f, vote, actual);
	if (probe) {
		seq->rc = rc;
		return 0;
	}
	if (seq->rc != rc)
		return -EAGAIN;
	if (vote & VS2_BT || (vote && target != VS2_CONN_SEL))
		return -EBUSY;
	if ((target != 0x30 && target != VS2_CONN_SEL) ||
	    (sleep & VS2_SEL) != VS2_IDLE_SEL ||
	    (actual != VS2_IDLE_SEL && actual != target))
		return -ERANGE;
	seq->saved_target = target;
	return 0;
}

static int set_field(struct mt6893_seq *seq, unsigned int reg, unsigned int mask,
		     unsigned int value)
{
	unsigned int readback;
	int ret;

	ret = regmap_update_bits(seq->pmic, reg, mask, value);
	if (!ret)
		ret = regmap_read(seq->pmic, reg, &readback);
	if (ret)
		return ret;
	return (readback & mask) == value ? 0 : -EIO;
}

static int vs2_disable(struct pwrseq_device *p)
{
	struct mt6893_seq *seq = pwrseq_device_get_drvdata(p);
	unsigned int target, vote;
	int ret;

	if (seq->fault)
		return -EUCLEAN;
	if (seq->saved_target == VS2_CONN_SEL)
		return 0;
	ret = regmap_read(seq->pmic, VS2_VOTER, &vote);
	if (!ret)
		ret = regmap_read(seq->pmic, VS2_TARGET, &target);
	if (ret)
		goto fail;
	/* A new client may have joined since the first radio started. */
	if (vote || (target & VS2_SEL) != VS2_CONN_SEL)
		return 0;
	ret = set_field(seq, VS2_TARGET, VS2_SEL, seq->saved_target);
	if (!ret)
		return 0;
fail:
	seq->fault = true;
	dev_err(seq->dev, "VS2 restore failed: %d\n", ret);
	return -EUCLEAN;
}

/* Set the same active selector as the MT6893 vendor driver, once per
 * common power cycle. Only the BT sequencer requests an active vote.
 */
static int vs2_enable(struct pwrseq_device *p)
{
	struct mt6893_seq *seq = pwrseq_device_get_drvdata(p);
	int ret;

	if (seq->fault)
		return -EUCLEAN;
	ret = check_input(seq, false);
	if (ret || seq->saved_target == VS2_CONN_SEL)
		return ret;
	ret = set_field(seq, VS2_TARGET, VS2_SEL, VS2_CONN_SEL);
	if (ret && vs2_disable(p))
		return -EUCLEAN;
	return ret;
}

static int bt_vote(struct mt6893_seq *seq, bool enable)
{
	unsigned int vote;
	int ret;

	/* SET and CLR are write-one aliases. Never replay other clients' bits. */
	ret = regmap_write(seq->pmic, enable ? VS2_VOTER_SET : VS2_VOTER_CLR, VS2_BT);
	if (!ret)
		ret = regmap_read(seq->pmic, VS2_VOTER, &vote);
	if (ret)
		return ret;
	return !!(vote & VS2_BT) == enable ? 0 : -EIO;
}

static int boost_disable(struct pwrseq_device *p)
{
	struct mt6893_seq *seq = pwrseq_device_get_drvdata(p);
	int ret;

	/* Drop the LDO trim before reducing headroom on its shared input. */
	usleep_range(1000, 1200);
	ret = set_field(seq, MT6359P_VCN13_ANA_CON0, VCN13_TRIM, 0);
	if (!ret)
		ret = set_field(seq, VS2_SLEEP, VS2_SEL, VS2_IDLE_SEL);
	if (!ret)
		ret = bt_vote(seq, false);
	usleep_range(50, 100);
	if (!ret)
		return 0;
	seq->fault = true;
	dev_err(seq->dev, "BT supply restore failed: %d\n", ret);
	return -EUCLEAN;
}

static int boost_enable(struct pwrseq_device *p)
{
	struct mt6893_seq *seq = pwrseq_device_get_drvdata(p);
	unsigned int trim, target, sleep, vote, actual;
	int ret;

	if (seq->fault)
		return -EUCLEAN;
	usleep_range(1000, 1200);
	ret = regmap_read(seq->pmic, MT6359P_VCN13_ANA_CON0, &trim);
	if (!ret)
		ret = regmap_read(seq->pmic, VS2_TARGET, &target);
	if (!ret)
		ret = regmap_read(seq->pmic, VS2_SLEEP, &sleep);
	if (!ret)
		ret = regmap_read(seq->pmic, VS2_VOTER, &vote);
	if (ret)
		return ret;
	/* VCN13 selector 4 is 1.3 V. Reject an already-trimmed supply. */
	if ((trim & 0xf0f) != 0x400 || (vote & VS2_BT) ||
	    (sleep & VS2_SEL) != VS2_IDLE_SEL || (target & VS2_SEL) != VS2_CONN_SEL)
		return -EBUSY;
	ret = bt_vote(seq, true);
	if (!ret)
		ret = set_field(seq, VS2_SLEEP, VS2_SEL, VS2_BT_SLEEP_SEL);
	if (!ret)
		ret = regmap_read_poll_timeout(seq->pmic, VS2_FEEDBACK, actual,
				(actual & VS2_SEL) == VS2_CONN_SEL, 50, 2000);
	if (!ret)
		ret = set_field(seq, MT6359P_VCN13_ANA_CON0, VCN13_TRIM, VCN13_BT_TRIM);
	if (ret)
		return boost_disable(p) ? -EUCLEAN : ret;
	usleep_range(50, 100);
	dev_info(seq->dev, "BT vote acknowledged, VS2 feedback=%#x VCN13 trim=%u\n",
		 actual & (unsigned int)VS2_SEL, VCN13_BT_TRIM);
	return 0;
}

static int restore_control(struct mt6893_seq *seq, enum vcn_id id)
{
	const struct vcn_desc *r = &rails[id];
	const struct vcn_state *s = &seq->initial[id];
	unsigned int mask = seq->rc ? r->rc_mask : BIT(0);
	int ret;

	ret = regmap_update_bits(seq->pmic, r->en, mask, s->en);
	if (!ret)
		ret = regmap_update_bits(seq->pmic, r->cfg, mask, s->cfg);
	if (!ret)
		ret = regmap_update_bits(seq->pmic, r->con, VCN_LP, s->con);
	if (ret) {
		seq->fault = true;
		dev_err(seq->dev, "%s control restore failed: %d\n", r->name, ret);
		return -EUCLEAN;
	}
	return 0;
}

static int switch_rail(struct mt6893_seq *seq, enum vcn_id id, bool enable)
{
	const struct vcn_desc *r = &rails[id];
	unsigned int mask = seq->rc ? r->rc_mask : BIT(0);
	bool common = id == VCN18 || id == VCN13;
	int ret;

	if (seq->fault)
		return -EUCLEAN;
	if (!enable) {
		if (common || !seq->rc) {
			ret = regulator_disable(seq->supply[id]);
			if (ret) {
				seq->fault = true;
				return -EUCLEAN;
			}
		}
		return restore_control(seq, id);
	}
	ret = read_state(seq, id, &seq->initial[id]);
	if (ret)
		return ret;
	ret = regmap_update_bits(seq->pmic, r->cfg, mask, !seq->rc && common ? mask : 0);
	if (!ret)
		ret = regmap_update_bits(seq->pmic, r->con, VCN_LP,
					 seq->rc && common ? VCN_LP : 0);
	if (!ret)
		ret = regulator_set_voltage(seq->supply[id], r->uv, r->uv);
	if (!ret)
		ret = regmap_update_bits(seq->pmic, r->en, mask, mask);
	/* RC delegates both VCN33 gates to SRCLKEN. */
	if (!ret && (common || !seq->rc))
		ret = regulator_enable(seq->supply[id]);
	if (ret && restore_control(seq, id))
		return -EUCLEAN;
	return ret;
}

#define VCN_UNIT_FUNCS(_name, _id)						\
static int _name##_enable(struct pwrseq_device *p)				\
{										\
	return switch_rail(pwrseq_device_get_drvdata(p), _id, true);		\
}										\
static int _name##_disable(struct pwrseq_device *p)				\
{										\
	return switch_rail(pwrseq_device_get_drvdata(p), _id, false);		\
}

VCN_UNIT_FUNCS(vcn18, VCN18)
VCN_UNIT_FUNCS(vcn13, VCN13)
VCN_UNIT_FUNCS(vcn33_1, VCN33_1)
VCN_UNIT_FUNCS(vcn33_2, VCN33_2)

static const struct pwrseq_unit_data vs2 = {
	.name = "vs2", .enable = vs2_enable, .disable = vs2_disable,
};

static const struct pwrseq_unit_data vcn18 = {
	.name = "vcn18", .enable = vcn18_enable, .disable = vcn18_disable,
	.deps = (const struct pwrseq_unit_data *[]){ &vs2, NULL },
};

static const struct pwrseq_unit_data vcn13 = {
	.name = "vcn13", .enable = vcn13_enable, .disable = vcn13_disable,
	.deps = (const struct pwrseq_unit_data *[]){ &vcn18, NULL },
};

static const struct pwrseq_unit_data vcn33_1 = {
	.name = "vcn33_1", .enable = vcn33_1_enable, .disable = vcn33_1_disable,
	.deps = (const struct pwrseq_unit_data *[]){ &vcn13, NULL },
};

static const struct pwrseq_unit_data vcn33_2 = {
	.name = "vcn33_2", .enable = vcn33_2_enable, .disable = vcn33_2_disable,
	.deps = (const struct pwrseq_unit_data *[]){ &vcn33_1, NULL },
};

static const struct pwrseq_unit_data boost = {
	.name = "bt-vcn13", .enable = boost_enable, .disable = boost_disable,
	.deps = (const struct pwrseq_unit_data *[]){ &vcn13, NULL },
};

static const struct pwrseq_target_data common = { .name = "common", .unit = &vcn13 };
static const struct pwrseq_target_data bt = { .name = "bt", .unit = &vcn33_1 };
static const struct pwrseq_target_data wifi = { .name = "wifi", .unit = &vcn33_2 };
static const struct pwrseq_target_data bt_boost = { .name = "bt-boost", .unit = &boost };
static const struct pwrseq_target_data *targets[] = { &common, &bt, &wifi, &bt_boost, NULL };

static int mt6893_match(struct pwrseq_device *p, struct device *consumer)
{
	struct mt6893_seq *seq = pwrseq_device_get_drvdata(p);
	struct device_node *node __free(device_node) =
		of_parse_phandle(seq->dev->of_node, "mediatek,conninfra", 0);

	return node && node == consumer->of_node ? PWRSEQ_MATCH_OK : PWRSEQ_NO_MATCH;
}

static int mt6893_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np __free(device_node) =
		of_parse_phandle(dev->of_node, "pmic", 0);
	struct pwrseq_config config = {
		.parent = dev, .owner = THIS_MODULE, .match = mt6893_match,
		.targets = targets,
	};
	struct platform_device *pmic;
	struct mt6397_chip *chip;
	struct mt6893_seq *seq;
	int i, ret;

	if (!of_device_is_compatible(np, "mediatek,mt6359p") ||
	    !of_property_read_bool(np, "oplus,ossi-vcn-only"))
		return -ENODEV;
	seq = devm_kzalloc(dev, sizeof(*seq), GFP_KERNEL);
	if (!seq)
		return -ENOMEM;
	seq->dev = dev;
	seq->spm = syscon_regmap_lookup_by_phandle(dev->of_node, "mediatek,spm");
	if (IS_ERR(seq->spm))
		return PTR_ERR(seq->spm);
	pmic = of_find_device_by_node(np);
	if (!pmic)
		return -EPROBE_DEFER;
	chip = dev_get_drvdata(&pmic->dev);
	seq->pmic = chip ? chip->regmap : NULL;
	put_device(&pmic->dev);
	if (IS_ERR_OR_NULL(seq->pmic))
		return -EPROBE_DEFER;
	ret = check_input(seq, true);
	if (ret)
		return ret;
	for (i = 0; i < VCN_COUNT; i++) {
		struct vcn_state s;

		seq->supply[i] = devm_regulator_get_optional(dev, rails[i].name);
		if (IS_ERR(seq->supply[i]))
			return dev_err_probe(dev, PTR_ERR(seq->supply[i]), "%s\n", rails[i].name);
		ret = read_state(seq, i, &s);
		if (ret)
			return ret;
		dev_info(dev, "%s op_en=%#x op_cfg=%#x con=%#x\n",
			 rails[i].name, s.en, s.cfg, s.con);
	}
	config.drvdata = seq;
	return PTR_ERR_OR_ZERO(devm_pwrseq_device_register(dev, &config));
}

static const struct of_device_id mt6893_of_match[] = {
	{ .compatible = "mediatek,mt6893-conn-pwrseq" },
	{}
};
MODULE_DEVICE_TABLE(of, mt6893_of_match);

static struct platform_driver mt6893_driver = {
	.probe = mt6893_probe,
	.driver = {
		.name = "mt6893-conn-pwrseq",
		.of_match_table = mt6893_of_match,
		.suppress_bind_attrs = true,
	},
};
module_platform_driver(mt6893_driver);
MODULE_DESCRIPTION("MT6893 connectivity power sequencer");
MODULE_LICENSE("GPL");
