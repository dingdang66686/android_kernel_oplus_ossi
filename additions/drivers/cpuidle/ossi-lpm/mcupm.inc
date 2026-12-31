// SPDX-License-Identifier: GPL-2.0
/* Copyright (c) 2019 MediaTek Inc. */
static void mtk_mcupm_pwr_ctrl_setting(int dev)
{
	mbox_write(APMCU_MCUPM_MBOX_PWR_CTRL_EN, dev);
}

static void mtk_set_mcupm_pll_mode(unsigned int mode)
{
	if (mode < NF_MCUPM_ARMPLL_MODE)
		mbox_write(APMCU_MCUPM_MBOX_ARMPLL_MODE, mode);
}

static void mtk_set_mcupm_buck_mode(unsigned int mode)
{
	if (mode < NF_MCUPM_BUCK_MODE)
		mbox_write(APMCU_MCUPM_MBOX_BUCK_MODE, mode);
}

static bool mtk_mcupm_is_ready(void)
{
	int sta = MCUPM_TASK_INIT_FINISH;

	sta = mbox_read(APMCU_MCUPM_MBOX_TASK_STA);

	return sta == MCUPM_TASK_WAIT || sta == MCUPM_TASK_INIT_FINISH;
}

static void mtk_notify_subsys_ap_ready(void)
{
	int ready = 1;


	mbox_write(APMCU_MCUPM_MBOX_AP_READY, ready);
}

static void configure_mcupm(void)
{
	mtk_set_mcupm_pll_mode(MCUPM_ARMPLL_OFF);
	mtk_set_mcupm_buck_mode(MCUPM_BUCK_OFF_MODE);

	mtk_mcupm_pwr_ctrl_setting(
			 MCUPM_MCUSYS_CTRL |
#ifdef CONFIG_MTK_CM_MGR
			 MCUPM_CM_CTRL |
#endif
			 MCUPM_BUCK_CTRL |
			 MCUPM_ARMPLL_CTRL);
}
