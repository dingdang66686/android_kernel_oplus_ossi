/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef OSSI_VCORE_H
#define OSSI_VCORE_H

/* Each client owns exactly one floor. Callers aggregate their subclients. */
enum ossi_client {
	OSSI_DISP,
	OSSI_MDP,
	OSSI_SCP,
	OSSI_CLIENT_COUNT
};

/* Sleepable. Nominal microvolts, or zero to relinquish this client. */
int ossi_vcore_vote(enum ossi_client id, unsigned int uv);

/* Serialized under the vote lock. Do not re-enter a vote from these hooks. */
struct ossi_vcore_ops {
	int (*pre)(unsigned int old_uv, unsigned int new_uv);
	int (*post)(unsigned int old_uv, unsigned int new_uv);
	int (*abort)(unsigned int old_uv, unsigned int new_uv);
};

int ossi_vcore_register(const struct ossi_vcore_ops *ops);
void ossi_vcore_unregister(const struct ossi_vcore_ops *ops);

#endif
