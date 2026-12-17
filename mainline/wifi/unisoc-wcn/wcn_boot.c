// SPDX-License-Identifier: GPL-2.0
/*
 * Unisoc WCN (marlin3/UMW2652) CP2 boot for the Galaxy Tab A8 on mainline.
 *
 * Minimal port of the vendor boot path (Samsung 4.14:
 * drivers/misc/sprdwcn/platform/wcn_boot.c), "5.2 only marlin" branch of
 * marlin_set_power() (:2452): download wcnmodem.bin, release CP2, cali
 * handshake, mem_pd ack, wait SYNC_ALL_FINISHED, close GNSS power domain,
 * then send ONE loopcheck AT command and read CP2's answer.
 *
 * Power, reset and enumeration are done by the mainline mmc core
 * (mmc-pwrseq-simple CHIP_EN/RST_N, see ../dt-snippet.dtsi); the chip's
 * rails and the 26 MHz/32 kHz clocks are whatever the vendor kernel left on
 * before kexec. No Wi-Fi netdev, no BT, no GNSS, no sleep, no PM.
 *
 * Optional DT child of the sdio1 host (func 1), only for RX/pub-int GPIO
 * polling (both are just read, never requested as IRQs):
 *	wcn@1 { reg = <1>;
 *		m2-wakeup-ap-gpios = <&ap_gpio 32 GPIO_ACTIVE_HIGH>;   data irq
 *		m2-to-ap-irq-gpios = <&ap_gpio 94 GPIO_ACTIVE_HIGH>; };  pub int
 */
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/firmware.h>
#include <linux/gpio/consumer.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/mmc/card.h>
#include <linux/mmc/sdio_func.h>
#include <linux/mmc/sdio_ids.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/reboot.h>
#include <linux/regmap.h>
#include <linux/sched/clock.h>
#include <linux/spi/spi.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/unaligned.h>
#include <linux/bitfield.h>
#include <linux/workqueue.h>

#include "wcn.h"

static char *fw_name = "wcnmodem.bin";
module_param(fw_name, charp, 0444);
MODULE_PARM_DESC(fw_name, "CP2 BT/Wi-Fi firmware (default wcnmodem.bin)");

static bool boot = true;
module_param(boot, bool, 0444);
MODULE_PARM_DESC(boot, "download + start CP2 at probe (0 = only enable func1 and read ids)");

static bool loopcheck = true;
module_param(loopcheck, bool, 0444);
MODULE_PARM_DESC(loopcheck, "send one at+loopcheck after boot and read the reply");

static bool gnss_pd_close = true;
module_param(gnss_pd_close, bool, 0444);
MODULE_PARM_DESC(gnss_pd_close, "close the GNSS power domain after boot like vendor path 5.2");

static bool pmic_power = true;
module_param(pmic_power, bool, 0444);
MODULE_PARM_DESC(pmic_power, "redo the vendor chip_power_on() PMIC part (vddwcn/wifipa/kpled + XTAL bound bits); 0 = only log them");

static unsigned int release_delay_ms;
module_param(release_delay_ms, uint, 0444);
MODULE_PARM_DESC(release_delay_ms, "wait after CP2 release before the first SYNC read (vendor: ~0)");

static unsigned int sync_retries = 2;
module_param(sync_retries, uint, 0444);
MODULE_PARM_DESC(sync_retries, "extra tries of the first SYNC read after an SDIO error (100 ms, then 1 s apart; each failure costs ~10 s)");

/* ---- PMIC: what the old kernel's marlin_shutdown() undid ---------------- */

/*
 * The vendor marlin_shutdown() (wcn_boot.c:2920), which runs in the OLD
 * kernel at the kexec jump while Wi-Fi is up, does: avdd12_bound_xtl(false),
 * wifipa_bound_xtl(false), wifipa (vddwifipa) off, avdd12 (vddwcn) off,
 * chip_en low. Nothing in mainline turns them back on. SDIO + the boot ROM
 * + direct-mode memory access only need the digital rails, so download
 * works, but once CP2 runs it starts its PLL/RF (analog vddwcn) and asks
 * the PMIC for the 26 MHz buffer via the WB request line (the "bound"
 * bits) -> CP2's AHB stalls -> every CMD53 into CP2 memory times out while
 * CMD52 to the SDIO slave still works (test 59). So redo the PMIC half of
 * chip_power_on() (wcn_boot.c:2092) before the download.
 */
static struct regmap *wcn_find_pmic(struct wcn_dev *wd)
{
	struct device_node *np;
	struct device *d;
	struct regmap *map;

