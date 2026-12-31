// SPDX-License-Identifier: GPL-2.0
/* PEYM00, G77 r0p1. MTK owns the rails, clock parents and thermal limits. */
#include <crypto/sha2.h>
#include <crypto/hash.h>
#include <linux/dma-mapping.h>
#include <linux/firmware.h>
#include <linux/iopoll.h>
#include <linux/platform_device.h>

#include "panfrost_device.h"
#include "panfrost_mmu.h"
#include "panfrost_regs.h"

/*
 * Arm 1691526 / TTRX_3485. Only accept the exact v2 firmware verified on
 * PEYM00. Its single 384-byte segment starts at byte 8 and maps at 4 GiB.
 * Do not interpret addresses, offsets or commands from arbitrary firmware.
 */
#define WA_VA SZ_4G
static const u8 wa_digest[SHA256_DIGEST_SIZE] = {
	0x1a,0x52,0xa7,0xf3,0xc7,0xc8,0xb1,0x5e,0x13,0xe2,0x26,0xd0,0x95,0x60,0x91,0x62,
	0x1a,0x83,0xba,0xaf,0xd8,0x0a,0x3f,0x93,0xde,0xbb,0x82,0x71,0x11,0x0e,0x59,0x51,
};

static void ossi_release_wa(void *data)
{
	struct panfrost_mmu *mmu = data;

	panfrost_mmu_ctx_put(mmu);
}

static int ossi_prepare_wa(struct panfrost_device *pf)
{
	struct panfrost_mmu *mmu;
	const struct firmware *fw;
	struct crypto_shash *hash;
	u8 digest[SHA256_DIGEST_SIZE];
	void *cpu;
	dma_addr_t dma;
	size_t mapped = 0;
	int ret;

	if (!panfrost_model_eq(pf, 0x9000) ||
	    (pf->features.revision >> 4) != 1 ||
	    !(pf->features.as_present & 1) || !(pf->features.js_present & 1) ||
	    pf->features.shader_present != 0x660067)
		return -ENODEV;
	ret = request_firmware(&fw, "valhall-1691526.wa", pf->base.dev);
	if (ret)
		return ret;
	ret = -EINVAL;
	if (fw->size != 440)
		goto release;
	hash = crypto_alloc_shash("sha256", 0, 0);
	if (IS_ERR(hash)) {
		ret = PTR_ERR(hash);
		goto release;
	}
	ret = crypto_shash_tfm_digest(hash, fw->data, fw->size, digest);
	crypto_free_shash(hash);
	if (ret)
		goto release;
	ret = -EBADMSG;
	if (memcmp(digest, wa_digest, sizeof(digest)))
		goto release;
	cpu = dmam_alloc_coherent(pf->base.dev, PAGE_SIZE, &dma, GFP_KERNEL);
	if (!cpu) {
		ret = -ENOMEM;
		goto release;
	}
	memcpy(cpu, fw->data + 8, 384);
	dma_wmb();
	mmu = panfrost_mmu_ctx_create(pf);
	if (IS_ERR(mmu)) {
		ret = PTR_ERR(mmu);
		goto release;
	}
	ret = devm_add_action_or_reset(pf->base.dev, ossi_release_wa, mmu);
	if (ret)
		goto release;
	ret = mmu->pgtbl_ops->map_pages(mmu->pgtbl_ops, WA_VA, dma, PAGE_SIZE, 1,
				  IOMMU_READ | IOMMU_WRITE | IOMMU_NOEXEC, GFP_KERNEL, &mapped);
	if (!ret && mapped != PAGE_SIZE)
		ret = -EIO;
	if (!ret)
		pf->ossi_wa = mmu;
release:
	release_firmware(fw);
	return ret;
}

/* Called with MMU reset, shader power on and no ordinary jobs running.
 * The stock flags are WAIT_POWERUP | LOGICAL_SHADER_POWER. Panfrost
 * already keeps shaders powered until runtime suspend. */
static int ossi_run_wa(struct panfrost_device *pf)
{
	u32 mask, gpu_mask, status = 0, as, ready;
	u32 cores = pf->features.shader_present;
	int ret;

	if (!pf->ossi_wa || !pf->ossi)
		return -EINVAL;
	ret = readl_poll_timeout(pf->iomem + SHADER_READY_LO, ready,
				 (ready & cores) == cores, 10, 10000);
	if (ret || gpu_read(pf, JS_COMMAND_NEXT(0)))
		return ret ?: -EBUSY;
	mask = gpu_read(pf, JOB_INT_MASK);
	gpu_mask = gpu_read(pf, GPU_INT_MASK);
	gpu_write(pf, JOB_INT_MASK, 0);
	gpu_write(pf, GPU_INT_MASK, 0);
	as = panfrost_mmu_as_get(pf, pf->ossi_wa);
	gpu_write(pf, JOB_INT_CLEAR, MK_JS_MASK(0));
	gpu_write(pf, JS_HEAD_NEXT_LO(0), lower_32_bits(WA_VA));
	gpu_write(pf, JS_HEAD_NEXT_HI(0), upper_32_bits(WA_VA));
	gpu_write(pf, JS_AFFINITY_NEXT_LO(0), cores);
	gpu_write(pf, JS_AFFINITY_NEXT_HI(0), 0);
	gpu_write(pf, JS_CONFIG_NEXT(0), JS_CONFIG_DISABLE_DESCRIPTOR_WR_BK | as);
	gpu_write(pf, JS_COMMAND_NEXT(0), JS_COMMAND_START);
	ret = readl_poll_timeout(pf->iomem + JOB_INT_RAWSTAT, status,
				 status & MK_JS_MASK(0), 10, 10000);
	status &= MK_JS_MASK(0);
	if (ret || status != JOB_INT_MASK_DONE(0)) {
		dev_err(pf->base.dev, "ossi: WA failed irq=%x slot=%x mmu=%x\n",
			status, gpu_read(pf, JS_STATUS(0)), gpu_read(pf, MMU_INT_RAWSTAT));
		ret = ret ?: -EIO;
	} else {
		pf->ossi_runs++;
		dev_info_ratelimited(pf->base.dev, "ossi: WA done #%u cores=%x\n",
				     pf->ossi_runs, cores);
	}
	gpu_write(pf, JOB_INT_CLEAR, status);
	panfrost_mmu_as_put(pf, pf->ossi_wa);
	gpu_write(pf, GPU_INT_MASK, gpu_mask);
	gpu_write(pf, JOB_INT_MASK, mask);
	return ret;
}
