/* SPDX-License-Identifier: GPL-2.0 */
#ifndef OSSI_LPM_SPM_H
#define OSSI_LPM_SPM_H

int ossi_spm_init(void);       /* read-only, once at boot */
int ossi_spm_enable(void);     /* sleepable, once before enabling deep idle */
void ossi_spm_prepare(void);   /* mark a new suspend attempt */
void ossi_spm_resume(void);    /* non-sleeping, first CPU back */

#endif