	np = of_find_compatible_node(NULL, NULL, "sprd,sc2730");
	if (!np) {
		dev_warn(wd->dev, "pmic: no sprd,sc2730 node in DT\n");
		return NULL;
	}
	d = bus_find_device_by_of_node(&spi_bus_type, np);
	of_node_put(np);
	if (!d) {
		dev_warn(wd->dev, "pmic: sc2730 spi device not (yet) registered\n");
		return NULL;
	}
	map = dev_get_regmap(d, NULL);
	put_device(d);
	if (!map)
		dev_warn(wd->dev, "pmic: sc2730 has no regmap\n");
	return map;
}

static u32 pmic_rd(struct wcn_dev *wd, u32 reg)
{
	u32 v = 0xdead;

	regmap_read(wd->pmic, reg, &v);
	return v;
}

static void wcn_pmic_dump(struct wcn_dev *wd, const char *when)
{
	dev_info(wd->dev,
		 "pmic %s: vddwcn pd 0x%x vol 0x%x | wifipa pd 0x%x vol 0x%x | kpled 0x%x | sim2(dcxo18) pd 0x%x vol 0x%x | bound 1a4c 0x%x 1ac8 0x%x 1acc 0x%x\n",
		 when, pmic_rd(wd, SC2730_VDDWCN_PD), pmic_rd(wd, SC2730_VDDWCN_VOL),
		 pmic_rd(wd, SC2730_VDDWIFIPA_PD), pmic_rd(wd, SC2730_VDDWIFIPA_VOL),
		 pmic_rd(wd, SC2730_VDDKPLED), pmic_rd(wd, SC2730_VDDSIM2_PD),
		 pmic_rd(wd, SC2730_VDDSIM2_VOL), pmic_rd(wd, SC2730_AVDD12_PARENT_BOUND_CHIP),
		 pmic_rd(wd, SC2730_AVDD12_BOUND_WBREQ), pmic_rd(wd, SC2730_AVDD33_BOUND_WBREQ));
}

static void wcn_pmic_power_on(struct wcn_dev *wd)
{
	wd->pmic = wcn_find_pmic(wd);
	if (!wd->pmic)
		return;
	wcn_pmic_dump(wd, "before");
	if (!pmic_power)
		return;

	regmap_write(wd->pmic, SC2730_PWR_WR_PROT, SC2730_WR_UNLOCK);
	/* chip_power_on() order, after RST_N high (done by mmc-pwrseq): */
	/* wcn_avdd12_parent_bound_chip(false): 0x1a4c bit0 -> 0 */
	regmap_update_bits(wd->pmic, SC2730_AVDD12_PARENT_BOUND_CHIP, 0x1, 0x0);
	/* marlin_analog_power_enable(true): vddwcn 1.2 V on */
	regmap_update_bits(wd->pmic, SC2730_VDDWCN_VOL, GENMASK(5, 0), SC2730_VDDWCN_1V2);
	regmap_update_bits(wd->pmic, SC2730_VDDWCN_PD, BIT(0), 0);
	/* wcn_avdd12_bound_xtl(true): 0x1ac8 bit12 -> 1 */
	regmap_update_bits(wd->pmic, SC2730_AVDD12_BOUND_WBREQ, 0x1000, 0x1000);
	usleep_range(1000, 2000);	/* vendor 50 us + 1 ms after each bound */
	/* rfcustom_power_enable(true): vddkpled 2.8 V (Samsung board quirk) */
	regmap_update_bits(wd->pmic, SC2730_VDDKPLED,
			   SC2730_VDDKPLED_VOL | SC2730_VDDKPLED_PD,
			   FIELD_PREP(SC2730_VDDKPLED_VOL, SC2730_VDDKPLED_2V8));
	usleep_range(4000, 5000);
	/* wifipa_enable(1): vddwifipa 3.3 V; wcn_wifipa_bound_xtl(true) */
	regmap_update_bits(wd->pmic, SC2730_VDDWIFIPA_VOL, GENMASK(7, 0), SC2730_VDDWIFIPA_3V3);
	regmap_update_bits(wd->pmic, SC2730_VDDWIFIPA_PD, BIT(0), 0);
	regmap_update_bits(wd->pmic, SC2730_AVDD33_BOUND_WBREQ, 0x04, 0x04);
	usleep_range(5000, 6000);
	/* dcxo18 (vddsim2) left as is: BUFFER mode -> vendor switches it off anyway */
	wcn_pmic_dump(wd, "after");
}

/* ------------------------------------------------------------------------ */

static const char *wcn_chip_tag(u32 chipid)
{
	switch (chipid) {	/* wcn_get_chip_tag(), wcn_boot.c:201 */
	case WCN_CHIPID_AA: return "MLAA";
	case WCN_CHIPID_AB: return "MLAB";
	case WCN_CHIPID_AC:
	case WCN_CHIPID_AD: return "MLAC";
	default: return NULL;
	}
}

