/* SPDX-License-Identifier: GPL-2.0 */
/*
 * MT6885 spm_mtcmos_ctrl_dis(), kernel_mtk6893/drivers/clk/mediatek/
 * clk-mt6885-pg.c. Keep the original protection order in both directions.
 * The bus is shared: release only requests absent in the entry snapshot.
 */
#define DISP      BIT(20)
#define CHILDREN  (GENMASK(19, 12) | GENMASK(27, 23))
#define RST_B     BIT(0)
#define ISO       BIT(1)
#define ON        BIT(2)
#define ON_2ND    BIT(3)
#define CLK_DIS   BIT(4)
#define SRAM_PDN  BIT(8)
#define SRAM_ACK  BIT(12)
#define CTL_ON    (RST_B | ON | ON_2ND)
#define CTL_OFF   (ISO | CLK_DIS | SRAM_PDN | SRAM_ACK)
#define SMI       0x88880000U
#define CTL       0x350

struct fence {
	u16 req, set, clr, ack;
	u32 mask;
};

static const struct fence fences[] = {
	{ 0x2d0, 0x2d4, 0x2d8, 0x2ec, 0x05115541 }, /* MM stage 1 */
	{ 0x220, 0x2a0, 0x2a4, 0x228, BIT(6) },
	{ 0x2d0, 0x2d4, 0x2d8, 0x2ec, 0x0a228282 }, /* MM stage 2 */
	{ 0xbb4, 0xbb8, 0xbbc, 0xbc4, BIT(21) },
};

/* Only defined gates from graphics/display40/clk-mt6893-mm.c. */
static const struct {
	u16 status;
	u32 mask;
} gates[] = {
	{ 0x100, 0xffffffffU },
	{ 0x110, SMI | 0xffffU },
	{ 0x1a0, 0x03010101U },
};

static struct {
	u32 added[ARRAY_SIZE(fences)], cg[ARRAY_SIZE(gates)];
	bool active, sram, power, lost;
} tx;

static bool power_is(bool on)
{
	u32 a = rd(SPM, 0x16c), b = rd(SPM, 0x170);

	return on ? !!(a & b & DISP) : !((a | b) & DISP);
}

static bool parent_on(void)
{
	/* disp_sel in CLK_CFG_1. PLL restoration belongs to the caller. */
	u32 clk = rd(TOP, 0x20);

	return !(clk & BIT(7)) && (clk & 15) <= 9;
}

static bool idle(void)
{
	/* ISP, IPE, VDEC, VENC, MDP, camera incl. RAW and DP_TX. Also
	 * require DISP and GCE resource requests to have been released. */
	return (rd(SPM, 0) & 1) && parent_on() && power_is(true) &&
	       !((rd(SPM, 0x16c) | rd(SPM, 0x170)) & CHILDREN) &&
	       rd(SPM, CTL) == CTL_ON &&
	       !(rd(SPM, 0x114) & GENMASK(29, 26)) &&
	       !(rd(SPM, 0x118) & GENMASK(18, 15));
}

static void ctl_bit(u32 bit, bool set)
{
	u32 val = rd(SPM, CTL);

	wr(SPM, CTL, set ? val | bit : val & ~bit);
}

static int activate_fences(void)
{
	unsigned int i;
	int ret;

	for (i = 0; i < ARRAY_SIZE(fences); ++i) {
		const struct fence *f = &fences[i];

		tx.added[i] = f->mask & ~rd(INFRA, f->req);
		if (tx.added[i])
			wr(INFRA, f->set, tx.added[i]);
		ret = wait_mask(INFRA, f->req, f->mask, f->mask);
		if (!ret)
			ret = wait_mask(INFRA, f->ack, f->mask, f->mask);
		if (ret)
			return ret;
	}
	return 0;
}

