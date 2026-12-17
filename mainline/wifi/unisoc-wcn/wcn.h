/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Minimal Unisoc WCN (marlin3 / UMW2652 "Marlin3Lite") SDIO bring-up for
 * the Samsung Galaxy Tab A8 (UMS512) on mainline Linux.
 *
 * Constants are copied from the Samsung 4.14 vendor tree
 * (drivers/misc/sprdwcn, CONFIG_SC23XX=y CONFIG_UMW2652=y CONFIG_SDIOHAL=y):
 *   include/sc2355_glb.h, include/umw2652_glb.h, sdio/sdiohal.h,
 *   sleep/sdio_int.h, platform/wcn_boot.h, platform/wcn_ca_trusty.h,
 *   include/misc/wcn_bus.h.
 */
#ifndef __UNISOC_WCN_H__
#define __UNISOC_WCN_H__

#include <linux/bits.h>
#include <linux/types.h>

/* ---- SDIO "hal" registers (sdio/sdiohal.h) ------------------------------ */
#define WCN_DT_MODE_ADDR	0x0f	/* func1: direct (memory) window */
#define WCN_PK_MODE_ADDR	0x20	/* func1: packet (channel) FIFO */
#define WCN_CCCR_ABORT		0x06
#define WCN_VAL_ABORT_TRANS	0x01
#define WCN_FBR_SYSADDR0	0x15c	/* func0: 32-bit CP system address */
#define WCN_FBR_STBBA0		0x1bc
#define WCN_FBR_DEINT_EN	0x1ca
#define WCN_VAL_DEINT_ENABLE	0x3
#define WCN_BLK_SIZE		840	/* SDIOHAL_BLK_SIZE */
#define WCN_MAX_PAC_SIZE	(WCN_BLK_SIZE * 2)
#define WCN_RX_RECVBUF_LEN	(100 * (2 << 10)) /* MAX_CHAIN_NODE_NUM * MAX_MBUF_SIZE */
#define WCN_ALIGN_BLK(a)	(((a) % WCN_BLK_SIZE) ? \
				 ((a) + WCN_BLK_SIZE - ((a) % WCN_BLK_SIZE)) : (a))
#define WCN_ALIGN_4(a)		(((a) + 3) & ~3)
#define WCN_CP_GPIO1_REG	0x40840014
#define WCN_CP_PIN_FUNC_WPU	BIT(8)
/* AON debug registers used by sdiohal_dump_aon_reg() */
#define WCN_CP_PMU_STATUS	0x140
#define WCN_CP_BUS_HREADY	0x144

/* ---- CP2 memory map / boot (sc2355_glb.h + umw2652_glb.h) --------------- */
#define WCN_CP_START_ADDR	0x40500000
#define WCN_CP_RESET_REG	0x40088288
#define WCN_PACKET_SIZE		(32 * 1024)
#define WCN_FIRMWARE_MAX_SIZE	0xe7400		/* UMW2652 override */
#define WCN_CHIPID_REG		0x4083c208
#define WCN_CHIPID_AA		0x2355B000
#define WCN_CHIPID_AB		0x2355B001
#define WCN_CHIPID_AC		0x2355B002
#define WCN_CHIPID_AD		0x2355B003
#define WCN_SYNC_ADDR		0x405E73B0	/* UMW2652 override */
#define WCN_SYNC_CALI_WAITING	0xF0F0F0F1
#define WCN_SYNC_CALI_WRITE_DONE 0xF0F0F0F2
#define WCN_SYNC_ALL_FINISHED	0xF0F0F0FF
#define WCN_XPE_EFUSE_ADDR	0x40859060
#define WCN_SPI_BASE_ADDR	0x408a0000
#define WCN_SPI_BIT31		BIT(31)
#define WCN_AD_DCXO_BONDING_OPT	0x5030
#define WCN_BOUND_XO_MODE	BIT(15)
#define WCN_AON_APB_BASE	0x4083C000
#define WCN_PD_GNSS_SS_AON_CFG4	(WCN_AON_APB_BASE + 0x00c8)
#define WCN_PD_AUTO_EN		BIT(12)
#define WCN_FORCE_DEEP_SLEEP	BIT(3)
#define WCN_CHIP_DEEP_SLP_EN	BIT(1)
#define WCN_CGM_GNSS_FAKE_CFG	(0x40844200 + 0x0104)
#define WCN_CGM_GNSS_FAKE_SEL	0x3