/* spi_read_rf_reg() + wcn_check_xtal_26m_clk(), wcn_boot.c:1532/1556 */
static void wcn_check_xtal(struct wcn_dev *wd)
{
	u32 v = ((WCN_AD_DCXO_BONDING_OPT & 0x7fff) << 16) | WCN_SPI_BIT31;

	if (wcn_writel(wd, WCN_SPI_BASE_ADDR, v))
		return;
	usleep_range(4000, 6000);
	if (wcn_readl(wd, WCN_SPI_BASE_ADDR, &v))
		return;
	v &= 0xffff;
	dev_info(wd->dev, "AD_DCXO_BONDING_OPT 0x%04x -> 26 MHz %s mode (DT: TSX)%s\n",
		 v, (v & WCN_BOUND_XO_MODE) ? "XO" : "BUFFER",
		 (v & WCN_BOUND_XO_MODE) ? "" :
		 " (vendor then switches dcxo18 off; we leave rails alone)");
}

/*
 * Pick the bytes to download, like the vendor does for the image it reads
 * from the wcnmodem partition (marlin_download_from_partition(), :455,
 * btwf_load_firmware_data(), :389) - we expect a dd copy of that partition:
 *  1. 8-byte "functionmask" prefix if bytes 0 and 1 are both zero (:425)
 *  2. optional 512-byte SEC header "BTHD" -> payload img_real_size (:479)
 *  3. optional "WCNM" pack -> entry whose tag matches the chip id (:327)
 *  4. else raw image: FIRMWARE_MAX_SIZE bytes (vendor always reads 0xe7400
 *     bytes from the partition; the real log showed magic 0x1a0aa0 = raw).
 */
static int wcn_pick_image(struct wcn_dev *wd, const struct firmware *fw,
			  const u8 **img, size_t *len)
{
	const u8 *p = fw->data;
	size_t n = fw->size;
	const struct wcn_sys_img_header *sec;
	const struct wcn_img_head *head;

	if (n < 16)
		return -EINVAL;
	dev_info(wd->dev, "%s: %zu bytes, first word 0x%08x\n", fw_name, n,
		 get_unaligned_le32(p));

	if (p[0] == 0 && p[1] == 0) {
		dev_info(wd->dev, "functionmask prefix %*ph -> skip 8 bytes\n", 8, p);
		p += 8;
		n -= 8;
	}

	sec = (const void *)p;
	if (n >= sizeof(*sec) && le32_to_cpu(sec->magic_num) == WCN_SEC_IMAGE_MAGIC) {
		u32 real = le32_to_cpu(sec->img_real_size);
		u32 sgn = le32_to_cpu(sec->img_signed_size);

		dev_info(wd->dev, "SEC header: real %u signed %u\n", real, sgn);
		if (!real || real > WCN_FIRMWARE_MAX_SIZE ||
		    sgn <= sizeof(*sec) + real || sizeof(*sec) + real > n) {
			dev_err(wd->dev, "bad SEC header\n");
			return -EINVAL;
		}
		*img = p + sizeof(*sec);
		*len = real;
		return 0;
	}

	head = (const void *)p;
	if (!memcmp(head->magic, "WCNM", 4)) {
		const char *tag = wcn_chip_tag(wd->chipid);
		const struct wcn_img_info *ii;
		int i;

		dev_info(wd->dev, "WCNM pack, %u images, want tag %s\n",
			 le32_to_cpu(head->img_count), tag ? tag : "?");
		if (!tag)
			return -ENODEV;
		for (i = 0; i < 2; i++) {	/* vendor checks the first two */
			ii = (const void *)(p + sizeof(*head) + i * sizeof(*ii));
			if ((const u8 *)(ii + 1) > p + n)
				break;
			if (memcmp(ii->tag, tag, 4))
				continue;
			if (le32_to_cpu(ii->offset) + (u64)le32_to_cpu(ii->size) > n)
				return -EINVAL;
			*img = p + le32_to_cpu(ii->offset);
			*len = le32_to_cpu(ii->size);
			dev_info(wd->dev, "image %.4s: off 0x%x size %zu\n",
				 ii->tag, le32_to_cpu(ii->offset), *len);
			return 0;
		}
		dev_err(wd->dev, "no %s image in pack\n", tag);
		return -ENOENT;
	}

	*img = p;
	*len = min_t(size_t, n, WCN_FIRMWARE_MAX_SIZE);
	dev_info(wd->dev, "raw image (magic 0x%x), sending %zu bytes%s\n",
		 get_unaligned_le32(p), *len,
		 n > WCN_FIRMWARE_MAX_SIZE ? " (clamped to FIRMWARE_MAX_SIZE)" : "");
	return 0;
}

