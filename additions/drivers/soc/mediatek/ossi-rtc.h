/* SPDX-License-Identifier: GPL-2.0 */
/* PEYM00 LK consumes PDN1[4] once when PDN1[5:4] == 1. Match its
 * fastboot reboot-recovery path. Never clear a competing mode or alarm.
 */
#define OSSI_RTC_BBPU  0x0588
#define OSSI_RTC_PDN1  0x05b4
#define OSSI_RTC_PROT  0x05bc
#define OSSI_RTC_WRTGR 0x05c2

static int ossi_rtc_commit(struct regmap *map, unsigned int reg, unsigned int val)
{
	int ret = regmap_write(map, reg, val);

	if (!ret)
		ret = regmap_write(map, OSSI_RTC_WRTGR, 1);
	return ret ? ret : ossi_rtc_wait(map);
}

static int ossi_rtc_request(struct regmap *map)
{
	unsigned int before, after;
	int ret = ossi_rtc_wait(map);

	if (!ret)
		ret = regmap_read(map, OSSI_RTC_PDN1, &before);
	if (ret)
		return ret;
	if (before & 0x20)
		return -EBUSY;
	if (before & 0x10)
		return 0;
	ret = ossi_rtc_commit(map, OSSI_RTC_PROT, 0x586a);
	if (!ret)
		ret = ossi_rtc_commit(map, OSSI_RTC_PROT, 0x9136);
	if (!ret)
		ret = ossi_rtc_commit(map, OSSI_RTC_PDN1, before | 0x10);
	if (!ret)
		ret = regmap_read(map, OSSI_RTC_PDN1, &after);
	if (ret)
		return ret;
	return after == (before | 0x10) ? 0 : -EIO;
}
