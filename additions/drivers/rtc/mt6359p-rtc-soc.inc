// SPDX-License-Identifier: GPL-2.0-only
/* MT6359P rtc_nvram_read/write and mtk_rtc_set_spare, adapted from
 * kernel_mtk6893/drivers/rtc/rtc-mt6397.c. Only fg-soc bits are writable.
 */
#include <linux/nvmem-provider.h>

static int rtc_nvram_read(void *priv, unsigned int offset, void *val, size_t bytes)
{
	struct mt6397_rtc *rtc = priv;
	static const unsigned int reg[] = { 0x1c, 0x22, 0x30 };
	unsigned int data;
	u8 *buf = val;
	int ret = 0;

	if (offset >= ARRAY_SIZE(reg) || bytes > ARRAY_SIZE(reg) - offset)
		return -EINVAL;
	mutex_lock(&rtc->lock);
	for (; bytes; bytes--, offset++) {
		ret = regmap_read(rtc->regmap, rtc->addr_base + reg[offset], &data);
		if (ret)
			break;
		*buf++ = offset == 2 ? data : data >> 8;
	}
	mutex_unlock(&rtc->lock);
	return ret;
}

static int rtc_nvram_write(void *priv, unsigned int offset, void *val, size_t bytes)
{
	struct mt6397_rtc *rtc = priv;
	unsigned int reg = rtc->addr_base + RTC_AL_SEC + 2 * RTC_OFFSET_MTH;
	unsigned int soc, data;
	int ret;

	if (offset != 1 || bytes != 1 || *(u8 *)val > 100)
		return -EINVAL;
	soc = *(u8 *)val << 8;
	mutex_lock(&rtc->lock);
	ret = regmap_read(rtc->regmap, reg, &data);
	if (!ret && !(data & BIT(15)))
		ret = -ENODATA;
	if (!ret && (data & GENMASK(14, 8)) != soc) {
		ret = regmap_update_bits(rtc->regmap, reg, GENMASK(14, 8), soc);
		if (!ret)
			ret = mtk_rtc_write_trigger(rtc);
		if (!ret)
			ret = regmap_read(rtc->regmap, reg, &data);
		if (!ret && (data >> 8) != (0x80 | (soc >> 8)))
			ret = -EIO;
	}
	mutex_unlock(&rtc->lock);
	return ret;
}

static int mtk_rtc_set_spare(struct mt6397_rtc *rtc)
{
	struct nvmem_config cfg = {
		.name = "mt6359p-rtc",
		.word_size = 1, .stride = 1, .size = 3,
		.root_only = true,
		.reg_read = rtc_nvram_read,
		.reg_write = rtc_nvram_write,
		.priv = rtc,
	};

	return devm_rtc_nvmem_register(rtc->rtc_dev, &cfg);
}
