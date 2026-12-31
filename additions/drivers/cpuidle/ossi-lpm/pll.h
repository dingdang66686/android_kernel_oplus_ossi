/* SPDX-License-Identifier: GPL-2.0 */
#ifndef OSSI_LPM_PLL_H
#define OSSI_LPM_PLL_H

#include <linux/types.h>
struct clk;

/* Borrow the exact CCF consumer held by the MMSYS clock provider. */
int ossi_disp_clock_register(struct clk *shared);
bool ossi_disp_clock_unregister(struct clk *shared);

/* S2idle only. Surround the MMDVFS handoff with hold and finish. */
int ossi_pll_hold(void);
int ossi_pll_prepare(void);
int ossi_pll_restore(void);
void ossi_pll_finish(void);
#endif