/* ---- AON byte registers for the "pub int" mailbox (sc2355_glb.h) -------- */
#define WCN_REG_CP_SLP_CTL	0x1a2
#define WCN_REG_AP_INT_CP0	0x1b0
#define WCN_REG_PUB_INT_EN0	0x1c0
#define WCN_REG_PUB_INT_CLR0	0x1d0
#define WCN_REG_PUB_INT_STS0	0x1f0
#define WCN_REG_BTWF_SLP_STS	0x148
/* PUB_INT bits (CP2 -> AP), sleep/sdio_int.h enum PUB_INT_BIT */
#define WCN_PUB_MEM_SAVE_BIN	BIT(0)
#define WCN_PUB_WAKEUP_ACK	BIT(1)
#define WCN_PUB_REQ_SLP		BIT(2)
#define WCN_PUB_WIFI_OPEN	BIT(3)
#define WCN_PUB_BT_OPEN		BIT(4)
#define WCN_PUB_WIFI_CLOSE	BIT(5)
#define WCN_PUB_BT_CLOSE	BIT(6)
#define WCN_PUB_GNSS_CALI_DONE	BIT(7)
/* AP_INT_CP0 bits (AP -> CP2), enum AP_INT_CP_BIT */
#define WCN_APINT_ALLOW_CP_SLP	BIT(0)
#define WCN_APINT_WIFI_BIN_DL	BIT(1)
#define WCN_APINT_BT_BIN_DL	BIT(2)
#define WCN_APINT_SAVE_CP_MEM	BIT(3)

/*
 * ---- SC2730 PMIC (ADI regmap of the mainline "sprd,sc2730" spi device) --
 * Samsung drivers/regulator/sc2730-regulator.c (base 0x1800; PD bit set = off)
 * and the live DT sprd-marlin3 node: avdd12 = vddwcn, avdd33 = vddwifipa,
 * rfcustom = vddkpled, dcxo18 = vddsim2; bound regs = <addr mask unbound bound>.
 */
#define SC2730_PWR_WR_PROT	0x1bd0
#define SC2730_WR_UNLOCK	0x6e7f
#define SC2730_VDDWCN_PD	0x191c		/* bit0 */
#define SC2730_VDDWCN_VOL	0x1920		/* [5:0], 900 mV + 15 mV * n */
#define SC2730_VDDWCN_1V2	20
#define SC2730_VDDSIM2_PD	0x1994		/* bit0 */
#define SC2730_VDDSIM2_VOL	0x1998
#define SC2730_VDDWIFIPA_PD	0x19d0		/* bit0 */
#define SC2730_VDDWIFIPA_VOL	0x19d4		/* [7:0], 1200 mV + 10 mV * n */
#define SC2730_VDDWIFIPA_3V3	210
#define SC2730_VDDKPLED		0x1b8c		/* PD bit15, VOL [14:7] (same reg) */
#define SC2730_VDDKPLED_PD	BIT(15)
#define SC2730_VDDKPLED_VOL	GENMASK(14, 7)
#define SC2730_VDDKPLED_2V8	160
#define SC2730_AVDD12_PARENT_BOUND_CHIP	0x1a4c	/* mask 0x01: 0 = unbound */
#define SC2730_AVDD12_BOUND_WBREQ	0x1ac8	/* mask 0x1000: set = bound */
#define SC2730_AVDD33_BOUND_WBREQ	0x1acc	/* mask 0x04: set = bound */

