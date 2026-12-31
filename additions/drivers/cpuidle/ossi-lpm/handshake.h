/* SPDX-License-Identifier: GPL-2.0 */
/* Only the MT6885 INIT -> AP_READY edge is owned by this driver. */
static bool settings_match(void)
{
	unsigned int mask = MCUPM_MCUSYS_CTRL | MCUPM_BUCK_CTRL | MCUPM_ARMPLL_CTRL;

#ifdef CONFIG_MTK_CM_MGR
	mask |= MCUPM_CM_CTRL;
#endif
	return mbox_read(APMCU_MCUPM_MBOX_ARMPLL_MODE) == MCUPM_ARMPLL_OFF &&
	       mbox_read(APMCU_MCUPM_MBOX_BUCK_MODE) == MCUPM_BUCK_OFF_MODE &&
	       mbox_read(APMCU_MCUPM_MBOX_PWR_CTRL_EN) == mask;
}

static bool mcupm_ready(void)
{
	return mtk_mcupm_is_ready() && mbox_read(APMCU_MCUPM_MBOX_AP_READY) == 1 &&
	       settings_match();
}

static int mcupm_start(void)
{
	unsigned int i;

	if (mcupm_ready())
		return 0;
	if (mbox_read(APMCU_MCUPM_MBOX_TASK_STA) != MCUPM_TASK_INIT ||
	    mbox_read(APMCU_MCUPM_MBOX_AP_READY) ||
	    mbox_read(APMCU_MCUPM_MBOX_PWR_CTRL_EN) ||
	    mbox_read(APMCU_MCUPM_MBOX_ARMPLL_MODE) ||
	    mbox_read(APMCU_MCUPM_MBOX_BUCK_MODE))
		return -EBUSY;

	configure_mcupm();
	if (!settings_match() ||
	    mbox_read(APMCU_MCUPM_MBOX_TASK_STA) != MCUPM_TASK_INIT)
		return -EIO;
	mtk_notify_subsys_ap_ready();
	for (i = 0; i < 500; i++) {
		if (mcupm_ready())
			return 0;
		usleep_range(2000, 4000);
	}
	return -ETIMEDOUT;
}
