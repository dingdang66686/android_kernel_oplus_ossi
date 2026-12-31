/* SPDX-License-Identifier: GPL-2.0 */
#ifndef OSSI_DISP_H
#define OSSI_DISP_H

#include <linux/types.h>

/* The caller owns the shared SMI/DISP opt-in and noirq call ordering.
 * Keep disp_ck running until off() and restore it before restore(). */
int ossi_disp_prepare(void);
bool ossi_disp_off(void);
int ossi_disp_restore(void);
unsigned int ossi_disp_epoch(void);

#endif
