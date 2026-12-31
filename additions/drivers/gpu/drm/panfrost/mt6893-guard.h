/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef OSSI_MT6893_GUARD_H
#define OSSI_MT6893_GUARD_H

/* Keep the handoff rate until the calibrated LVTS reading is valid. */
static unsigned int ossi_safe_mhz(unsigned int requested, int error,
				  int millicelsius, bool *hot)
{
	if (error || millicelsius < 0 || millicelsius >= 70000) {
		*hot = true;
		return 350;
	}
	if (millicelsius < 60000)
		*hot = false;
	if (*hot || requested < 350 || requested > 886)
		return 350;
	return requested;
}
#endif