/* btwifi_download_firmware() loop, wcn_boot.c:889 */
static int wcn_download(struct wcn_dev *wd, const u8 *img, size_t len)
{
	size_t off = 0, n;
	ktime_t t0 = ktime_get();
	int ret;

	while (off < len) {
		n = min_t(size_t, len - off, WCN_PACKET_SIZE);
		memcpy(wd->buf, img + off, n);
		ret = wcn_dt_write(wd, WCN_CP_START_ADDR + off, wd->buf, n);
		if (ret) {
			dev_err(wd->dev, "download failed at 0x%zx: %d\n", off, ret);
			return ret;
		}
		off += n;
	}
	dev_info(wd->dev, "downloaded %zu bytes to 0x%08x in %lld ms\n", len,
		 WCN_CP_START_ADDR, ktime_ms_delta(ktime_get(), t0));

	/* cheap readback of the first 32 bytes */
	if (!wcn_dt_read(wd, WCN_CP_START_ADDR, wd->buf, 32))
		dev_info(wd->dev, "readback %s: %*ph\n",
			 memcmp(wd->buf, img, 32) ? "MISMATCH" : "ok", 32, wd->buf);
	return 0;
}

/* PUB_INT poll instead of the vendor pub_int_isr()/thread (sdio_int.c:87) */
static u8 wcn_pub_int_poll(struct wcn_dev *wd)
{
	u8 sts = 0;

	if (wd->pub_gpio && !gpiod_get_value_cansleep(wd->pub_gpio))
		return 0;
	if (wcn_aon_readb(wd, WCN_REG_PUB_INT_STS0, &sts) || !sts)
		return 0;
	wcn_aon_writeb(wd, WCN_REG_PUB_INT_CLR0, sts);
	dev_info(wd->dev, "PUB_INT_STS0 0x%02x%s%s%s%s\n", sts,
		 sts & WCN_PUB_MEM_SAVE_BIN ? " MEM_SAVE_BIN" : "",
		 sts & WCN_PUB_REQ_SLP ? " REQ_SLP(ignored: CP2 stays awake)" : "",
		 sts & WCN_PUB_WAKEUP_ACK ? " WAKEUP_ACK" : "",
		 sts & (WCN_PUB_WIFI_OPEN | WCN_PUB_BT_OPEN |
			WCN_PUB_WIFI_CLOSE | WCN_PUB_BT_CLOSE) ? " WIFI/BT_OPEN/CLOSE" : "");
	return sts;
}

/* marlin_start_run(), wcn_boot.c:1622 */
static int wcn_start_cp2(struct wcn_dev *wd)
{
	u32 v;
	u8 en;
	int ret;

	/* sdio_pub_int_btwf_en0() (sleep/sdio_int.c:252) */
	ret = wcn_aon_readb(wd, WCN_REG_PUB_INT_EN0, &en);
	if (ret)
		return ret;
	en |= WCN_PUB_REQ_SLP | WCN_PUB_MEM_SAVE_BIN | WCN_PUB_WIFI_OPEN |
	      WCN_PUB_BT_OPEN | WCN_PUB_WIFI_CLOSE | WCN_PUB_BT_CLOSE;
	ret = wcn_aon_writeb(wd, WCN_REG_PUB_INT_EN0, en);
	if (ret)
		return ret;
	dev_info(wd->dev, "PUB_INT_EN0 = 0x%02x\n", en);

	ret = wcn_readl(wd, WCN_CP_RESET_REG, &v);
	if (ret)
		return ret;
	dev_info(wd->dev, "CP_RESET_REG 0x%08x = 0x%x (expect bit0 set = held)\n",
		 WCN_CP_RESET_REG, v);
	v &= ~1u;
	ret = wcn_writel(wd, WCN_CP_RESET_REG, v);
	if (ret)
		return ret;
	wd->boot_ns = local_clock();
	ret = wcn_readl(wd, WCN_CP_RESET_REG, &v);
	if (!ret)
		dev_info(wd->dev, "CP2 released, CP_RESET_REG now 0x%x\n", v);
	wd->booted_cp2 = true;
	return ret;
}

