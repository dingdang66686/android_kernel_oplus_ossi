/* SPDX-License-Identifier: GPL-2.0 */
/* MT6359P on PEYM00. This revision uses STRUP_CON12, not TOP_RST_MISC. */
#define OSSI_SWCID          0x000a
#define OSSI_STRUP_CON12    0x0a12
#define OSSI_CPSWKEY        0x0a3a
#define OSSI_RST_MASK       0xf000
#define OSSI_TWO_KEYS_8S    0x3000

static int ossi_reset_check(struct regmap *map, unsigned int *state)
{
	int ret = regmap_read(map, OSSI_STRUP_CON12, state);

	if (ret)
		return ret;
	return (*state & OSSI_RST_MASK) == OSSI_TWO_KEYS_8S ? 0 : -ERANGE;
}

/* Before any child can use this bus. Follow the exp50 programming sequence. */
static int ossi_reset_arm(struct regmap *map)
{
	unsigned int id, before, after;
	int ret, lock_ret;

	ret = regmap_read(map, OSSI_SWCID, &id);
	if (ret)
		return ret;
	if ((id >> 8) != 0x59)
		return -ENODEV;
	ret = regmap_read(map, OSSI_STRUP_CON12, &before);
	if (ret)
		return ret;
	if ((before & OSSI_RST_MASK) == OSSI_TWO_KEYS_8S)
		return 0;

	ret = regmap_write(map, OSSI_CPSWKEY, 0x4729);
	if (!ret)
		ret = regmap_update_bits(map, OSSI_STRUP_CON12,
					 OSSI_RST_MASK, OSSI_TWO_KEYS_8S);
	lock_ret = regmap_write(map, OSSI_CPSWKEY, 0);
	if (lock_ret)
		return lock_ret;
	if (ret)
		return ret;
	return ossi_reset_check(map, &after);
}
