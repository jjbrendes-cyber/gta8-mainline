// SPDX-License-Identifier: GPL-2.0
/*
 * Unisoc WCN (marlin3/UMW2652) SDIO transport - minimal port of the vendor
 * "sdiohal" (Samsung 4.14: drivers/misc/sprdwcn/sdio/sdiohal_main.c) onto
 * the mainline sdio_* API. Only the synchronous paths needed to boot CP2:
 *
 *  - func0 CMD52 byte access to the chip's AON/FBR registers (0x100..0x1ff),
 *    via a fake sdio_func with num 0 (vendor sdiohal_get_dev_func(), :889).
 *    sdio_f0_readb/writeb can't be used: they only allow 0xF0..0xFF.
 *  - "direct" (DT) mode: write the 32-bit CP system address into FBR
 *    0x15c..0x15f, then CMD53 to func1 register 0x0f (sdiohal_dt_set_addr :411,
 *    sdiohal_dt_write :634, sdiohal_dt_read :685, readl :570, writel :532).
 *  - "packet" (PT) mode: CMD53 fixed-address to func1 register 0x20
 *    (sdiohal_sdio_pt_write :107, sdiohal_sdio_pt_read :153).
 *
 * Left out: ADMA packer chains, tx/rx threads, wakelocks, runtime PM,
 * sleep handshake (CP2 is never allowed to sleep here), debugfs.
 */
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/kernel.h>
#include <linux/minmax.h>
#include <linux/mmc/card.h>
#include <linux/mmc/host.h>
#include <linux/mmc/sdio_func.h>
#include <linux/slab.h>

#include "wcn.h"

static void wcn_abort(struct wcn_dev *wd)
{
	int err;
	u8 v1, v2;

	sdio_claim_host(wd->func1);
	v1 = sdio_readb(wd->func0, 0x0, &err);
	sdio_writeb(wd->func0, WCN_VAL_ABORT_TRANS, WCN_CCCR_ABORT, &err);
	v2 = sdio_readb(wd->func0, 0x0, &err);
	sdio_release_host(wd->func1);
	dev_warn(wd->dev, "sdio abort: CCCR ver 0x%x -> 0x%x\n", v1, v2);
}

int wcn_aon_readb(struct wcn_dev *wd, unsigned int addr, u8 *val)
{
	int err = 0;
	u8 v;

	sdio_claim_host(wd->func1);
	v = sdio_readb(wd->func0, addr, &err);
	sdio_release_host(wd->func1);
	if (val)
		*val = v;
	return err;
}

int wcn_aon_writeb(struct wcn_dev *wd, unsigned int addr, u8 val)
{
	int err = 0;

	sdio_claim_host(wd->func1);
	sdio_writeb(wd->func0, val, addr, &err);
	sdio_release_host(wd->func1);
	return err;
}

/* caller holds the host */
static int wcn_dt_set_addr(struct wcn_dev *wd, u32 addr)
{
	int i, err = 0;

	for (i = 0; i < 4 && !err; i++)
		sdio_writeb(wd->func0, (addr >> (8 * i)) & 0xff,
			    WCN_FBR_SYSADDR0 + i, &err);
	return err;
}

/* vendor max_bytes() (sdiohal_main.c:618) == mainline sdio_max_byte_size() */
static unsigned int wcn_max_bytes(struct sdio_func *func)
{
	unsigned int mval = func->card->host->max_blk_size;

	if (func->card->quirks & MMC_QUIRK_BLKSZ_FOR_BYTE_MODE)
		mval = min(mval, func->cur_blksize);
	else
		mval = min(mval, func->max_blksize);
	if (func->card->quirks & MMC_QUIRK_BROKEN_BYTE_MODE_512)
		return min(mval, 511u);
	return min(mval, 512u);
}

static unsigned int wcn_chunk(struct wcn_dev *wd, unsigned int remainder)
{
	if (remainder >= wd->func1->cur_blksize)
		return wd->func1->cur_blksize;
	return min(remainder, wcn_max_bytes(wd->func1));
}

/* buf must be DMA-able (kmalloc) */
int wcn_dt_write(struct wcn_dev *wd, u32 sysaddr, const void *buf, unsigned int len)
{
	const u8 *p = buf;
	unsigned int n;
	int ret;

	sdio_claim_host(wd->func1);
	ret = wcn_dt_set_addr(wd, sysaddr);
	while (!ret && len) {
		n = wcn_chunk(wd, len);
		ret = sdio_memcpy_toio(wd->func1, WCN_DT_MODE_ADDR, (void *)p, n);
		p += n;
		len -= n;
	}
	sdio_release_host(wd->func1);
	if (ret) {
		dev_err(wd->dev, "dt write 0x%08x failed: %d\n", sysaddr, ret);
		wcn_dump_aon(wd);
		wcn_abort(wd);
	}
	return ret;
}

int wcn_dt_read(struct wcn_dev *wd, u32 sysaddr, void *buf, unsigned int len)
{
	u8 *p = buf;
	unsigned int n;
	int ret;

	sdio_claim_host(wd->func1);
	ret = wcn_dt_set_addr(wd, sysaddr);
	while (!ret && len) {
		n = wcn_chunk(wd, len);
		ret = sdio_memcpy_fromio(wd->func1, p, WCN_DT_MODE_ADDR, n);
		p += n;
		len -= n;
	}
	sdio_release_host(wd->func1);
	if (ret) {
		dev_err(wd->dev, "dt read 0x%08x failed: %d\n", sysaddr, ret);
		wcn_dump_aon(wd);
		wcn_abort(wd);
	}
	return ret;
}