/* marlin_write_cali_data(), wcn_boot.c:1467: TSX dac = 0xffff (no file) */
static int wcn_write_cali(struct wcn_dev *wd)
{
	u32 st = 0;
	int i, ret;
	unsigned int retry = 0;

	if (release_delay_ms) {
		dev_info(wd->dev, "fallback: waiting %u ms after release before first SYNC read\n",
			 release_delay_ms);
		msleep(release_delay_ms);
	}
	for (i = 0; i <= 65; i++) {
		ret = wcn_readl(wd, WCN_SYNC_ADDR, &st);
		if (ret && i == 0 && retry < sync_retries) {
			unsigned int ms = retry ? 1000 : 100;
			u8 slp = 0xee;

			wcn_aon_readb(wd, WCN_REG_BTWF_SLP_STS, &slp);
			dev_info(wd->dev, "fallback %u/%u: first SYNC read failed (%d), BTWF_SLP_STS 0x%02x, retry in %u ms\n",
				 retry + 1, sync_retries, ret, slp, ms);
			wcn_pub_int_poll(wd);
			msleep(ms);
			retry++;
			i = -1;
			continue;
		}
		if (ret)
			return ret;
		if (st == WCN_SYNC_CALI_WAITING)
			break;
		usleep_range(3000, 5000);
	}
	if (st != WCN_SYNC_CALI_WAITING) {
		dev_err(wd->dev, "CP2 never reached CALI_WAITING, sync 0x%08x\n", st);
		return -ETIMEDOUT;
	}
	dev_info(wd->dev, "CP2 sync = CALI_WAITING after ~%d polls\n", i);

	put_unaligned_le16(0xffff, wd->buf);	/* sync_f.tsx_dac_data, offset 0x18 */
	ret = wcn_dt_write(wd, WCN_SYNC_ADDR +
			   offsetof(struct wcn_sync_info, tsx_dac_data), wd->buf, 2);
	if (!ret)
		ret = wcn_writel(wd, WCN_SYNC_ADDR, WCN_SYNC_CALI_WRITE_DONE);
	if (!ret)
		dev_info(wd->dev, "cali: tsx_dac 0xffff written, CALI_WRITE_DONE\n");
	return ret;
}

/*
 * mem_pd_save_bin() (platform/mem_pd_mgr.c:490): CP2 firmware with mem-pd
 * support raises MEM_SAVE_BIN and spins in while(1) until AP_INT_CP0 bit3.
 * The vendor first saves the Wi-Fi/BT code RAM and powers it down; we only
 * ack, so all CP2 RAM stays powered (fine for boot; see MILESTONE2.md).
 */
static void wcn_mem_pd_ack(struct wcn_dev *wd)
{
	ktime_t end = ktime_add_ms(ktime_get(), 2000);	/* CP_NO_MEM_PD_TIMEROUT */

	while (ktime_before(ktime_get(), end)) {
		if (wcn_pub_int_poll(wd) & WCN_PUB_MEM_SAVE_BIN) {
			wcn_aon_writeb(wd, WCN_REG_AP_INT_CP0, WCN_APINT_SAVE_CP_MEM);
			dev_info(wd->dev, "mem_pd: MEM_SAVE_BIN -> acked SAVE_CP_MEM (no RAM power-down)\n");
			return;
		}
		usleep_range(5000, 10000);
	}
	dev_info(wd->dev, "mem_pd: no MEM_SAVE_BIN in 2 s (vendor: cp_version=1, fine)\n");
}

/* check_cp_ready(), wcn_boot.c:1663 */
static int wcn_wait_ready(struct wcn_dev *wd)
{
	struct wcn_sync_info *s = (void *)wd->buf;
	int i, ret;

	for (i = 0; i <= 2500; i++) {
		ret = wcn_dt_read(wd, WCN_SYNC_ADDR, s, sizeof(*s));
		if (ret)
			return ret;
		if (le32_to_cpu(s->init_status) == WCN_SYNC_ALL_FINISHED)
			break;
		wcn_pub_int_poll(wd);
		usleep_range(3000, 5000);
	}
	dev_info(wd->dev, "sync: status 0x%08x prj_type 0x%x bt 0x%x-0x%x wifi 0x%x-0x%x (%d polls)\n",
		 le32_to_cpu(s->init_status), le32_to_cpu(s->prj_type),
		 le32_to_cpu(s->mem_pd_bt_start_addr), le32_to_cpu(s->mem_pd_bt_end_addr),
		 le32_to_cpu(s->mem_pd_wifi_start_addr), le32_to_cpu(s->mem_pd_wifi_end_addr), i);
	return le32_to_cpu(s->init_status) == WCN_SYNC_ALL_FINISHED ? 0 : -ETIMEDOUT;
}

/* gnss_powerdomain_close(), wcn_boot.c:2212 */
static void wcn_gnss_pd_close(struct wcn_dev *wd)
{
	u32 v, nv;
	int i;

	if (wcn_readl(wd, WCN_CGM_GNSS_FAKE_CFG, &v))
		return;
	wcn_writel(wd, WCN_CGM_GNSS_FAKE_CFG, v & ~WCN_CGM_GNSS_FAKE_SEL);
	for (i = 0; i < 3; i++) {
		if (wcn_readl(wd, WCN_CGM_GNSS_FAKE_CFG, &v) || !(v & 3))
			break;
	}
	if (wcn_readl(wd, WCN_PD_GNSS_SS_AON_CFG4, &v))
		return;
	nv = (v | WCN_FORCE_DEEP_SLEEP | WCN_PD_AUTO_EN) & ~WCN_CHIP_DEEP_SLP_EN;
	dev_info(wd->dev, "gnss pd close: AON_CFG4 0x%x -> 0x%x\n", v, nv);
	wcn_writel(wd, WCN_PD_GNSS_SS_AON_CFG4, nv);
}

