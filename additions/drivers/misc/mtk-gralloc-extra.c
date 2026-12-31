// SPDX-License-Identifier: GPL-2.0
/*
 * MTK Gralloc metadata ABI for the 4 metadata operations used by
 * 32/64-bit stock Gralloc. Does not handle GPU power or policy.
 */
#include <linux/init.h>
#include <linux/module.h>
#include <linux/of.h>

#include "metadata.h"

static int __init mtk_gralloc_extra_init(void)
{
	if (!of_machine_is_compatible("oplus,ossi"))
		return 0;
	if (!proc_create("ged", 0644, NULL, &ge_bridge))
		return -ENOMEM;
	return 0;
}
device_initcall(mtk_gralloc_extra_init);