/* ---- firmware image headers --------------------------------------------- */
#define WCN_SEC_IMAGE_MAGIC	0x42544844	/* "BTHD" */
struct wcn_sys_img_header {			/* platform/wcn_ca_trusty.h */
	__le32 magic_num;
	__le32 version;
	u8 payload_hash[32];
	__le64 img_addr;
	__le32 img_size;
	__le32 is_packed;
	__le32 firmware_size;
	__le32 img_real_size;
	__le32 img_signed_size;
	u8 reserved[444];
} __packed;					/* 512 bytes */

struct wcn_img_head {				/* "WCNM" multi-chip pack */
	char magic[4];
	__le32 version;
	__le32 img_count;
} __packed;

struct wcn_img_info {
	char tag[4];				/* "MLAA" / "MLAB" / "MLAC" */
	__le32 offset;
	__le32 size;
} __packed;

/* CP2 <-> AP boot handshake block at WCN_SYNC_ADDR (platform/wcn_boot.h) */
struct wcn_sync_info {
	__le32 init_status;
	__le32 mem_pd_bt_start_addr;
	__le32 mem_pd_bt_end_addr;
	__le32 mem_pd_wifi_start_addr;
	__le32 mem_pd_wifi_end_addr;
	__le32 prj_type;
	__le16 tsx_dac_data;
	__le16 rsved;
} __packed;

/*
 * 32-bit packet header in front of every packet-mode payload
 * (include/misc/wcn_bus.h struct bus_puh_t, LSB-first bitfields):
 * pad:6 check_sum:1 len:16 eof:1 subtype:4 type:4
 */
#define WCN_PUH_CSUM		BIT(6)
#define WCN_PUH_LEN		GENMASK(22, 7)
#define WCN_PUH_EOF		BIT(23)
#define WCN_PUH_SUBTYPE		GENMASK(27, 24)
#define WCN_PUH_TYPE		GENMASK(31, 28)

/* channels (platform/wcn_txrx.h, non-SIPC) */
#define WCN_CHN_TX_NUM		12
#define WCN_CHN_AT_TX		0
#define WCN_CHN_LOOPCHECK_RX	12
#define WCN_CHN_AT_RX		13
#define WCN_CHN_ASSERT_RX	14
#define WCN_CHN_RING_RX		15

struct sdio_func;
struct gpio_desc;
struct regmap;

struct wcn_dev {
	struct device *dev;
	struct sdio_func *func1;	/* the real function 1 */
	struct sdio_func *func0;	/* fake handle (num 0) for CMD52 on F0 */
	struct gpio_desc *rx_gpio;	/* optional: m2-wakeup-ap (data irq) */
	struct gpio_desc *pub_gpio;	/* optional: m2-to-ap-irq (pub int) */
	struct regmap *pmic;		/* sc2730 ADI regmap, may be NULL */
	u8 *buf;			/* WCN_PACKET_SIZE DMA-able bounce */
	u8 *rxbuf;			/* WCN_RX_RECVBUF_LEN */
	unsigned int rx_dtbs;		/* next rx read length */
	u32 chipid;
	u64 boot_ns;
	bool loopcheck_ack;
	struct work_struct boot_work;
	struct notifier_block reboot_nb;
	bool booted_cp2;
};

/* wcn_sdio.c: transport */
int wcn_aon_readb(struct wcn_dev *wd, unsigned int addr, u8 *val);
int wcn_aon_writeb(struct wcn_dev *wd, unsigned int addr, u8 val);
int wcn_readl(struct wcn_dev *wd, u32 sysaddr, u32 *val);
int wcn_writel(struct wcn_dev *wd, u32 sysaddr, u32 val);
int wcn_dt_write(struct wcn_dev *wd, u32 sysaddr, const void *buf, unsigned int len);
int wcn_dt_read(struct wcn_dev *wd, u32 sysaddr, void *buf, unsigned int len);
int wcn_pt_write(struct wcn_dev *wd, void *buf, unsigned int len);
int wcn_pt_read(struct wcn_dev *wd, void *buf, unsigned int len);
void wcn_dump_aon(struct wcn_dev *wd);
int wcn_sdio_init(struct wcn_dev *wd);
void wcn_sdio_exit(struct wcn_dev *wd);

#endif /* __UNISOC_WCN_H__ */