/* ---- one loopcheck: packet tx (sdiohal_tx.c:13) + rx (sdiohal_rx.c:211) */

static u32 wcn_puh(unsigned int type, unsigned int sub, unsigned int len, bool eof)
{
	return FIELD_PREP(WCN_PUH_TYPE, type) | FIELD_PREP(WCN_PUH_SUBTYPE, sub) |
	       FIELD_PREP(WCN_PUH_LEN, len) | (eof ? WCN_PUH_EOF : 0);
}

static int wcn_tx_at(struct wcn_dev *wd, const char *cmd)
{
	unsigned int len = strlen(cmd), used;

	memset(wd->buf, 0, WCN_BLK_SIZE * 2);
	put_unaligned_le32(wcn_puh(0, WCN_CHN_AT_TX, len, false), wd->buf);
	memcpy(wd->buf + 4, cmd, len);
	used = 4 + WCN_ALIGN_4(len);
	put_unaligned_le32(wcn_puh(0, 0, 0, true), wd->buf + used);	/* eof */
	used += 4;
	dev_info(wd->dev, "tx chn %d: %s", WCN_CHN_AT_TX, cmd);
	return wcn_pt_write(wd, wd->buf, WCN_ALIGN_BLK(used));
}

/* vendor sdiohal_rx_adapt_set_dtbs() */
static void wcn_rx_set_dtbs(struct wcn_dev *wd, unsigned int len)
{
	unsigned int off;

	if (!len) {
		wd->rx_dtbs = WCN_MAX_PAC_SIZE;
		return;
	}
	off = (len >> 10) + 1;
	len = WCN_ALIGN_BLK(len + 8 * off + 64);
	wd->rx_dtbs = min_t(unsigned int, len, WCN_RX_RECVBUF_LEN);
}

static void wcn_rx_parse(struct wcn_dev *wd, unsigned int valid)
{
	unsigned int pos = 0;

	while (pos + 4 <= valid && pos + 4 <= wd->rx_dtbs) {
		u32 h = get_unaligned_le32(wd->rxbuf + pos);
		unsigned int type = FIELD_GET(WCN_PUH_TYPE, h);
		unsigned int sub = FIELD_GET(WCN_PUH_SUBTYPE, h);
		unsigned int len = FIELD_GET(WCN_PUH_LEN, h);
		unsigned int chn = sub + WCN_CHN_TX_NUM;
		unsigned int show;

		if (h & WCN_PUH_EOF)
			break;
		if (h & WCN_PUH_CSUM)
			len += 2;
		if (!len || pos + 4 + len > wd->rx_dtbs) {
			dev_warn(wd->dev, "rx: bad puh 0x%08x at %u\n", h, pos);
			break;
		}
		show = min(len, 96u);
		dev_info(wd->dev, "rx type %u chn %u (%s) len %u: %*pE\n", type, chn,
			 chn == WCN_CHN_LOOPCHECK_RX ? "loopcheck" :
			 chn == WCN_CHN_AT_RX ? "atcmd" :
			 chn == WCN_CHN_ASSERT_RX ? "ASSERT" :
			 chn == WCN_CHN_RING_RX ? "log" : "other",
			 len, show, wd->rxbuf + pos + 4);
		if (type != 0xf && chn == WCN_CHN_LOOPCHECK_RX)
			wd->loopcheck_ack = true;
		pos += 4 + WCN_ALIGN_4(len);
	}
}

/* one rx pass (non-ADMA variant of sdiohal_rx_thread); returns next dtbs */
static int wcn_rx_once(struct wcn_dev *wd)
{
	unsigned int len = wd->rx_dtbs, valid, next;
	int ret;

	ret = wcn_pt_read(wd, wd->rxbuf, len);
	if (ret)
		return ret;
	next = get_unaligned_le32(wd->rxbuf + len - 4);
	valid = get_unaligned_le32(wd->rxbuf + len - 8);
	dev_info(wd->dev, "rx read %u: valid %u, next dtbs %u, head %*ph\n",
		 len, valid, next, 16, wd->rxbuf);
	wcn_rx_parse(wd, min(valid, len));
	wcn_rx_set_dtbs(wd, next);
	return next;
}

