/* SPDX-License-Identifier: GPL-2.0 */
#ifndef OSSI_ADSP_HANDOFF_H
#define OSSI_ADSP_HANDOFF_H

/* Called on the same task at the end of prepare_late and in restore_early.
 * restore is also valid after a failed prepare or an early s2idle wake. */
int ossi_adsp_prepare(void);
int ossi_adsp_restore(void);

#endif
