/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef OSSI_DDR_H
#define OSSI_DDR_H
#define OSSI_DDR_OWNER 1

struct device;

/* All calls may sleep. Zero withdraws the GPU floor. */
#ifdef OSSI_DDR_OWNER
int ossi_ddr_attach(void);
#else
int ossi_ddr_init(struct device *dev);
#endif
int ossi_ddr_vote(unsigned int mtps);
unsigned int ossi_ddr_rate(void);

#endif
