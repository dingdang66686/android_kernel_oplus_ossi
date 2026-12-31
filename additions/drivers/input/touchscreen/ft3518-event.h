/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#pragma once
#include <linux/types.h>

/* One-shot wake gestures. The sub-HAL arms a mask and consumes one packet per IRQ. */
#define FT3518_DOUBLETAP 1
#define FT3518_PRESS 2
struct ft3518_event {
	__u64 timestamp_ns;
	__u16 x, y;
	__u8 type, area;
	__u16 reserved;
};