int wcn_readl(struct wcn_dev *wd, u32 sysaddr, u32 *val)
{
	int ret;

	sdio_claim_host(wd->func1);
	ret = wcn_dt_set_addr(wd, sysaddr);
	if (!ret)
		*val = sdio_readl(wd->func1, WCN_DT_MODE_ADDR, &ret);
	sdio_release_host(wd->func1);
	if (ret) {
		dev_err(wd->dev, "readl 0x%08x failed: %d\n", sysaddr, ret);
		wcn_abort(wd);
	}
	return ret;
}

int wcn_writel(struct wcn_dev *wd, u32 sysaddr, u32 val)
{
	int ret;

	sdio_claim_host(wd->func1);
	ret = wcn_dt_set_addr(wd, sysaddr);
	if (!ret)
		sdio_writel(wd->func1, val, WCN_DT_MODE_ADDR, &ret);
	sdio_release_host(wd->func1);
	if (ret) {
		dev_err(wd->dev, "writel 0x%08x failed: %d\n", sysaddr, ret);
		wcn_abort(wd);
	}
	return ret;
}

/* packet mode; len must be a multiple of 4 (vendor), we always send blocks */
int wcn_pt_write(struct wcn_dev *wd, void *buf, unsigned int len)
{
	int ret;

	if (len % 4)
		return -EINVAL;
	sdio_claim_host(wd->func1);
	ret = sdio_writesb(wd->func1, WCN_PK_MODE_ADDR, buf, len);
	sdio_release_host(wd->func1);
	if (ret) {
		u8 b[4];
		int i;

		for (i = 0; i < 4; i++)
			wcn_aon_readb(wd, WCN_FBR_STBBA0 + i, &b[i]);
		dev_err(wd->dev, "pt write %u failed: %d (ok pac num %u)\n",
			len, ret, b[0] | b[1] << 8 | b[2] << 16 | b[3] << 24);
		wcn_abort(wd);
	}
	return ret;
}

int wcn_pt_read(struct wcn_dev *wd, void *buf, unsigned int len)
{
	int ret;

	sdio_claim_host(wd->func1);
	ret = sdio_readsb(wd->func1, buf, WCN_PK_MODE_ADDR, len);
	sdio_release_host(wd->func1);
	if (ret) {
		dev_err(wd->dev, "pt read %u failed: %d\n", len, ret);
		wcn_abort(wd);
	}
	return ret;
}

/* short version of sdiohal_dump_aon_reg() (sdiohal_main.c:459), read-only */
void wcn_dump_aon(struct wcn_dev *wd)
{
	u8 r[16], slp = 0xee;
	int i;

	for (i = 0; i < 16; i++)
		if (wcn_aon_readb(wd, WCN_CP_PMU_STATUS + i, &r[i]))
			r[i] = 0xee;
	wcn_aon_readb(wd, WCN_REG_BTWF_SLP_STS, &slp);
	dev_info(wd->dev, "aon 0x140: %*ph, BTWF_SLP_STS(0x148) 0x%02x\n", 16, r, slp);
}

int wcn_sdio_init(struct wcn_dev *wd)
{
	struct sdio_func *f = wd->func1;
	int ret;
	u8 v;

	/* fake func0 handle: only ->card and ->num are used by sdio_readb/writeb */
	wd->func0 = devm_kzalloc(wd->dev, sizeof(*wd->func0), GFP_KERNEL);
	if (!wd->func0)
		return -ENOMEM;
	wd->func0->card = f->card;
	wd->func0->num = 0;
	wd->func0->max_blksize = WCN_BLK_SIZE;

	/* sdiohal_probe() non-pwrseq branch (:1159): enable F1, block 840 */
	sdio_claim_host(f);
	ret = sdio_enable_func(f);
	if (ret) {
		sdio_release_host(f);
		dev_err(wd->dev, "enable func1 failed: %d\n", ret);
		return ret;
	}
	f->max_blksize = WCN_BLK_SIZE;
	ret = sdio_set_block_size(f, WCN_BLK_SIZE);
	sdio_release_host(f);
	if (ret) {
		dev_err(wd->dev, "set block size %d failed: %d (host max_blk_size %u)\n",
			WCN_BLK_SIZE, ret, f->card->host->max_blk_size);
		return ret;
	}
	dev_info(wd->dev, "func1 enabled, blksz %u, host max_blk_size %u max_req %u\n",
		 f->cur_blksize, f->card->host->max_blk_size,
		 f->card->host->max_req_size);

	/* sdiohal_enable_slave_irq() (:846): FBR 0x1ca |= 3 */
	ret = wcn_aon_readb(wd, WCN_FBR_DEINT_EN, &v);
	if (!ret)
		ret = wcn_aon_writeb(wd, WCN_FBR_DEINT_EN, v | WCN_VAL_DEINT_ENABLE);
	if (!ret)
		ret = wcn_aon_readb(wd, WCN_FBR_DEINT_EN, &v);
	dev_info(wd->dev, "slave irq enable: ret %d, FBR 0x1ca = 0x%02x\n", ret, v);
	return ret;
}

void wcn_sdio_exit(struct wcn_dev *wd)
{
	sdio_claim_host(wd->func1);
	sdio_disable_func(wd->func1);
	sdio_release_host(wd->func1);
}