static int release_fences(void)
{
	static const u8 order[] = { 1, 2, 3, 0 };
	unsigned int j;

	for (j = 0; j < ARRAY_SIZE(order); ++j) {
		unsigned int i = order[j];
		const struct fence *f = &fences[i];
		int ret;

		if (!tx.added[i])
			continue;
		wr(INFRA, f->clr, tx.added[i]);
		/* ACK can stay high on a neighbouring dormant domain. Stock
		 * ignores deassert ACK. Verify the actual request ownership. */
		ret = wait_mask(INFRA, f->req, f->mask, f->mask & ~tx.added[i]);
		if (ret)
			return ret;
		tx.added[i] = 0;
	}
	return 0;
}

static int restore_gates(void)
{
	unsigned int i;
	int ret;

	/* Bring back the four shared gates first. CCF uses dummy ops for
	 * these, so device runtime resume alone cannot turn them on. */
	wr(MM, 0x118, SMI);
	ret = wait_mask(MM, 0x110, SMI, 0);
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(gates); ++i) {
		u16 reg = gates[i].status;
		u32 changed = (rd(MM, reg) ^ tx.cg[i]) & gates[i].mask;

		if (changed & tx.cg[i])
			wr(MM, reg + 4, changed & tx.cg[i]);
		if (changed & ~tx.cg[i])
			wr(MM, reg + 8, changed & ~tx.cg[i]);
		ret = wait_mask(MM, reg, gates[i].mask, tx.cg[i]);
		if (ret)
			return ret;
	}
	return 0;
}

static int power_down(void)
{
	unsigned int i;
	int ret;

	if (!idle())
		return -EBUSY;
	/* The CRTC disconnects both DSC links and gates the active pipes
	 * on a successful stop. An AOD frame or stalled pipe must veto. */
	for (i = 0; i < ARRAY_SIZE(gates); ++i)
		tx.cg[i] = rd(MM, gates[i].status) & gates[i].mask;
	if ((tx.cg[0] & 0x7fdbc004) != 0x7fdbc004 ||
	    (tx.cg[1] & (SMI | 0x1f0f)) != 0x1f0f ||
	    rd(MM, 0xf54) || rd(MM, 0xf80) || !idle())
		return -EBUSY;
	tx.active = true;
	ret = activate_fences();
	if (ret || !idle())
		return ret ?: -EBUSY;

	tx.sram = true;
	ctl_bit(SRAM_PDN, true);
	ret = wait_mask(SPM, CTL, SRAM_PDN | SRAM_ACK, SRAM_PDN | SRAM_ACK);
	if (ret)
		return ret;
	tx.power = tx.lost = true;
	ctl_bit(ISO, true);
	ctl_bit(CLK_DIS, true);
	ctl_bit(RST_B, false);
	ctl_bit(ON, false);
	ctl_bit(ON_2ND, false);
	ret = wait_power(false);
	if (ret)
		return ret;
	return rd(SPM, CTL) == CTL_OFF ? 0 : -EIO;
}

static int power_up(void)
{
	int ret;

	if (!tx.active)
		return 0;
	if (!parent_on())
		return -ENOLINK;
	if (tx.power) {
		ctl_bit(ON, true);
		ctl_bit(ON_2ND, true);
		ret = wait_power(true);
		if (ret)
			return ret;
		ctl_bit(CLK_DIS, false);
		ctl_bit(ISO, false);
		ctl_bit(RST_B, true);
		tx.power = false;
	}
	if (tx.sram) {
		ctl_bit(SRAM_PDN, false);
		ret = wait_mask(SPM, CTL, SRAM_PDN | SRAM_ACK, 0);
		if (ret)
			return ret;
		tx.sram = false;
	}
	if (!power_is(true) || rd(SPM, CTL) != CTL_ON)
		return -EIO;
	ret = release_fences();
	if (!ret && tx.lost)
		ret = restore_gates();
	if (ret)
		return ret;
	tx.active = tx.lost = false;
	return 0;
}