static void wcn_loopcheck(struct wcn_dev *wd)
{
	char cmd[64];
	u64 now = local_clock(), boot = wd->boot_ns;
	ktime_t end;
	int i, ret;

	snprintf(cmd, sizeof(cmd), "at+loopcheck=%llu,%llu\r\n",
		 div_u64(now, NSEC_PER_MSEC), div_u64(boot, NSEC_PER_MSEC));
	wcn_rx_set_dtbs(wd, 0);
	if (wcn_tx_at(wd, cmd)) {
		dev_err(wd->dev, "loopcheck tx failed\n");
		return;
	}

	if (!wd->rx_gpio) {
		/* no data-irq gpio in DT: one blind read after 200 ms */
		msleep(200);
		dev_info(wd->dev, "no m2-wakeup-ap gpio: doing one blind rx read\n");
		wcn_rx_once(wd);
		goto out;
	}

	end = ktime_add_ms(ktime_get(), 4000);	/* vendor waits 4 s */
	while (!wd->loopcheck_ack && ktime_before(ktime_get(), end)) {
		wcn_pub_int_poll(wd);
		if (!gpiod_get_value_cansleep(wd->rx_gpio)) {
			usleep_range(2000, 4000);
			continue;
		}
		for (i = 0; i < 16; i++) {	/* drain while CP2 says more */
			ret = wcn_rx_once(wd);
			if (ret <= 0)
				break;
		}
	}
out:
	if (wd->loopcheck_ack)
		dev_info(wd->dev, "loopcheck OK - CP2 is alive\n");
	else
		dev_err(wd->dev, "no loopcheck ack from CP2\n");
}

/* ------------------------------------------------------------------------ */

static void wcn_boot_work(struct work_struct *work)
{
	struct wcn_dev *wd = container_of(work, struct wcn_dev, boot_work);
	const struct firmware *fw = NULL;
	const u8 *img;
	size_t len;
	u32 v;
	int ret;

	dev_info(wd->dev, "step 1: sdio setup (func1 enable, blksz 840)\n");
	ret = wcn_sdio_init(wd);
	if (ret)
		return;

	/* sdiohal_set_cp_pin_status() (UMW2652, sdiohal_main.c:1066) */
	dev_info(wd->dev, "step 2: chip id + CP GPIO1 pull-up off\n");
	ret = wcn_readl(wd, WCN_CHIPID_REG, &wd->chipid);
	if (ret) {
		dev_err(wd->dev, "cannot read chip id (%d): SDIO direct mode dead\n", ret);
		wcn_dump_aon(wd);
		return;
	}
	dev_info(wd->dev, "chipid 0x%08x (%s, vendor log: 0x2355b001 = Marlin3Lite AB)\n",
		 wd->chipid, wcn_chip_tag(wd->chipid) ?: "UNKNOWN");
	if (!wcn_readl(wd, WCN_CP_GPIO1_REG, &v)) {
		wcn_writel(wd, WCN_CP_GPIO1_REG, v & ~WCN_CP_PIN_FUNC_WPU);
		wcn_readl(wd, WCN_CP_GPIO1_REG, &v);
		dev_info(wd->dev, "CP_GPIO1 = 0x%x\n", v);
	}
	if (!wcn_readl(wd, WCN_XPE_EFUSE_ADDR, &v))
		dev_info(wd->dev, "xpe efuse 0x%x (vendor log: 0)\n", v & 6);
	wcn_check_xtal(wd);

	dev_info(wd->dev, "step 2b: PMIC rails + XTAL bound bits (pmic_power=%d)\n", pmic_power);
	wcn_pmic_power_on(wd);
	wcn_dump_aon(wd);

	if (!boot) {
		dev_info(wd->dev, "boot=0: stopping here\n");
		return;
	}

	dev_info(wd->dev, "step 3: request_firmware(%s)\n", fw_name);
	ret = request_firmware(&fw, fw_name, wd->dev);
	if (ret) {
		dev_err(wd->dev, "request_firmware(%s): %d\n", fw_name, ret);
		return;
	}
	ret = wcn_pick_image(wd, fw, &img, &len);
	if (ret)
		goto out_fw;

	dev_info(wd->dev, "step 4: download to CP2 RAM\n");
	ret = wcn_download(wd, img, len);
	if (ret)
		goto out_fw;
	release_firmware(fw);
	fw = NULL;

	dev_info(wd->dev, "step 5: release CP2 (CP_RESET_REG bit0 = 0)\n");
	ret = wcn_start_cp2(wd);
	if (ret)
		return;

	dev_info(wd->dev, "step 6: calibration handshake at SYNC 0x%08x\n", WCN_SYNC_ADDR);
	ret = wcn_write_cali(wd);
	if (ret) {
		wcn_dump_aon(wd);
		return;
	}

	dev_info(wd->dev, "step 7: mem_pd handshake\n");
	wcn_mem_pd_ack(wd);

	dev_info(wd->dev, "step 8: wait for SYNC_ALL_FINISHED\n");
	ret = wcn_wait_ready(wd);
	if (ret) {
		dev_err(wd->dev, "CP2 boot NOT finished\n");
		wcn_dump_aon(wd);
		return;
	}
	dev_info(wd->dev, "CP2 boot finished (SYNC_ALL_FINISHED) %llu ms after release\n",
		 div_u64(local_clock() - wd->boot_ns, NSEC_PER_MSEC));

	if (gnss_pd_close)
		wcn_gnss_pd_close(wd);

	if (loopcheck) {
		dev_info(wd->dev, "step 9: one loopcheck\n");
		wcn_loopcheck(wd);
	}
	wcn_pub_int_poll(wd);
	dev_info(wd->dev, "done\n");
	return;

out_fw:
	release_firmware(fw);
}

