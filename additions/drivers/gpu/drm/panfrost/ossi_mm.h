/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef OSSI_MM_H
#define OSSI_MM_H

int ossi_mm_init(void);
int ossi_mm_handoff(bool sleep);
int ossi_media_park(bool sleep);
void ossi_mm_exit(void);

#endif
