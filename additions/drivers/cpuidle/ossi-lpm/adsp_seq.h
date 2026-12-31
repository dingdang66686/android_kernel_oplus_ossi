/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Retention sequence from MediaTek clk-mt6885-pg.c
 * spm_mtcmos_ctrl_adsp_dormant(). The caller owns an unbound, stopped ADSP.
 * No global POWERON_CONFIG_EN writes. Each step has a bounded ACK.
 */
#define PWR_RST_B       BIT(0)
#define PWR_ISO         BIT(1)
#define PWR_ON          BIT(2)
#define PWR_ON_2ND      BIT(3)
#define PWR_CLK_DIS     BIT(4)
#define SRAM_CKISO      BIT(5)
#define SRAM_ISOINT_B   BIT(6)
#define SRAM_SLEEP_B    BIT(9)
#define SRAM_ACK        BIT(13)
#define ADSP_ON         (PWR_RST_B | PWR_ON | PWR_ON_2ND | SRAM_ISOINT_B | SRAM_SLEEP_B | SRAM_ACK)
#define ADSP_OFF        (PWR_ISO | PWR_CLK_DIS | SRAM_CKISO)

enum adsp_step { UNTOUCHED, PROTECT, RETAIN, POWER };
static enum adsp_step step;

/* Only undo stages actually started, including partially acknowledged ones.
 * Never expose the bus if the power or SRAM restore failed. */
static int resume_dormant(void)
{
	int ret;

	if (step == POWER) {
		update_ctl(PWR_ON, true);
		update_ctl(PWR_ON_2ND, true);
		ret = wait_power(true);
		if (ret)
			return ret;
		update_ctl(PWR_CLK_DIS, false);
		update_ctl(PWR_ISO, false);
		update_ctl(PWR_RST_B, true);
		step = RETAIN;
	}
	if (step == RETAIN) {
		update_ctl(SRAM_SLEEP_B, true);
		ret = wait_sram(true);
		if (ret)
			return ret;
		udelay(1);
		update_ctl(SRAM_ISOINT_B, true);
		udelay(1);
		update_ctl(SRAM_CKISO, false);
		step = PROTECT;
	}
	if (step == PROTECT) {
		if (!domain_ready())
			return -EIO;
		ret = protect_bus(false);
		if (ret)
			return ret;
		step = UNTOUCHED;
	}
	return 0;
}

static int enter_dormant(void)
{
	int ret;

	step = PROTECT;
	ret = protect_bus(true);
	if (ret)
		return ret;
	step = RETAIN;
	update_ctl(SRAM_CKISO, true);
	update_ctl(SRAM_ISOINT_B, false);
	udelay(1);
	update_ctl(SRAM_SLEEP_B, false);
	ret = wait_sram(false);
	if (ret)
		return ret;
	step = POWER;
	update_ctl(PWR_ISO, true);
	update_ctl(PWR_CLK_DIS, true);
	update_ctl(PWR_RST_B, false);
	update_ctl(PWR_ON, false);
	update_ctl(PWR_ON_2ND, false);
	ret = wait_power(false);
	if (ret)
		return ret;
	return read_ctl() == ADSP_OFF ? 0 : -EIO;
}