/*
 * Before mainline restarts, put the chip back the way the vendor kernel's marlin_shutdown() leaves it
 * (CP2 held in reset, vddwcn/vddwifipa off, XTAL bound bits cleared). Dec 17 test 61: after a mainline
 * run that booted CP2, the next normal (vendor) kernel became unreachable on all paths.
 */
static int wcn_reboot_notify(struct notifier_block *nb, unsigned long action, void *data)
{
	struct wcn_dev *wd = container_of(nb, struct wcn_dev, reboot_nb);
	int ret;

	if (!wd->booted_cp2)
		return NOTIFY_DONE;
	cancel_work_sync(&wd->boot_work);
	ret = wcn_writel(wd, WCN_CP_RESET_REG, 0x1);
	dev_info(wd->dev, "reboot: CP2 back in reset (ret %d)\n", ret);
	if (wd->pmic) {
		regmap_write(wd->pmic, SC2730_PWR_WR_PROT, SC2730_WR_UNLOCK);
		regmap_update_bits(wd->pmic, SC2730_AVDD33_BOUND_WBREQ, 0x04, 0x00);
		regmap_update_bits(wd->pmic, SC2730_VDDWIFIPA_PD, BIT(0), BIT(0));
		regmap_update_bits(wd->pmic, SC2730_AVDD12_BOUND_WBREQ, 0x1000, 0x0);
		regmap_update_bits(wd->pmic, SC2730_VDDWCN_PD, BIT(0), BIT(0));
		dev_info(wd->dev, "reboot: vddwifipa + vddwcn off, bound bits cleared (vendor shutdown state)\n");
	}
	return NOTIFY_DONE;
}

static int wcn_probe(struct sdio_func *func, const struct sdio_device_id *id)
{
	struct wcn_dev *wd;

	dev_info(&func->dev, "probe: func %u vendor 0x%04x device 0x%04x class 0x%02x\n",
		 func->num, func->vendor, func->device, func->class);
	if (func->num != 1)
		return -ENODEV;

	wd = devm_kzalloc(&func->dev, sizeof(*wd), GFP_KERNEL);
	if (!wd)
		return -ENOMEM;
	wd->dev = &func->dev;
	wd->func1 = func;
	wd->buf = devm_kmalloc(wd->dev, WCN_PACKET_SIZE, GFP_KERNEL);
	wd->rxbuf = devm_kmalloc(wd->dev, WCN_RX_RECVBUF_LEN, GFP_KERNEL);
	if (!wd->buf || !wd->rxbuf)
		return -ENOMEM;

	wd->rx_gpio = devm_gpiod_get_optional(wd->dev, "m2-wakeup-ap", GPIOD_IN);
	if (IS_ERR(wd->rx_gpio))
		return PTR_ERR(wd->rx_gpio);
	wd->pub_gpio = devm_gpiod_get_optional(wd->dev, "m2-to-ap-irq", GPIOD_IN);
	if (IS_ERR(wd->pub_gpio))
		return PTR_ERR(wd->pub_gpio);
	dev_info(wd->dev, "rx gpio %s, pub-int gpio %s\n",
		 wd->rx_gpio ? "yes" : "no (blind rx)",
		 wd->pub_gpio ? "yes" : "no (poll STS0)");

	sdio_set_drvdata(func, wd);
	wd->reboot_nb.notifier_call = wcn_reboot_notify;
	devm_register_reboot_notifier(wd->dev, &wd->reboot_nb);
	INIT_WORK(&wd->boot_work, wcn_boot_work);
	schedule_work(&wd->boot_work);
	return 0;
}

static void wcn_remove(struct sdio_func *func)
{
	struct wcn_dev *wd = sdio_get_drvdata(func);

	cancel_work_sync(&wd->boot_work);
	wcn_sdio_exit(wd);
}

/* vendor sdiohal_ids = { SDIO_DEVICE(0, 0) } (sdiohal_main.c:1246) */
static const struct sdio_device_id wcn_ids[] = {
	{ SDIO_DEVICE(0x0000, 0x0000) },
	{ }
};
MODULE_DEVICE_TABLE(sdio, wcn_ids);

static struct sdio_driver wcn_driver = {
	.name = "unisoc-wcn",
	.id_table = wcn_ids,
	.probe = wcn_probe,
	.remove = wcn_remove,
};
module_sdio_driver(wcn_driver);

MODULE_DESCRIPTION("Unisoc WCN marlin3 minimal SDIO CP2 boot (Galaxy Tab A8)");
MODULE_LICENSE("GPL");
