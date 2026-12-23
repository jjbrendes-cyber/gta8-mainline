// SPDX-License-Identifier: GPL-2.0
/*
 * Galaxy Tab A8 (Unisoc UMS512 / sharkl5pro) MUSB glue - first mainline USB driver, gadget only.
 * Written for the gta8-port project from what Samsung's 4.14 kernel does
 * (drivers/usb/phy/phy-sprd-sharkl5.c sprd_hsphy_init, drivers/usb/musb/musb_sprd.c,
 * drivers/regulator/sc2730-regulator.c), but standalone:
 *  - vddusb33 (PMIC sc2730 LDO) switched on by writing the PMIC through the ADI bus directly
 *  - PHY clocks/power/vbus-valid set in aon_apb (0x327d0000) and anlg_phy_g2 (0x323b0000)
 *  - PIO only (Unisoc's own USB DMA engine is not supported)
 *  - VBUS is forced "valid" (no cable detection yet)
 *  - host mode (only in CONFIG_USB_MUSB_DUAL_ROLE builds, bootarg gta8_musb.mode=host): PHY host bits,
 *    SESSION + OTG_EXT_CSR HOST_FORCE_EN, VBUS from the charger's OTG boost, host IN via Unisoc DMA
 *    (charger/USB-HOST-STATUS.md)
 */
#include <linux/delay.h>
#include <linux/string.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/usb/usb_phy_generic.h>
#include <linux/workqueue.h>

#include "musb_core.h"
#include "musb_gadget.h"

/* USB host mode (ml-build.sh USBHOST=1 = CONFIG_USB_MUSB_DUAL_ROLE): bootarg gta8_musb.mode=host.
 * Default stays gadget. Without DUAL_ROLE none of the host code below is compiled. */
#if IS_ENABLED(CONFIG_USB_MUSB_DUAL_ROLE)
#define GTA8_HOST 1
#include <linux/mutex.h>
#include <linux/reboot.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/spi/spi.h>
#include <linux/usb/hcd.h>
#include <linux/vmalloc.h>
#include "musb_host.h"

static char *gta8_mode = "gadget";
/* writable: "usb-mode hub|laptop" sets it, then unbinds + binds the driver (Dec 22) */
module_param_named(mode, gta8_mode, charp, 0644);
MODULE_PARM_DESC(mode, "gadget (default) or host; read when the driver binds");
static unsigned int gta8_vbus_wait = 420;
static bool gta8_restart_session = true;
module_param_named(restart_session, gta8_restart_session, bool, 0444);
/* typec/NOTES.md: vendor A/B switch = runtime suspend/resume of the glue (PHY vbus-valid off + IDDIG=1, then PHY init
 * + reset, IDDIG=0, 150 ms, SESSION + HOST_FORCE_EN). 0 = old restart_session, 1 = vbus-valid toggle only,
 * 2 = vendor-exact incl. PHY/UTMI soft reset (default). Only used in host mode, after the OTG boost is on. */
static unsigned int gta8_role_cycle = 2;
module_param_named(role_cycle, gta8_role_cycle, uint, 0444);
static unsigned int gta8_role_retries = 3;	/* re-run the cycle every 15 s while devctl still says B-device */
module_param_named(role_retries, gta8_role_retries, uint, 0444);
/* sc2730 Type-C block (PMIC 0x380): log its state (read-only) in host mode; typec_mode=src|snk|drp writes ONLY
 * the MODE[1:0] field of PMIC 0x384 (restored at reboot). Default: no write. */
static bool gta8_typec = true;
module_param_named(typec, gta8_typec, bool, 0444);
static char *gta8_typec_mode = "";
/* automatic hub/laptop switching (Dec 22): DRP in both modes from the first tick on, so the block reports what is
 * plugged in; /etc/distro/usb-auto.sh reads typec_state and calls usb-mode. 0 = DRP in hub mode only. */
static bool gta8_tc_auto = true;
module_param_named(typec_auto, gta8_tc_auto, bool, 0444);
module_param_named(typec_mode, gta8_typec_mode, charp, 0444);
module_param_named(vbus_wait, gta8_vbus_wait, uint, 0444);
MODULE_PARM_DESC(vbus_wait, "host: seconds to keep retrying the OTG boost while an external 5 V source is plugged in");
static bool gta8_host;
static bool gta8_was_host;	/* the PHY still has the host settings */
#else
#define GTA8_HOST 0
#endif

/* Unisoc's own USB DMA block inside the controller (not used: PIO only). The old kernel can leave
 * its channel interrupts enabled/pending, which holds the shared IRQ line high. */
#define SPRD_DMA_INTR_MASK_STATUS	0x100c
#define SPRD_DMA_CHN_INTR(n)		(0x1c08 + ((n) - 1) * 0x20)
#define SPRD_DMA_CHN_CFG(n)		(0x1c04 + ((n) - 1) * 0x20)
#define SPRD_DMA_CHANNELS		30
#define SPRD_CHN_INT_EN_ALL		(BIT(2) | BIT(3) | BIT(4) | BIT(5))
#define SPRD_CHN_INT_CLR_ALL		(BIT(24) | BIT(25) | BIT(26) | BIT(27) | BIT(28))
#define SPRD_CHN_EN			BIT(0)

static struct musb *gta8_dbg_musb;
static bool gta8_shut;	/* set by .shutdown (kexec): no new RX DMA after that */
static unsigned long gta8_cnt_usb, gta8_cnt_tx, gta8_cnt_rx, gta8_cnt_none;

static void gta8_dbg_fn(struct work_struct *w)
{
	struct musb *m = gta8_dbg_musb;
	void __iomem *r;
	int ep;

	if (!m)
		return;
	r = m->mregs;
	pr_info("gta8-usb: dbg isr usb %lu tx %lu rx %lu none %lu; intrtxe 0x%04x intrrxe 0x%04x intrusbe 0x%02x power 0x%02x devctl 0x%02x faddr 0x%02x\n",
		gta8_cnt_usb, gta8_cnt_tx, gta8_cnt_rx, gta8_cnt_none,
		musb_readw(r, MUSB_INTRTXE), musb_readw(r, MUSB_INTRRXE), musb_readb(r, MUSB_INTRUSBE),
		musb_readb(r, MUSB_POWER), musb_readb(r, MUSB_DEVCTL), musb_readb(r, MUSB_FADDR));
	for (ep = 0; ep < 6; ep++) {
		void __iomem *e = r + 0x100 + 0x10 * ep;

		musb_writeb(r, MUSB_INDEX, ep);
		pr_info("gta8-usb: dbg ep%d txmaxp 0x%04x txcsr 0x%04x rxmaxp 0x%04x rxcsr 0x%04x rxcount %u | idx txfifo 0x%04x/%02x rxfifo 0x%04x/%02x\n",
			ep, readw(e + 0x0), readw(e + 0x2), readw(e + 0x4), readw(e + 0x6), readw(e + 0x8),
			musb_readw(r, MUSB_TXFIFOADD), musb_readb(r, MUSB_TXFIFOSZ),
			musb_readw(r, MUSB_RXFIFOADD), musb_readb(r, MUSB_RXFIFOSZ));
	}
	pr_info("gta8-usb: dbg sprd dma status 0x%08x\n", readl(r + SPRD_DMA_INTR_MASK_STATUS));
}
static DECLARE_DELAYED_WORK(gta8_dbg_work, gta8_dbg_fn);
static DECLARE_DELAYED_WORK(gta8_dbg_work2, gta8_dbg_fn);

/* test 95: log the controller role (devctl/power/otg_ext_csr) + PHY id/vbus regs every 1 s, only when they change,
 * to catch what flipped the controller to host in test 90 (devctl 0x99 = B-device in tests 91-94) */
static void __iomem *gta8_dbg_aon, *gta8_dbg_g2;
static unsigned int gta8_role_ticks;
static bool gta8_kick;	/* back from hub mode: the controller must see VBUS drop and return before it starts a session */
static unsigned int gta8_kick_tries;
static void gta8_vbus_kick(void);
static u32 gta8_role_last[6];
static void gta8_role_fn(struct work_struct *w);
static DECLARE_DELAYED_WORK(gta8_role_work, gta8_role_fn);
#if GTA8_HOST
static void gta8_host_tick(u8 devctl);
#endif
static void gta8_role_fn(struct work_struct *w)
{
	struct musb *m = gta8_dbg_musb;
	u32 v[6];

	if (m && gta8_dbg_aon && gta8_dbg_g2) {
		void __iomem *r = m->mregs;

		v[0] = musb_readb(r, MUSB_DEVCTL) | musb_readb(r, MUSB_POWER) << 8 | musb_readb(r, 0x34b) << 16;
		v[1] = readl(gta8_dbg_aon + 0x208);
		v[2] = readl(gta8_dbg_g2 + 0x58);
		v[3] = readl(gta8_dbg_g2 + 0x60);
		v[4] = readl(gta8_dbg_g2 + 0x74);
		v[5] = musb_readb(r, MUSB_INTRUSBE);
		if (memcmp(v, gta8_role_last, sizeof(v))) {
			pr_info("gta8-usb: role t=%us devctl 0x%02x power 0x%02x otgext 0x%02x | aon208 0x%08x g2_58 0x%08x g2_60 0x%08x g2_74 0x%08x intrusbe 0x%02x\n",
				gta8_role_ticks, v[0] & 0xff, (v[0] >> 8) & 0xff, v[0] >> 16, v[1], v[2], v[3], v[4], v[5]);
			memcpy(gta8_role_last, v, sizeof(v));
		}
		if (gta8_kick && m->softconnect) {
			if ((v[0] & MUSB_DEVCTL_SESSION) || gta8_kick_tries++ >= 5)
				gta8_kick = false;
			else
				gta8_vbus_kick();
		}
#if GTA8_HOST
		gta8_host_tick(v[0] & 0xff);
#endif
	}
	if (++gta8_role_ticks < 600)
		schedule_delayed_work(&gta8_role_work, HZ);
}

static void gta8_dma_quiet(void __iomem *m)
{
	int i;

	for (i = 1; i <= SPRD_DMA_CHANNELS; i++) {
		u32 v = readl(m + SPRD_DMA_CHN_INTR(i));

		writel((v & ~SPRD_CHN_INT_EN_ALL) | SPRD_CHN_INT_CLR_ALL, m + SPRD_DMA_CHN_INTR(i));
		writel(readl(m + SPRD_DMA_CHN_CFG(i)) & ~SPRD_CHN_EN, m + SPRD_DMA_CHN_CFG(i));
	}
}

/* aon_apb */
#define AON_APB_BASE		0x327d0000
#define AON_APB_EB1		0x0004
#define  AON_OTG_UTMI_EB	0x0100
#define AON_APB_RST1		0x000c
#define  AON_OTG_UTMI_SOFT_RST	0x0100
#define  AON_OTG_PHY_SOFT_RST	0x8000000
#define AON_OTG_PHY_TEST	0x0204
#define  AON_OTG_VBUS_VALID_PHYREG 0x1000000
#define AON_OTG_PHY_CTRL	0x0208
#define  AON_UTMI_WIDTH_SEL	0x40000000
#define AON_CGM_REG1		0x0440
#define  AON_CGM_OTG_REF_EN	0x1000
#define  AON_CGM_DPHY_REF_EN	0x0400
/* anlg_phy_g2 */
#define ANA_G2_BASE		0x323b0000
#define G2_BATTER_PLL		0x0008
#define  G2_PS_PD_L		0x10
#define  G2_PS_PD_S		0x20
#define G2_TRIMMING		0x000c
#define  G2_TUNEHSAMP		0x18000000
#define  G2_TFREGRES		0x7e00000
#define  G2_EYE_CC		0x00000f00
#define G2_UTMI_CTL1		0x0058
#define  G2_VBUSVLDEXT		0x10000
#define  G2_DATABUS16_8		0x10000000
#define G2_ISO_SW		0x0070
#define  G2_ISO_SW_EN		0x1
#define G2_TFREGRES_VALUE	0x6b49cc0	/* sprd,tfregres-tune-value from the stock DT */
/* host role (phy-sprd-sharkl5.c sprd_hostphy_set; charger/USB-HOST.md section 3) */
#define  AON_USB2_PHY_IDDIG	0x8		/* aon 0x208 bit 3: 0 = A-device (host) */
#define G2_UTMI_CTL2		0x0060
#define  G2_DMDP_PULLDOWN	0x18		/* DMPULLDOWN | DPPULLDOWN */
#define G2_REG_SEL_CFG_0	0x0074
#define  G2_DBG_SEL_DMDP_PULLDOWN 0x6		/* pulldowns under software control */
#define  G2_UTMI_RESERVED	0xffff		/* UTMI_CTL1 [15:0], vendor writes 0x200 for host */
/* Unisoc-only OTG register in the musb block (vendor musb_regs.h) */
#define MUSB_OTG_EXT_CSR	0x34b
#define  MUSB_HOST_FORCE_EN	0x01
#define  MUSB_TX_CMPL_MODE	0x40
/* ADI (PMIC bus) */
#define ADI_BASE		0x32100000
#define ADI_ARM_FIFO_STS	0x30
#define  ADI_FIFO_FULL		BIT(11)
#define  ADI_FIFO_EMPTY		BIT(10)
#define ADI_SLAVE_OFFSET	0x20000
/* sc2730 regulators */
#define SC2730_PWR_WR_PROT	0x1bd0
#define SC2730_UNLOCK		0x6e7f
#define SC2730_VDDUSB33_PD	0x19e8
#define SC2730_VDDUSB33_VOL	0x19ec
#define VDDUSB33_3V3		210	/* (3300000 - 1200000) / 10000 */

struct gta8_musb {
	struct platform_device *musb;
	struct platform_device *nop;
	void __iomem *aon, *g2, *adi;
#if GTA8_HOST
	struct regulator *vbus;
	struct delayed_work vbus_work;
	struct delayed_work vbus_watch;
	int watch_hit, watch_miss, pd_seen;
	unsigned int vbus_tries;
	bool vbus_on;
#endif
};

static void rmw(void __iomem *base, u32 off, u32 mask, u32 val)
{
	u32 v = readl(base + off);

	writel((v & ~mask) | (val & mask), base + off);
}

static int adi_write(void __iomem *adi, u32 reg, u32 val)
{
	int t = 1000;

	while (!(readl(adi + ADI_ARM_FIFO_STS) & ADI_FIFO_EMPTY) && --t)
		cpu_relax();
	t = 1000;
	while ((readl(adi + ADI_ARM_FIFO_STS) & ADI_FIFO_FULL) && --t)
		cpu_relax();
	if (!t)
		return -EBUSY;
	writel(val, adi + ADI_SLAVE_OFFSET + reg);
	return 0;
}

static void gta8_vbus_kick(void)
{
	rmw(gta8_dbg_aon, AON_OTG_PHY_TEST, AON_OTG_VBUS_VALID_PHYREG, 0);
	rmw(gta8_dbg_g2, G2_UTMI_CTL1, G2_VBUSVLDEXT, 0);
	msleep(1000);
	rmw(gta8_dbg_aon, AON_OTG_PHY_TEST, AON_OTG_VBUS_VALID_PHYREG, AON_OTG_VBUS_VALID_PHYREG);
	rmw(gta8_dbg_g2, G2_UTMI_CTL1, G2_VBUSVLDEXT, G2_VBUSVLDEXT);
	pr_info("gta8-usb: vbus-valid dropped + raised for a new session\n");
}

static int gta8_usb_power_on(struct device *dev, struct gta8_musb *g)
{
	int ret = 0;

	/* vddusb33 on, 3.3 V */
	ret |= adi_write(g->adi, SC2730_PWR_WR_PROT, SC2730_UNLOCK);
	ret |= adi_write(g->adi, SC2730_VDDUSB33_VOL, VDDUSB33_3V3);
	ret |= adi_write(g->adi, SC2730_VDDUSB33_PD, 0);
	if (ret)
		dev_warn(dev, "gta8-usb: PMIC write timed out (%d)\n", ret);
	usleep_range(2000, 3000);

	/* clocks */
	rmw(g->aon, AON_APB_EB1, AON_OTG_UTMI_EB, AON_OTG_UTMI_EB);
	rmw(g->aon, AON_CGM_REG1, AON_CGM_OTG_REF_EN | AON_CGM_DPHY_REF_EN,
	    AON_CGM_OTG_REF_EN | AON_CGM_DPHY_REF_EN);
	/* isolation off, PHY power on */
	rmw(g->g2, G2_ISO_SW, G2_ISO_SW_EN, 0);
	rmw(g->g2, G2_BATTER_PLL, G2_PS_PD_L | G2_PS_PD_S, 0);
	/* vbus valid (forced) */
	rmw(g->aon, AON_OTG_PHY_TEST, AON_OTG_VBUS_VALID_PHYREG, AON_OTG_VBUS_VALID_PHYREG);
	rmw(g->g2, G2_UTMI_CTL1, G2_VBUSVLDEXT, G2_VBUSVLDEXT);
	/* 16-bit UTMI */
	rmw(g->aon, AON_OTG_PHY_CTRL, AON_UTMI_WIDTH_SEL, AON_UTMI_WIDTH_SEL);
	rmw(g->g2, G2_UTMI_CTL1, G2_DATABUS16_8, G2_DATABUS16_8);
	/* tuning, as the stock kernel does */
	rmw(g->g2, G2_TRIMMING, G2_TUNEHSAMP, 0);
	rmw(g->g2, G2_TRIMMING, G2_TFREGRES | G2_EYE_CC, G2_TFREGRES_VALUE);
	/* reset PHY + UTMI */
	rmw(g->aon, AON_APB_RST1, AON_OTG_PHY_SOFT_RST | AON_OTG_UTMI_SOFT_RST,
	    AON_OTG_PHY_SOFT_RST | AON_OTG_UTMI_SOFT_RST);
	usleep_range(20000, 30000);
	rmw(g->aon, AON_APB_RST1, AON_OTG_PHY_SOFT_RST | AON_OTG_UTMI_SOFT_RST, 0);
	usleep_range(2000, 3000);
#if GTA8_HOST
	if (!gta8_host && gta8_was_host) {
		/* sprd_hostphy_set(0), same writes as in gta8_role_cycle_run */
		rmw(g->aon, AON_OTG_PHY_CTRL, AON_USB2_PHY_IDDIG, AON_USB2_PHY_IDDIG);
		rmw(g->g2, G2_UTMI_CTL2, G2_DMDP_PULLDOWN, 0);
		rmw(g->g2, G2_UTMI_CTL1, G2_UTMI_RESERVED, 0);
		dev_info(dev, "gta8-usb: phy back to device mode\n");
	}
	gta8_was_host = gta8_host;
	{
		static bool bound_before;	/* every bind but the first can be left without a session */

		gta8_kick = bound_before && !gta8_host;
		gta8_kick_tries = 0;
		bound_before = true;
	}
	if (gta8_host) {
		/* Samsung phy-sprd-sharkl5.c sprd_hostphy_set(on): A-device + 15k host pulldowns */
		rmw(g->aon, AON_OTG_PHY_CTRL, AON_USB2_PHY_IDDIG, 0);
		rmw(g->g2, G2_REG_SEL_CFG_0, G2_DBG_SEL_DMDP_PULLDOWN, G2_DBG_SEL_DMDP_PULLDOWN);
		rmw(g->g2, G2_UTMI_CTL2, G2_DMDP_PULLDOWN, G2_DMDP_PULLDOWN);
		rmw(g->g2, G2_UTMI_CTL1, G2_UTMI_RESERVED, 0x200);
		dev_info(dev, "gta8-usb: host phy: phyctrl 0x%x selcfg0 0x%x ctl2 0x%x ctl1 0x%x\n",
			 readl(g->aon + AON_OTG_PHY_CTRL), readl(g->g2 + G2_REG_SEL_CFG_0),
			 readl(g->g2 + G2_UTMI_CTL2), readl(g->g2 + G2_UTMI_CTL1));
	}
#endif

	dev_info(dev, "gta8-usb: powered: eb1 0x%x cgm1 0x%x phytest 0x%x pll 0x%x utmi 0x%x iso 0x%x\n",
		 readl(g->aon + AON_APB_EB1), readl(g->aon + AON_CGM_REG1),
		 readl(g->aon + AON_OTG_PHY_TEST), readl(g->g2 + G2_BATTER_PLL),
		 readl(g->g2 + G2_UTMI_CTL1), readl(g->g2 + G2_ISO_SW));
	return 0;
}

static const struct musb_fifo_cfg gta8_fifo_cfg[] = {
	{ .hw_ep_num = 1, .style = FIFO_TX, .maxpacket = 512, },
	{ .hw_ep_num = 1, .style = FIFO_RX, .maxpacket = 512, },
	{ .hw_ep_num = 2, .style = FIFO_TX, .maxpacket = 512, },
	{ .hw_ep_num = 2, .style = FIFO_RX, .maxpacket = 512, },
	{ .hw_ep_num = 3, .style = FIFO_TX, .maxpacket = 512, },
	{ .hw_ep_num = 3, .style = FIFO_RX, .maxpacket = 512, },
	{ .hw_ep_num = 4, .style = FIFO_TX, .maxpacket = 512, },
	{ .hw_ep_num = 4, .style = FIFO_RX, .maxpacket = 512, },
	{ .hw_ep_num = 5, .style = FIFO_TX, .maxpacket = 64, },
	{ .hw_ep_num = 5, .style = FIFO_RX, .maxpacket = 64, },
};

static struct musb_hdrc_config gta8_musb_config = {
	.multipoint	= 1,
	.num_eps	= 16,
	.ram_bits	= 13,
	.fifo_cfg	= gta8_fifo_cfg,
	.fifo_cfg_size	= ARRAY_SIZE(gta8_fifo_cfg),
};

#if GTA8_HOST
/* host: every hw ep both ways (interrupt IN pipes each need their own RX ep: hub + keyboard dongle
 * interfaces), single-buffered (one Unisoc DMA node per transfer). 12 KB of the 32 KB FIFO RAM. */
#define GTA8_H_EP(n, sz) { .hw_ep_num = n, .style = FIFO_TX, .maxpacket = sz, }, \
			  { .hw_ep_num = n, .style = FIFO_RX, .maxpacket = sz, }
static const struct musb_fifo_cfg gta8_host_fifo_cfg[] = {
	GTA8_H_EP(1, 512), GTA8_H_EP(2, 512), GTA8_H_EP(3, 512), GTA8_H_EP(4, 512),
	GTA8_H_EP(5, 512), GTA8_H_EP(6, 512), GTA8_H_EP(7, 512), GTA8_H_EP(8, 512),
	GTA8_H_EP(9, 64), GTA8_H_EP(10, 64), GTA8_H_EP(11, 64), GTA8_H_EP(12, 64),
	GTA8_H_EP(13, 64), GTA8_H_EP(14, 64), GTA8_H_EP(15, 64),
};

static struct musb_hdrc_config gta8_musb_host_config = {
	.multipoint	= 1,
	.num_eps	= 16,
	.ram_bits	= 13,
	.fifo_cfg	= gta8_host_fifo_cfg,
	.fifo_cfg_size	= ARRAY_SIZE(gta8_host_fifo_cfg),
};
#endif


/* ---- Unisoc USB DMA, receive side only (recipe from Samsung's sprd_musbhsdma.c, non-LINKFIFO) ----
 * channel n (1..30) at 0x1c00 + (n-1)*0x20: +0 PAUSE(bit15 CLR) +4 CFG(bit0 EN) +8 INTR +0x10 LEN(31:16 remaining)
 * +0x14 LLIST_PTR +0x18 ADDR_H(list addr 35:32 in 7:4). RX endpoint E = channel E+15.
 * node (16 bytes): addr | frag_len 32, blk_len<<16 | list_end bit0, ioc bit2, data addr 35:32 in 11:8 | 0 */
#define SPRD_CH(n)		(0x1c00 + ((n) - 1) * 0x20)
#define SPRD_FRAG_WAIT		0x1004
#define CH_INTR_LLIST_EN	BIT(2)
#define CH_INTR_USBRX_EN	BIT(4)
#define CH_INTR_CLEAR_EN	BIT(5)
#define CH_ST_LLIST		BIT(18)
#define CH_ST_START		BIT(19)
#define CH_ST_CLEAR		BIT(21)
#define CH_CLR_TX		(BIT(24) | BIT(25) | BIT(26) | BIT(27))
#define CH_CLR_ALL		(BIT(24) | BIT(25) | BIT(26) | BIT(27) | BIT(28))

struct gta8_rx {
	struct musb_ep *mep;
	struct musb_request *req;
	dma_addr_t buf;
	u32 len;
};
static struct gta8_rx gta8_rx[16];
static u32 *gta8_nodes;
static dma_addr_t gta8_nodes_dma;
static u16 gta8_rx_dma_eps;
static unsigned long gta8_rx_done_cnt;

static int gta8_rx_start(struct musb *musb, struct musb_ep *mep, struct musb_request *req)
{
	u8 ep = req->epnum;
	int n = ep + 15;
	void __iomem *m = musb->mregs, *epio = musb->endpoints[ep].regs;
	struct usb_request *r = &req->request;
	u16 csr, set = MUSB_RXCSR_AUTOCLEAR | MUSB_RXCSR_DMAMODE | MUSB_RXCSR_DMAENAB;
	dma_addr_t d, nd;
	u32 *node;

	if (gta8_shut || !ep || ep > 15 || !gta8_nodes || r->length > 0xfffc)
		return -EINVAL;
	if (gta8_rx[ep].req)
		return 0;	/* one in flight; the next starts on completion */
	d = dma_map_single(musb->controller, r->buf, r->length, DMA_FROM_DEVICE);
	if (dma_mapping_error(musb->controller, d))
		return -EINVAL;
	if ((d & 3) || ((d ^ (d + r->length - 1)) & ~(dma_addr_t)0x0fffffff)) {
		pr_warn_once("gta8-usb: rx buffer %pad len %u unusable for dma\n", &d, r->length);
		dma_unmap_single(musb->controller, d, r->length, DMA_FROM_DEVICE);
		return -EINVAL;
	}
	gta8_rx[ep].mep = mep;
	gta8_rx[ep].req = req;
	gta8_rx[ep].buf = d;
	gta8_rx[ep].len = r->length;
	gta8_rx_dma_eps |= BIT(ep);

	node = gta8_nodes + ep * 4;
	node[0] = lower_32_bits(d);
	node[1] = 32 | (r->length << 16);
	node[2] = BIT(0) | BIT(2) | (((u64)d >> 32 & 0xf) << 8);
	node[3] = 0;
	wmb();
	nd = gta8_nodes_dma + ep * 16;

	csr = musb_readw(epio, MUSB_RXCSR);
	if ((csr & set) != set)
		musb_writew(epio, MUSB_RXCSR, csr | set | MUSB_RXCSR_P_WZC_BITS);
	writel(0x8, m + SPRD_FRAG_WAIT);
	writel(0, m + SPRD_CH(n));
	writel(readl(m + SPRD_CH(n) + 0x8) | CH_INTR_USBRX_EN | CH_INTR_LLIST_EN | CH_INTR_CLEAR_EN,
	       m + SPRD_CH(n) + 0x8);
	writel(lower_32_bits(nd), m + SPRD_CH(n) + 0x14);
	writel(((u64)nd >> 32) << 4, m + SPRD_CH(n) + 0x18);
	writel(readl(m + SPRD_CH(n) + 0x4) | SPRD_CHN_EN, m + SPRD_CH(n) + 0x4);
	return 0;
}

/* The gadget core drops its requests (unplug, bus reset, disable): stop the channel and forget the transfer.
 * Re-plug bug (Dec 22 2026): after a re-enable the first packet's rx irq must reach musb_g_rx() -> rxstate() ->
 * rx_start, but our irq handler hid it because the ep was still marked in gta8_rx_dma_eps (and the stale request
 * would have blocked rx_start too) - so the host got one packet out and then stalled. musb->lock held. */
static void gta8_rx_dma_off(struct musb *musb, u8 ep)
{
	void __iomem *epio = musb->endpoints[ep].regs;
	u16 csr = musb_readw(epio, MUSB_RXCSR);

	csr &= ~(MUSB_RXCSR_DMAENAB | MUSB_RXCSR_AUTOCLEAR);
	musb_writew(epio, MUSB_RXCSR, csr | MUSB_RXCSR_P_WZC_BITS);	/* DMAENAB off before DMAMODE */
	csr &= ~MUSB_RXCSR_DMAMODE;
	musb_writew(epio, MUSB_RXCSR, csr | MUSB_RXCSR_P_WZC_BITS);
	gta8_rx_dma_eps &= ~BIT(ep);	/* the next packet's irq starts rx again */
}

static void gta8_rx_abort(struct musb *musb, u8 ep)
{
	struct gta8_rx *x;
	void __iomem *m = musb->mregs, *epio;
	int n = ep + 15, t = 2000;
	u16 csr;

	if (!ep || ep > 15)
		return;
	gta8_rx_dma_eps &= ~BIT(ep);
	x = &gta8_rx[ep];
	if (!x->req)
		return;
	epio = musb->endpoints[ep].regs;
	writel(readl(m + SPRD_CH(n)) | BIT(15), m + SPRD_CH(n));
	while (!(readl(m + SPRD_CH(n) + 0x8) & CH_ST_CLEAR) && --t)
		udelay(1);
	writel(0, m + SPRD_CH(n));
	writel(0, m + SPRD_CH(n) + 0x4);
	writel(0, m + SPRD_CH(n) + 0x14);
	writel((readl(m + SPRD_CH(n) + 0x8) & ~SPRD_CHN_INT_EN_ALL) | CH_CLR_ALL, m + SPRD_CH(n) + 0x8);
	gta8_rx_dma_off(musb, ep);
	csr = musb_readw(epio, MUSB_RXCSR);
	if (csr & MUSB_RXCSR_RXPKTRDY)
		musb_writew(epio, MUSB_RXCSR, csr | MUSB_RXCSR_P_WZC_BITS | MUSB_RXCSR_FLUSHFIFO);
	dma_unmap_single(musb->controller, x->buf, x->len, DMA_FROM_DEVICE);
	x->req = NULL;
	pr_info_ratelimited("gta8-usb: rx ep%d dma stopped (%s)\n", ep, t ? "clear ok" : "clear timeout");
}

static void gta8_rx_done(struct musb *musb, int ep)
{
	struct gta8_rx *x = &gta8_rx[ep];
	struct musb_request *req = x->req;
	struct musb_ep *mep = x->mep;
	u32 rem;

	if (!req)
		return;
	rem = readl(musb->mregs + SPRD_CH(ep + 15) + 0x10) >> 16;
	dma_unmap_single(musb->controller, x->buf, x->len, DMA_FROM_DEVICE);
	x->req = NULL;
	if (next_request(mep) != req) {
		pr_info("gta8-usb: rx dma done for a request no longer queued (ep%d)\n", ep);
		req = next_request(mep);
		if (!req || !mep->desc || gta8_rx_start(musb, mep, req))
			gta8_rx_dma_off(musb, ep);
		return;
	}
	req->request.actual = rem <= x->len ? x->len - rem : 0;
	if (gta8_rx_done_cnt++ < 8)
		pr_info("gta8-usb: rx dma ep%d done: len %u rem %u -> %u bytes: %*ph\n", ep, x->len, rem,
			req->request.actual, 16, req->request.buf);
	musb_g_giveback(mep, &req->request, 0);
	req = next_request(mep);
	if (!req || !mep->desc || gta8_rx_start(musb, mep, req))
		gta8_rx_dma_off(musb, ep);	/* queue empty: do not stay deaf */
}

/* ---- gadget TX through the Unisoc DMA (channel = ep number), like the vendor driver (sprd_musbhsdma.c), which never
 * writes a data endpoint's FIFO with the CPU. Found Dec 23 2026: CPU writes into the TX FIFO while an RX DMA runs
 * damaged a few packets and then hung the USB core (host: every transfer fails, both directions; tablet: TXPKTRDY
 * stays set) within seconds of two-way traffic; one-way sending was clean. The buffers of the network gadget are not
 * 4-byte aligned, which the DMA needs, so short requests go through a bounce buffer. */
#define GTA8_TX_BOUNCE		2048
struct gta8_tx {
	struct musb_ep *mep;
	struct musb_request *req;
	dma_addr_t buf;
	bool mapped;
};
static struct gta8_tx gta8_tx[16];
static u16 gta8_tx_dma_eps;
static u8 *gta8_tx_bounce;
static dma_addr_t gta8_tx_bounce_dma;
static unsigned long gta8_tx_done_cnt;
static bool gta8_txdma = true;
module_param_named(txdma, gta8_txdma, bool, 0644);
MODULE_PARM_DESC(txdma, "gadget TX through the Unisoc DMA (0 = CPU writes, hangs under two-way load)");

static void gta8_tx_dma_off(struct musb *musb, u8 ep)
{
	void __iomem *epio = musb->endpoints[ep].regs;
	u16 csr = musb_readw(epio, MUSB_TXCSR);

	gta8_tx_dma_eps &= ~BIT(ep);
	if (!(csr & (MUSB_TXCSR_DMAENAB | MUSB_TXCSR_DMAMODE | MUSB_TXCSR_AUTOSET)))
		return;
	csr &= ~(MUSB_TXCSR_DMAENAB | MUSB_TXCSR_AUTOSET | MUSB_TXCSR_TXPKTRDY);
	musb_writew(epio, MUSB_TXCSR, csr | MUSB_TXCSR_P_WZC_BITS);	/* DMAENAB off before DMAMODE */
	csr &= ~MUSB_TXCSR_DMAMODE;
	musb_writew(epio, MUSB_TXCSR, csr | MUSB_TXCSR_P_WZC_BITS);
}

/* 0 = taken (or one is in flight already), else the core writes the FIFO itself */
static int gta8_tx_start(struct musb *musb, struct musb_ep *mep, struct musb_request *req)
{
	u8 ep = req->epnum;
	void __iomem *m = musb->mregs, *epio;
	struct usb_request *r = &req->request;
	u16 csr, set = MUSB_TXCSR_AUTOSET | MUSB_TXCSR_DMAMODE | MUSB_TXCSR_DMAENAB | MUSB_TXCSR_MODE;
	bool mapped = false;
	dma_addr_t d, nd;
	u32 *node;

	if (!ep || ep > 15)
		return -EINVAL;
	if (gta8_tx[ep].req)
		return 0;
	epio = musb->endpoints[ep].regs;
	csr = musb_readw(epio, MUSB_TXCSR);
	/* a zero-length packet needs the CPU path; nothing in our gadget asks for one (RNDIS pads instead) */
	if (!gta8_txdma || gta8_shut || !gta8_nodes || !gta8_tx_bounce || !r->length || r->length > 0xfffc ||
	    r->actual || (r->zero && !(r->length % mep->packet_sz)) || (csr & MUSB_TXCSR_P_SENDSTALL))
		goto pio;
	if (r->length <= GTA8_TX_BOUNCE) {
		memcpy(gta8_tx_bounce + ep * GTA8_TX_BOUNCE, r->buf, r->length);
		d = gta8_tx_bounce_dma + ep * GTA8_TX_BOUNCE;
	} else {
		if ((unsigned long)r->buf & 3)
			goto pio;
		d = dma_map_single(musb->controller, r->buf, r->length, DMA_TO_DEVICE);
		if (dma_mapping_error(musb->controller, d))
			goto pio;
		mapped = true;
		if ((d ^ (d + r->length - 1)) & ~(dma_addr_t)0x0fffffff) {
			dma_unmap_single(musb->controller, d, r->length, DMA_TO_DEVICE);
			goto pio;
		}
	}
	gta8_tx[ep].mep = mep;
	gta8_tx[ep].req = req;
	gta8_tx[ep].buf = d;
	gta8_tx[ep].mapped = mapped;
	gta8_tx_dma_eps |= BIT(ep);

	node = gta8_nodes + (16 + ep) * 4;
	node[0] = lower_32_bits(d);
	node[1] = 32 | (r->length << 16);
	node[2] = BIT(0) | BIT(2) | (((u64)d >> 32 & 0xf) << 8);
	node[3] = 0;
	wmb();
	nd = gta8_nodes_dma + (16 + ep) * 16;

	if ((csr & set) != set)
		musb_writew(epio, MUSB_TXCSR, (csr & ~MUSB_TXCSR_TXPKTRDY) | set | MUSB_TXCSR_P_WZC_BITS);
	writel(0x8, m + SPRD_FRAG_WAIT);
	writel(readl(m + SPRD_CH(ep) + 0x8) | CH_INTR_LLIST_EN | CH_INTR_CLEAR_EN, m + SPRD_CH(ep) + 0x8);
	writel(lower_32_bits(nd), m + SPRD_CH(ep) + 0x14);
	writel(((u64)nd >> 32) << 4, m + SPRD_CH(ep) + 0x18);
	writel(0, m + SPRD_CH(ep));
	writel(readl(m + SPRD_CH(ep) + 0x4) | SPRD_CHN_EN, m + SPRD_CH(ep) + 0x4);
	return 0;
pio:
	if (gta8_txdma && !gta8_shut)
		pr_warn_once("gta8-usb: tx ep%d by CPU: len %u zero %d csr 0x%04x\n", ep, r->length, r->zero, csr);
	gta8_tx_dma_off(musb, ep);
	return -EINVAL;
}

static void gta8_tx_abort(struct musb *musb, u8 ep)
{
	void __iomem *m = musb->mregs, *epio;
	struct gta8_tx *x;
	int t = 2000;
	u16 csr;

	if (!ep || ep > 15)
		return;
	x = &gta8_tx[ep];
	if (!x->req) {
		gta8_tx_dma_eps &= ~BIT(ep);
		return;
	}
	writel(readl(m + SPRD_CH(ep)) | BIT(15), m + SPRD_CH(ep));
	while (!(readl(m + SPRD_CH(ep) + 0x8) & CH_ST_CLEAR) && --t)
		udelay(1);
	writel(0, m + SPRD_CH(ep));
	writel(0, m + SPRD_CH(ep) + 0x4);
	writel(0, m + SPRD_CH(ep) + 0x14);
	writel((readl(m + SPRD_CH(ep) + 0x8) & ~SPRD_CHN_INT_EN_ALL) | CH_CLR_ALL, m + SPRD_CH(ep) + 0x8);
	gta8_tx_dma_off(musb, ep);
	epio = musb->endpoints[ep].regs;
	csr = musb_readw(epio, MUSB_TXCSR);
	/* always, twice (like nuke()): a half-loaded packet does not show in the status bits */
	csr = (csr & ~MUSB_TXCSR_TXPKTRDY) | MUSB_TXCSR_P_WZC_BITS | MUSB_TXCSR_FLUSHFIFO;
	musb_writew(epio, MUSB_TXCSR, csr);
	musb_writew(epio, MUSB_TXCSR, csr);
	if (x->mapped)
		dma_unmap_single(musb->controller, x->buf, x->req->request.length, DMA_TO_DEVICE);
	x->req = NULL;
	pr_info_ratelimited("gta8-usb: tx ep%d dma stopped (%s)\n", ep, t ? "clear ok" : "clear timeout");
}

static void gta8_tx_done(struct musb *musb, int ep)
{
	struct gta8_tx *x = &gta8_tx[ep];
	struct musb_request *req = x->req;
	struct musb_ep *mep = x->mep;

	if (!req)
		return;
	if (x->mapped)
		dma_unmap_single(musb->controller, x->buf, req->request.length, DMA_TO_DEVICE);
	x->req = NULL;
	if (next_request(mep) == req) {
		req->request.actual = req->request.length;
		if (gta8_tx_done_cnt++ < 4)
			pr_info("gta8-usb: tx dma ep%d done: %u bytes\n", ep, req->request.length);
		musb_g_giveback(mep, &req->request, 0);
	}
	req = mep->desc ? next_request(mep) : NULL;
	if (req && !gta8_tx[ep].req) {
		musb_ep_select(musb->mregs, ep);
		musb_ep_restart(musb, req);	/* txstate() -> gta8_tx_start(), or the CPU path */
	}
}

#if GTA8_HOST
/* ---- host IN (RX) through the same Unisoc DMA channels (RX ep E = channel E+15). The CPU reads
 * ep>=1 RX FIFO data as zeros on this chip (tests 36/37), so every IN pipe (hub status, HID reports)
 * must use this. Vendor reference: sprd_musbhsdma.c + musb_host.c musb_rx_dma_sprd() /
 * sprd_musb_urb_completion(). One node per URB (<= 0xfffc bytes), short packet ends it. */
struct gta8_hrx {
	struct urb *urb;
	dma_addr_t buf;
	u32 len;
	u32 offset;
	bool mapped;
};
static struct gta8_hrx gta8_hrx[16];
static u16 gta8_hrx_eps;
static unsigned long gta8_hrx_cnt;

/* stop channel E+15 now (vendor sprd_dma_channel_abort: PAUSE |= CHN_CLR bit 15) and drop our state */
static void gta8_host_rx_stop(struct musb *musb, u8 ep)
{
	struct gta8_hrx *x = &gta8_hrx[ep];
	void __iomem *m = musb->mregs, *epio = musb->endpoints[ep].regs;
	int n = ep + 15, t = 2000;
	u16 csr;

	if (!x->urb)
		return;
	writel(readl(m + SPRD_CH(n)) | BIT(15), m + SPRD_CH(n));
	while (!(readl(m + SPRD_CH(n) + 0x8) & CH_ST_CLEAR) && --t)
		udelay(1);
	writel(0, m + SPRD_CH(n));			/* also acks the clear status, as the vendor irq does */
	writel(0, m + SPRD_CH(n) + 0x4);
	writel(0, m + SPRD_CH(n) + 0x14);
	csr = musb_readw(epio, MUSB_RXCSR);
	csr &= ~(MUSB_RXCSR_DMAENAB | MUSB_RXCSR_AUTOCLEAR | MUSB_RXCSR_H_AUTOREQ | MUSB_RXCSR_H_REQPKT);
	musb_writew(epio, MUSB_RXCSR, csr | MUSB_RXCSR_H_WZC_BITS);
	musb_writew(epio, MUSB_RXCSR, (csr & ~MUSB_RXCSR_DMAMODE) | MUSB_RXCSR_H_WZC_BITS);
	if (x->mapped)
		dma_unmap_single(musb->controller, x->buf, x->len, DMA_FROM_DEVICE);
	x->urb = NULL;
	gta8_hrx_eps &= ~BIT(ep);
	pr_info_ratelimited("gta8-usb: host rx ep%d dma stopped (%s)\n", ep, t ? "clear ok" : "clear timeout");
}

static void gta8_host_rx_abort(struct musb *musb, u8 ep)
{
	if (gta8_host && ep && ep < 16)
		gta8_host_rx_stop(musb, ep);
}

/* musb_ep_program() IN path, before REQPKT: returns the RXCSR DMA bits (0 = leave it to PIO) */
static u16 gta8_host_rx_start(struct musb *musb, struct musb_hw_ep *hw_ep, struct musb_qh *qh,
			      struct urb *urb, u32 offset, u32 len)
{
	u8 ep = hw_ep->epnum;
	int n = ep + 15;
	void __iomem *m = musb->mregs;
	struct gta8_hrx *x = &gta8_hrx[ep];
	u16 bits = MUSB_RXCSR_DMAENAB | MUSB_RXCSR_DMAMODE | MUSB_RXCSR_AUTOCLEAR;
	bool mapped = false;
	dma_addr_t d, nd;
	u32 *node;

	if (gta8_shut || !gta8_host || !ep || ep > 15 || !gta8_nodes || !len || len > 0xfffc ||
	    usb_pipeisoc(urb->pipe) || urb->num_sgs)
		return 0;
	if (x->urb)
		gta8_host_rx_stop(musb, ep);
	if ((urb->transfer_flags & (URB_DMA_MAP_SINGLE | URB_DMA_MAP_PAGE)) ||
	    ((urb->transfer_flags & URB_NO_TRANSFER_DMA_MAP) && hcd_uses_dma(musb->hcd))) {
		d = urb->transfer_dma + offset;
	} else if (urb->transfer_buffer && !is_vmalloc_addr(urb->transfer_buffer)) {
		d = dma_map_single(musb->controller, urb->transfer_buffer + offset, len, DMA_FROM_DEVICE);
		if (dma_mapping_error(musb->controller, d))
			return 0;
		mapped = true;
	} else {
		pr_warn_once("gta8-usb: host rx ep%d: urb buffer not usable for dma (flags 0x%x)\n",
			     ep, urb->transfer_flags);
		return 0;
	}
	if ((d & 3) || ((d ^ (d + len - 1)) & ~(dma_addr_t)0x0fffffff)) {
		pr_warn_once("gta8-usb: host rx buffer %pad len %u unusable for dma\n", &d, len);
		if (mapped)
			dma_unmap_single(musb->controller, d, len, DMA_FROM_DEVICE);
		return 0;
	}
	x->urb = urb;
	x->buf = d;
	x->len = len;
	x->offset = offset;
	x->mapped = mapped;
	gta8_hrx_eps |= BIT(ep);

	node = gta8_nodes + ep * 4;
	node[0] = lower_32_bits(d);
	node[1] = 32 | (len << 16);
	node[2] = BIT(0) | BIT(2) | (((u64)d >> 32 & 0xf) << 8);
	node[3] = 0;
	wmb();
	nd = gta8_nodes_dma + ep * 16;

	if (readl(m + SPRD_CH(n) + 0x8) & CH_ST_CLEAR)
		writel(0, m + SPRD_CH(n));		/* stale clear status from an abort */
	writel(0x8, m + SPRD_FRAG_WAIT);
	writel(0, m + SPRD_CH(n));
	writel(readl(m + SPRD_CH(n) + 0x8) | CH_INTR_USBRX_EN | CH_INTR_LLIST_EN | CH_INTR_CLEAR_EN,
	       m + SPRD_CH(n) + 0x8);
	writel(lower_32_bits(nd), m + SPRD_CH(n) + 0x14);
	writel(((u64)nd >> 32) << 4, m + SPRD_CH(n) + 0x18);
	writel(readl(m + SPRD_CH(n) + 0x4) | SPRD_CHN_EN, m + SPRD_CH(n) + 0x4);
	/* AUTOREQ only for multi-packet transfers: with it the core would issue one more IN after the
	 * last packet, and that packet would sit in the FIFO with no DMA to drain it */
	if (len > qh->maxpacket)
		bits |= MUSB_RXCSR_H_AUTOREQ;
	return bits;
}

static void gta8_host_rx_done(struct musb *musb, int ep)
{
	struct gta8_hrx *x = &gta8_hrx[ep];
	struct urb *urb = x->urb;
	u32 rem, got;

	if (!urb)
		return;
	rem = readl(musb->mregs + SPRD_CH(ep + 15) + 0x10) >> 16;
	got = rem <= x->len ? x->len - rem : 0;
	if (x->mapped)
		dma_unmap_single(musb->controller, x->buf, x->len, DMA_FROM_DEVICE);
	else if (urb->transfer_flags & (URB_DMA_MAP_SINGLE | URB_DMA_MAP_PAGE))
		dma_sync_single_for_cpu(musb->controller, x->buf, x->len, DMA_FROM_DEVICE);
	x->urb = NULL;
	gta8_hrx_eps &= ~BIT(ep);
	if (next_urb(musb->endpoints[ep].in_qh) != urb) {
		pr_info("gta8-usb: host rx dma done for an urb no longer queued (ep%d)\n", ep);
		return;
	}
	if (gta8_hrx_cnt++ < 64 && urb->transfer_buffer)
		pr_info("gta8-usb: host rx ep%d dev %d ep%d: %u bytes: %*ph\n", ep,
			usb_pipedevice(urb->pipe), usb_pipeendpoint(urb->pipe), got,
			(int)min(got, 16U), (u8 *)urb->transfer_buffer + x->offset);
	musb_host_rx_dma_done(musb, ep, got, 0);
}

/* isr, host mode: an RX ep irq for an ep our DMA owns is not for musb_host_rx (it would PIO-read
 * zeros) unless it carries an error; stale irqs with nothing in the FIFO are dropped too */
static void gta8_host_rx_filter(struct musb *musb)
{
	int ep;

	for (ep = 1; ep < 16; ep++) {
		void __iomem *epio = musb->endpoints[ep].regs;
		u16 csr, err;

		if (!(musb->int_rx & BIT(ep)))
			continue;
		csr = musb_readw(epio, MUSB_RXCSR);
		err = csr & (MUSB_RXCSR_H_RXSTALL | MUSB_RXCSR_H_ERROR | MUSB_RXCSR_INCOMPRX);
		if (gta8_hrx[ep].urb) {
			if (err) {
				pr_info_ratelimited("gta8-usb: host rx ep%d error rxcsr 0x%04x\n", ep, csr);
				gta8_host_rx_stop(musb, ep);	/* musb_host_rx reports the error */
				continue;
			}
			if (csr & MUSB_RXCSR_DATAERROR)	/* NAK limit (bulk): keep asking */
				musb_writew(epio, MUSB_RXCSR, ((csr | MUSB_RXCSR_H_WZC_BITS) &
					    ~MUSB_RXCSR_DATAERROR) | MUSB_RXCSR_H_REQPKT);
			musb->int_rx &= ~BIT(ep);
		} else if (!err && !(csr & (MUSB_RXCSR_RXPKTRDY | MUSB_RXCSR_DATAERROR))) {
			musb->int_rx &= ~BIT(ep);
		}
	}
}

/* musb_start -> platform enable: vendor musb_sprd.c sprd_musb_enable() host branch */
static void gta8_musb_enable(struct musb *musb)
{
	u8 devctl, ext;

	if (!gta8_host)
		return;
	devctl = musb_readb(musb->mregs, MUSB_DEVCTL) | MUSB_DEVCTL_SESSION;
	musb_writeb(musb->mregs, MUSB_DEVCTL, devctl);
	ext = musb_readb(musb->mregs, MUSB_OTG_EXT_CSR) | MUSB_HOST_FORCE_EN;
	if (musb->is_multipoint)
		ext |= MUSB_TX_CMPL_MODE;
	musb_writeb(musb->mregs, MUSB_OTG_EXT_CSR, ext);
	pr_info("gta8-usb: host enable: devctl 0x%02x otg_ext_csr 0x%02x\n",
		musb_readb(musb->mregs, MUSB_DEVCTL), musb_readb(musb->mregs, MUSB_OTG_EXT_CSR));
}

/* ---- sc2730 Type-C block (vendor drivers/usb/typec/sc27xx_typec.c, typec/NOTES.md) ----
 * PMIC regmap offsets (same address space as 0x1800 glb regs), base 0x380. */
#define TC_BASE		0x380
#define TC_EN		(TC_BASE + 0x00)	/* bit4 USB20_ONLY, bit7 TRY_SRC_EN, bit8 TRY_SNK_EN */
#define TC_MODE		(TC_BASE + 0x04)	/* [1:0] 0 SNK 1 SRC 2 DRP; [3:2] Rp level */
#define TC_PD_CFG	(TC_BASE + 0x08)
#define TC_INT_EN	(TC_BASE + 0x0c)	/* bit0 attach, bit1 detach */
#define TC_INT_RAW	(TC_BASE + 0x14)
#define TC_INT_MASK	(TC_BASE + 0x18)	/* masked status the vendor irq reads */
#define TC_STATUS	(TC_BASE + 0x1c)	/* [4:0] state, bit5 final switch (1 = CC1), [7:6] Rp seen */
#define TC_SW_CFG	(TC_BASE + 0x54)
#define TC_DBG1		(TC_BASE + 0x60)	/* bit8 VBUS_OK, bit9 CONN_CC, [7:0] CC polarity code */
#define PMIC_CHGR_DET_FGU_CTRL 0x1ba0		/* read-only here: bit14/bit0 = DP/DM routed to the USB PHY */

static const char * const tc_state_name[] = {
	"detached_snk", "attachwait_snk", "ATTACHED_SNK", "detached_src", "attachwait_src", "ATTACHED_SRC",
	"powered_cable", "audio", "debug", "toggle_sleep", "err_recov", "disabled", "try_snk", "try_wait_src",
	"try_src", "try_wait_snk", "unsupported_acc", "oriented_debug",
};

static struct gta8_musb *gta8_g;
static struct regmap *gta8_pmic;
static int gta8_tc_mode_orig = -1;
static u32 gta8_tc_last[7];
static DEFINE_MUTEX(gta8_role_lock);
static unsigned long gta8_role_cycle_at;
static unsigned int gta8_role_cycles_done;

static struct regmap *gta8_pmic_get(void)
{
	struct device_node *np;
	struct device *d;

	if (gta8_pmic)
		return gta8_pmic;
	np = of_find_compatible_node(NULL, NULL, "sprd,sc2730");
	if (!np)
		return NULL;
	d = bus_find_device_by_of_node(&spi_bus_type, np);
	of_node_put(np);
	if (!d)
		return NULL;
	gta8_pmic = dev_get_regmap(d, NULL);	/* keep the device reference: the regmap lives on it */
	if (!gta8_pmic)
		put_device(d);
	return gta8_pmic;
}

static int gta8_tc_mode_parse(void)
{
	/* A cold start leaves the block on SNK (0x20d4), so a hub never attaches; 4.14 used to leave DRP behind.
	 * Hub mode = DRP by default (proven live Dec 22), laptop mode = as found. */
	if (!gta8_typec_mode || !*gta8_typec_mode)
		return (gta8_host || gta8_tc_auto) ? 2 : -1;
	if (!strcmp(gta8_typec_mode, "snk"))
		return 0;
	if (!strcmp(gta8_typec_mode, "src"))
		return 1;
	if (!strcmp(gta8_typec_mode, "drp"))
		return 2;
	return -1;
}

/* once, when the PMIC regmap is up: optional MODE override (only PMIC 0x384 bits 1:0) */
static void gta8_tc_force(struct regmap *pm)
{
	int m = gta8_tc_mode_parse();
	u32 v;

	if (m < 0 || gta8_tc_mode_orig >= 0)
		return;
	if (regmap_read(pm, TC_MODE, &v))
		return;
	gta8_tc_mode_orig = v & 3;
	regmap_update_bits(pm, TC_MODE, 3, m);
	regmap_read(pm, TC_MODE, &v);
	pr_info("gta8-usb: typec MODE forced %s (was %d, now 0x%x) - restored at reboot\n",
		gta8_typec_mode, gta8_tc_mode_orig, v);
}

static int gta8_tc_reboot(struct notifier_block *nb, unsigned long ev, void *p)
{
	if (gta8_pmic && gta8_tc_mode_orig >= 0)
		regmap_update_bits(gta8_pmic, TC_MODE, 3, gta8_tc_mode_orig);
	return NOTIFY_DONE;
}
static struct notifier_block gta8_tc_reboot_nb = { .notifier_call = gta8_tc_reboot };

/* leaving hub mode: Type-C mode back to how we found it */
static void gta8_tc_restore(void)
{
	if (gta8_tc_auto)
		return;		/* stays on DRP until the restart */
	if (gta8_pmic && gta8_tc_mode_orig >= 0)
		regmap_update_bits(gta8_pmic, TC_MODE, 3, gta8_tc_mode_orig);
	gta8_tc_mode_orig = -1;
}

/* cat /sys/module/gta8_musb/parameters/typec_state : 5 = a hub/device is plugged in, 2 = a laptop/charger, -1 = unknown */
static int gta8_tc_state(void)
{
	u32 v;

	if (!gta8_pmic || gta8_tc_mode_orig < 0 || regmap_read(gta8_pmic, TC_STATUS, &v))
		return -1;
	return v & 0x1f;
}

/* USB Power Delivery (typec-pd/gta8-pd.ko) tells us the roles. owns = it switches the 5 V boost, we do not.
 * Only typec_state (for usb-auto.sh) follows the PD data role; our own boost still needs the raw state 5. */
static bool gta8_pd_on, gta8_pd_owns, gta8_pd_att, gta8_pd_src, gta8_pd_host;
static DEFINE_MUTEX(gta8_pd_lock);	/* gta8_g against bind/unbind */
static bool gta8_pd_is_host(void)
{
	return READ_ONCE(gta8_pd_on) && READ_ONCE(gta8_pd_att) && READ_ONCE(gta8_pd_host);
}

int gta8_usb_pd_update(bool active, bool owns_vbus, bool attached, bool source, bool host);
int gta8_usb_pd_update(bool active, bool owns_vbus, bool attached, bool source, bool host)
{
	bool take = active && owns_vbus && !gta8_pd_owns;

	WRITE_ONCE(gta8_pd_att, attached);
	WRITE_ONCE(gta8_pd_src, source);
	WRITE_ONCE(gta8_pd_host, host);
	WRITE_ONCE(gta8_pd_owns, active && owns_vbus);
	WRITE_ONCE(gta8_pd_on, active);
	if (!take)
		return 0;
	mutex_lock(&gta8_pd_lock);
	if (gta8_g) {
		cancel_delayed_work_sync(&gta8_g->vbus_watch);
		cancel_delayed_work_sync(&gta8_g->vbus_work);
		if (gta8_g->vbus_on && !regulator_disable(gta8_g->vbus))
			gta8_g->vbus_on = false;
		schedule_delayed_work(&gta8_g->vbus_watch, HZ / 5);
	}
	mutex_unlock(&gta8_pd_lock);
	pr_info("gta8-usb: the PD driver has the 5 V boost now\n");
	return 0;
}
EXPORT_SYMBOL_GPL(gta8_usb_pd_update);

static int gta8_tc_state_get(char *buf, const struct kernel_param *kp)
{
	if (READ_ONCE(gta8_pd_on) && READ_ONCE(gta8_pd_att))
		return sprintf(buf, "%d\n", READ_ONCE(gta8_pd_host) ? 5 : 2);
	return sprintf(buf, "%d\n", gta8_tc_state());
}
static const struct kernel_param_ops gta8_tc_state_ops = { .get = gta8_tc_state_get };
module_param_cb(typec_state, &gta8_tc_state_ops, NULL, 0444);

/* read-only: log the Type-C block whenever it changes (called every 1 s from the role logger) */
static void gta8_tc_log(void)
{
	struct regmap *pm;
	static const u32 regs[7] = { TC_EN, TC_MODE, TC_INT_EN, TC_INT_RAW, TC_STATUS, TC_DBG1, PMIC_CHGR_DET_FGU_CTRL };
	u32 v[7];
	int i;

	if (!gta8_typec)
		return;
	pm = gta8_pmic_get();
	if (!pm)
		return;
	/* not while a cable still feeds us: a mode change could make the laptop drop its 5 V and let our boost start */
	if (gta8_tc_auto || !gta8_host || !gta8_g || !gta8_g->vbus || gta8_g->vbus_on)
		gta8_tc_force(pm);
	for (i = 0; i < 7; i++)
		if (regmap_read(pm, regs[i], &v[i]))
			return;
	if (!memcmp(v, gta8_tc_last, sizeof(v)))
		return;
	/* DRP toggles all the time while nothing is attached: one line is enough */
	i = v[4] & 0x1f;
	if (i != 2 && i != 5 && v[1] == gta8_tc_last[1] && (gta8_tc_last[4] & 0x1f) != 2 && (gta8_tc_last[4] & 0x1f) != 5)
		return;
	memcpy(gta8_tc_last, v, sizeof(v));
	pr_info("gta8-usb: typec t=%us state %u %s%s | en 0x%x mode 0x%x int_en 0x%x int_raw 0x%x status 0x%x dbg1 0x%x (vbus_ok %u cc 0x%02x) dpdm 0x%x\n",
		gta8_role_ticks, v[4] & 0x1f,
		(v[4] & 0x1f) < ARRAY_SIZE(tc_state_name) ? tc_state_name[v[4] & 0x1f] : "?",
		(v[4] & 0x20) ? " cc1" : " cc2", v[0], v[1], v[2], v[3], v[4], v[5], !!(v[5] & BIT(8)),
		v[5] & 0xff, v[6]);
}

/* vendor A/B switch (typec/NOTES.md): musb_sprd_runtime_suspend -> usb_phy_vbus_off (sprd_hostphy_set(0)) +
 * sprd_hsphy_shutdown (vbus-valid off), then musb_sprd_runtime_resume -> sprd_hsphy_init (vbus-valid on, PHY+UTMI
 * soft reset) + usb_phy_vbus_on (sprd_hostphy_set(1): IDDIG=0) + msleep(150) + sprd_musb_enable (SESSION,
 * HOST_FORCE_EN). Our forced vbus-valid never dropped, so the B-session the old kernel left never ended. */
static void gta8_role_cycle_run(const char *why)
{
	struct gta8_musb *g = gta8_g;
	struct musb *musb = gta8_dbg_musb;
	void __iomem *r;
	unsigned long flags;
	u8 d0, d1, d2;

	if (!g || !musb || !gta8_role_cycle)
		return;
	mutex_lock(&gta8_role_lock);
	r = musb->mregs;
	spin_lock_irqsave(&musb->lock, flags);
	d0 = musb_readb(r, MUSB_DEVCTL);
	if ((d0 & MUSB_DEVCTL_HM) && !(d0 & MUSB_DEVCTL_BDEVICE)) {
		spin_unlock_irqrestore(&musb->lock, flags);
		gta8_role_cycles_done++;
		gta8_role_cycle_at = jiffies;
		pr_info("gta8-usb: role cycle skipped (%s): already host, devctl 0x%02x\n", why, d0);
		mutex_unlock(&gta8_role_lock);
		return;
	}
	musb_writeb(r, MUSB_DEVCTL, d0 & ~MUSB_DEVCTL_SESSION);
	musb_writeb(r, MUSB_OTG_EXT_CSR, musb_readb(r, MUSB_OTG_EXT_CSR) & ~MUSB_HOST_FORCE_EN);
	spin_unlock_irqrestore(&musb->lock, flags);
	/* sprd_hostphy_set(0) */
	rmw(g->aon, AON_OTG_PHY_CTRL, AON_USB2_PHY_IDDIG, AON_USB2_PHY_IDDIG);
	rmw(g->g2, G2_UTMI_CTL2, G2_DMDP_PULLDOWN, 0);
	rmw(g->g2, G2_UTMI_CTL1, G2_UTMI_RESERVED, 0);
	/* sprd_hsphy_shutdown: vbus valid off (PHY power stays on) */
	rmw(g->aon, AON_OTG_PHY_TEST, AON_OTG_VBUS_VALID_PHYREG, 0);
	rmw(g->g2, G2_UTMI_CTL1, G2_VBUSVLDEXT, 0);
	msleep(200);
	d1 = musb_readb(r, MUSB_DEVCTL);
	/* sprd_hsphy_init: vbus valid on, PHY + UTMI soft reset */
	rmw(g->aon, AON_OTG_PHY_TEST, AON_OTG_VBUS_VALID_PHYREG, AON_OTG_VBUS_VALID_PHYREG);
	rmw(g->g2, G2_UTMI_CTL1, G2_VBUSVLDEXT, G2_VBUSVLDEXT);
	if (gta8_role_cycle >= 2) {
		rmw(g->aon, AON_APB_RST1, AON_OTG_PHY_SOFT_RST | AON_OTG_UTMI_SOFT_RST,
		    AON_OTG_PHY_SOFT_RST | AON_OTG_UTMI_SOFT_RST);
		usleep_range(20000, 30000);
		rmw(g->aon, AON_APB_RST1, AON_OTG_PHY_SOFT_RST | AON_OTG_UTMI_SOFT_RST, 0);
		usleep_range(2000, 3000);
	}
	/* sprd_hostphy_set(1) */
	rmw(g->aon, AON_OTG_PHY_CTRL, AON_USB2_PHY_IDDIG, 0);
	rmw(g->g2, G2_REG_SEL_CFG_0, G2_DBG_SEL_DMDP_PULLDOWN, G2_DBG_SEL_DMDP_PULLDOWN);
	rmw(g->g2, G2_UTMI_CTL2, G2_DMDP_PULLDOWN, G2_DMDP_PULLDOWN);
	rmw(g->g2, G2_UTMI_CTL1, G2_UTMI_RESERVED, 0x200);
	msleep(150);
	spin_lock_irqsave(&musb->lock, flags);
	gta8_musb_enable(musb);
	spin_unlock_irqrestore(&musb->lock, flags);
	msleep(100);
	d2 = musb_readb(r, MUSB_DEVCTL);
	gta8_role_cycle_at = jiffies;
	gta8_role_cycles_done++;
	pr_info("gta8-usb: role cycle %u (%s, mode %u): devctl 0x%02x -> vbus-valid off 0x%02x -> 0x%02x = %s\n",
		gta8_role_cycles_done, why, gta8_role_cycle, d0, d1, d2,
		(d2 & MUSB_DEVCTL_BDEVICE) ? "still B-device" :
		(d2 & MUSB_DEVCTL_HM) ? "HOST (HM=1)" : "A-device, waiting for a connect");
	mutex_unlock(&gta8_role_lock);
}

/* every 1 s from the role logger: Type-C log + retry the cycle while the controller stays a B-device */
static void gta8_host_tick(u8 devctl)
{
	if (!gta8_host) {
		if (gta8_tc_auto)
			gta8_tc_log();
		return;
	}
	gta8_tc_log();
	if (gta8_g && (gta8_g->vbus_on || gta8_pd_is_host()) && gta8_role_cycle && (devctl & MUSB_DEVCTL_BDEVICE) &&
	    gta8_role_cycles_done && gta8_role_cycles_done <= gta8_role_retries &&
	    time_after(jiffies, gta8_role_cycle_at + 15 * HZ))
		gta8_role_cycle_run("retry: still B-device");
}

/* OTG boost: the charger refuses (-EBUSY) while a PC/charger cable gives 5 V, so retry until it is
 * unplugged; -EPERM = charger built/booted without sgm41542_charger.gta8_otg=1 */
static void gta8_vbus_fn(struct work_struct *w)
{
	struct gta8_musb *g = container_of(to_delayed_work(w), struct gta8_musb, vbus_work);
	int ret;

	if (g->vbus_on || !g->vbus || READ_ONCE(gta8_pd_owns))
		return;
	ret = regulator_enable(g->vbus);
	if (!ret) {
		g->vbus_on = true;
		pr_info("gta8-usb: host: VBUS boost on after %u tries\n", g->vbus_tries + 1);
		if (gta8_role_cycle) {
			msleep(300);
			gta8_role_cycle_run("after boost");
			return;
		}
		/* tests 91/93: a session started at probe without VBUS never sees the hub (test 90 had VBUS from the
		 * PC at probe and enumerated after the boost took over) -> restart the session once VBUS is up */
		if (gta8_restart_session && gta8_dbg_musb) {
			void __iomem *r = gta8_dbg_musb->mregs;
			u8 d = musb_readb(r, MUSB_DEVCTL);

			msleep(300);
			musb_writeb(r, MUSB_DEVCTL, d & ~MUSB_DEVCTL_SESSION);
			msleep(200);
			gta8_musb_enable(gta8_dbg_musb);
			pr_info("gta8-usb: host: session restarted after boost (devctl was 0x%02x)\n", d);
		}
		return;
	}
	if (gta8_tc_auto && ret == -EBUSY)
		return;		/* outside 5 V: gta8_vbus_watch_fn asks again */
	if (ret == -EBUSY && ++g->vbus_tries < gta8_vbus_wait / 2) {
		if (g->vbus_tries % 15 == 1)
			pr_info("gta8-usb: host: external 5 V present - unplug the PC cable (try %u)\n", g->vbus_tries);
		schedule_delayed_work(&g->vbus_work, 2 * HZ);
		return;
	}
	pr_warn("gta8-usb: host: VBUS boost NOT enabled (%d)%s\n", ret,
		ret == -EPERM ? " - add sgm41542_charger.gta8_otg=1" : "");
}

/* hub mode with typec_auto: our 5 V is on only while the Type-C block says a hub/device is attached (5). A laptop or
 * charger (2) switches it off at the next look, 5 times a second. */
static void gta8_vbus_watch_fn(struct work_struct *w)
{
	struct gta8_musb *g = container_of(to_delayed_work(w), struct gta8_musb, vbus_watch);
	int s = gta8_tc_state();

	/* host by PD contract: the 5 V comes from the hub or from the PD driver, we only start the session */
	g->pd_seen = gta8_pd_is_host() ? min(g->pd_seen + 1, 3) : 0;
	if (g->pd_seen == 2)
		gta8_role_cycle_run("power delivery");
	if (READ_ONCE(gta8_pd_owns) || (g->pd_seen && !g->vbus_on)) {
		schedule_delayed_work(&g->vbus_watch, HZ / 5);
		return;
	}
	if (g->vbus_on) {
		g->watch_hit = 0;
		g->watch_miss = s == 5 ? 0 : g->watch_miss + 1;
		if (s == 2 || g->watch_miss >= 2) {
			int ret = regulator_disable(g->vbus);

			g->vbus_on = false;
			g->watch_miss = 0;
			pr_info("gta8-usb: host: hub gone (typec state %d): boost off (%d)\n", s, ret);
		}
	} else if (s != 5) {
		g->watch_hit = 0;
	} else if (++g->watch_hit >= 2) {
		g->watch_hit = -10;	/* if it is refused: again in ~2.5 s */
		schedule_delayed_work(&g->vbus_work, 0);
	}
	schedule_delayed_work(&g->vbus_watch, HZ / 5);
}
#endif

static bool gta8_dma_irq(struct musb *musb)
{
	void __iomem *m = musb->mregs;
	u32 st = readl(m + SPRD_DMA_INTR_MASK_STATUS);
	int i;

	if (!st)
		return false;
	for (i = 0; i < SPRD_DMA_CHANNELS; i++) {
		int n = i + 1;
		u32 intr;

		if (!(st & BIT(i)))
			continue;
		intr = readl(m + SPRD_CH(n) + 0x8);
		if (intr & CH_ST_CLEAR) {
			writel(0, m + SPRD_CH(n));
			writel(0, m + SPRD_CH(n) + 0x4);
		}
		if (intr & CH_ST_START)
			writel(intr | BIT(27), m + SPRD_CH(n) + 0x8);
		if (n > 15 && (intr & CH_ST_LLIST)) {
			writel(intr | CH_CLR_ALL, m + SPRD_CH(n) + 0x8);
#if GTA8_HOST
			if (gta8_host)
				gta8_host_rx_done(musb, n - 15);
			else
#endif
			gta8_rx_done(musb, n - 15);
		} else if (n <= 15 && (intr & CH_ST_LLIST)) {
			writel(intr | CH_CLR_TX, m + SPRD_CH(n) + 0x8);
			gta8_tx_done(musb, n);
		} else if (!(intr & (CH_ST_CLEAR | CH_ST_START))) {
			static int k;

			if (k++ < 6)
				pr_info("gta8-usb: dma ch%d unexpected intr 0x%08x\n", n, intr);
			writel((intr & ~SPRD_CHN_INT_EN_ALL) | CH_CLR_ALL, m + SPRD_CH(n) + 0x8);
		}
	}
	return true;
}

static irqreturn_t gta8_musb_interrupt(int irq, void *__hci)
{
	struct musb *musb = __hci;
	irqreturn_t ret = IRQ_NONE;
	unsigned long flags;

	spin_lock_irqsave(&musb->lock, flags);
	musb->int_usb = musb_readb(musb->mregs, MUSB_INTRUSB) &
			musb_readb(musb->mregs, MUSB_INTRUSBE);
	musb->int_tx = musb_readw(musb->mregs, MUSB_INTRTX) &
		       musb_readw(musb->mregs, MUSB_INTRTXE);
	musb->int_rx = musb_readw(musb->mregs, MUSB_INTRRX) &
		       musb_readw(musb->mregs, MUSB_INTRRXE);
	if (musb->int_usb)
		gta8_cnt_usb++;
	if (musb->int_tx)
		gta8_cnt_tx++;
#if GTA8_HOST
	if (gta8_host && musb->int_rx)
		gta8_host_rx_filter(musb);
#endif
	if (musb->int_tx & gta8_tx_dma_eps) {	/* the DMA irq reports these */
		musb->int_tx &= ~gta8_tx_dma_eps;
		ret = IRQ_HANDLED;
	}
	if (musb->int_rx & gta8_rx_dma_eps) {
		static int k;

		if (k++ < 6)
			pr_info("gta8-usb: ep rx irq on dma ep 0x%04x: ep1 rxcsr 0x%04x rxcount %u ch16 len 0x%08x intr 0x%08x\n",
				musb->int_rx, readw(musb->mregs + 0x116), readw(musb->mregs + 0x118),
				readl(musb->mregs + SPRD_CH(16) + 0x10), readl(musb->mregs + SPRD_CH(16) + 0x8));
		musb->int_rx &= ~gta8_rx_dma_eps;
	}
	if (musb->int_rx) {
		gta8_cnt_rx++;
		if (gta8_cnt_rx <= 12) {
			int ep;

			for (ep = 1; ep < 6; ep++)
				if (musb->int_rx & BIT(ep))
					pr_info("gta8-usb: rx irq #%lu ep%d rxcsr 0x%04x rxcount %u (before handling)\n",
						gta8_cnt_rx, ep, readw(musb->mregs + 0x100 + 0x10 * ep + 0x6),
						readw(musb->mregs + 0x100 + 0x10 * ep + 0x8));
		}
	}
	if (musb->int_usb || musb->int_tx || musb->int_rx)
		ret |= musb_interrupt(musb);
	if (musb->int_rx && gta8_cnt_rx <= 12)
		pr_info("gta8-usb: rx irq #%lu after: ep1 rxcsr 0x%04x rxcount %u\n", gta8_cnt_rx,
			readw(musb->mregs + 0x110 + 0x6), readw(musb->mregs + 0x110 + 0x8));
	if (gta8_dma_irq(musb))
		ret = IRQ_HANDLED;
	if (ret == IRQ_NONE) {
		static int n;

		gta8_cnt_none++;
		if (n++ < 5)
			pr_info("gta8-usb: unclaimed irq: usb 0x%02x/0x%02x tx 0x%04x rx 0x%04x dma 0x%08x\n",
				musb_readb(musb->mregs, MUSB_INTRUSB), musb_readb(musb->mregs, MUSB_INTRUSBE),
				musb_readw(musb->mregs, MUSB_INTRTX), musb_readw(musb->mregs, MUSB_INTRRX),
				readl(musb->mregs + SPRD_DMA_INTR_MASK_STATUS));
	}
	spin_unlock_irqrestore(&musb->lock, flags);
	return ret;
}

static int gta8_musb_init(struct musb *musb)
{
	musb->xceiv = devm_usb_get_phy(musb->controller, USB_PHY_TYPE_USB2);
	if (IS_ERR(musb->xceiv)) {
		if (PTR_ERR(musb->xceiv) == -ENXIO || PTR_ERR(musb->xceiv) == -ENODEV)
			return -EPROBE_DEFER;
		dev_err(musb->controller, "gta8-usb: no transceiver (%ld)\n", PTR_ERR(musb->xceiv));
		return PTR_ERR(musb->xceiv);
	}
	dev_info(musb->controller, "gta8-usb: dma intr status before quiet 0x%08x\n",
		 readl(musb->mregs + SPRD_DMA_INTR_MASK_STATUS));
	gta8_dma_quiet(musb->mregs);
	gta8_nodes = dma_alloc_coherent(musb->controller, 32 * 16, &gta8_nodes_dma, GFP_KERNEL);
	if (!gta8_nodes)
		dev_warn(musb->controller, "gta8-usb: no memory for dma nodes, rx will not work\n");
	gta8_tx_bounce = dma_alloc_coherent(musb->controller, 16 * GTA8_TX_BOUNCE, &gta8_tx_bounce_dma, GFP_KERNEL);
	if (!gta8_tx_bounce)
		dev_warn(musb->controller, "gta8-usb: no bounce buffer, tx by CPU\n");
	musb->isr = gta8_musb_interrupt;
	gta8_dbg_musb = musb;
	schedule_delayed_work(&gta8_dbg_work, 75 * HZ);
	schedule_delayed_work(&gta8_role_work, HZ);
	schedule_delayed_work(&gta8_dbg_work2, 200 * HZ);
	/* start disconnected: the old kernel left SOFTCONN on; the gadget core sets it when a function binds */
	musb_writeb(musb->mregs, MUSB_POWER, musb_readb(musb->mregs, MUSB_POWER) & ~MUSB_POWER_SOFTCONN);
	dev_info(musb->controller, "gta8-usb: musb init, devctl 0x%02x power 0x%02x\n",
		 musb_readb(musb->mregs, MUSB_DEVCTL), musb_readb(musb->mregs, MUSB_POWER));
	return 0;
}

/* Unisoc quirk (Samsung 4.14 musb_core.c musb_dma_forceoff/forceon, "lost 4 bytes" workaround):
 * pause the controller's own DMA engine while the CPU touches a FIFO. */
#define SPRD_DMA_PAUSE		0x1000
static void gta8_dma_pause(void __iomem *m)
{
	int cnt = 262144;

	__raw_writel(0x1, m + SPRD_DMA_PAUSE);
	while (!(__raw_readl(m + SPRD_DMA_PAUSE) & 0x10000) && cnt-- > 0)
		cpu_relax();
}

static void gta8_read_fifo(struct musb_hw_ep *hw_ep, u16 len, u8 *dst)
{
	void __iomem *m = hw_ep->musb->mregs, *fifo = hw_ep->fifo;
	u16 index = 0;

	u16 csr0 = 0, csr1 = 0;

	if (!len)
		return;
	gta8_dma_pause(m);
	if (hw_ep->epnum) {
		void __iomem *rxcsr = m + 0x100 + 0x10 * hw_ep->epnum + MUSB_RXCSR;

		csr0 = readw(rxcsr);
		if (csr0 & (MUSB_RXCSR_DMAMODE | MUSB_RXCSR_DMAENAB | MUSB_RXCSR_AUTOCLEAR)) {
			/* keep RXPKTRDY (write 0 clears it), write-1 the W0C status bits */
			writew((csr0 & ~(MUSB_RXCSR_DMAMODE | MUSB_RXCSR_DMAENAB | MUSB_RXCSR_AUTOCLEAR)) |
			       MUSB_RXCSR_P_WZC_BITS, rxcsr);
		}
		csr1 = readw(rxcsr);
	}
	if (!((unsigned long)dst & 3)) {
		if (len >= 4) {
			ioread32_rep(fifo, dst, len >> 2);
			index = len & ~3;
		}
		if (len & 2) {
			*(u16 *)&dst[index] = __raw_readw(fifo);
			index += 2;
		}
		if (len & 1)
			dst[index] = __raw_readb(fifo);
	} else if (!((unsigned long)dst & 1)) {
		if (len >= 2) {
			ioread16_rep(fifo, dst, len >> 1);
			index = len & ~1;
		}
		if (len & 1)
			dst[index] = __raw_readb(fifo);
	} else {
		ioread8_rep(fifo, dst, len);
	}
	__raw_writel(0x0, m + SPRD_DMA_PAUSE);
	if (hw_ep->epnum && len > 32) {
		static int n;

		if (n++ < 10)
			pr_info("gta8-usb: rx ep%d len %u rxcsr 0x%04x->0x%04x: %*ph\n", hw_ep->epnum, len, csr0, csr1, 24, dst);
	}
}

static void gta8_write_fifo(struct musb_hw_ep *hw_ep, u16 len, const u8 *src)
{
	void __iomem *m = hw_ep->musb->mregs, *fifo = hw_ep->fifo;
	u16 index = 0;

	if (!len)
		return;
	gta8_dma_pause(m);
	if (!((unsigned long)src & 3)) {
		if (len >= 4) {
			iowrite32_rep(fifo, src, len >> 2);
			index = len & ~3;
		}
		if (len & 2) {
			__raw_writew(*(u16 *)&src[index], fifo);
			index += 2;
		}
		if (len & 1)
			__raw_writeb(src[index], fifo);
	} else if (!((unsigned long)src & 1)) {
		if (len >= 2) {
			iowrite16_rep(fifo, src, len >> 1);
			index = len & ~1;
		}
		if (len & 1)
			__raw_writeb(src[index], fifo);
	} else {
		iowrite8_rep(fifo, src, len);
	}
	__raw_writel(0x0, m + SPRD_DMA_PAUSE);
}

/* unbind (usb-mode): the controller is stopped and its irqs are masked, but still mapped. Leave nothing behind for
 * the next bind: our works, the DMA channels and all static state. */
static int gta8_musb_exit(struct musb *musb)
{
	/* musb_remove cancels irq_work before it stops the host; a disconnect after that queues it again */
	if (musb->is_initialized) {
		synchronize_irq(musb->nIrq);
		cancel_delayed_work_sync(&musb->irq_work);
	}
	cancel_delayed_work_sync(&gta8_dbg_work);
	cancel_delayed_work_sync(&gta8_dbg_work2);
	cancel_delayed_work_sync(&gta8_role_work);
	gta8_dma_quiet(musb->mregs);
#if GTA8_HOST
	if (gta8_host)
		musb_writeb(musb->mregs, MUSB_OTG_EXT_CSR,
			    musb_readb(musb->mregs, MUSB_OTG_EXT_CSR) & ~(MUSB_HOST_FORCE_EN | MUSB_TX_CMPL_MODE));
	memset(gta8_hrx, 0, sizeof(gta8_hrx));
	gta8_hrx_eps = 0;
	gta8_role_cycles_done = 0;
#endif
	memset(gta8_rx, 0, sizeof(gta8_rx));
	gta8_rx_dma_eps = 0;
	memset(gta8_tx, 0, sizeof(gta8_tx));
	gta8_tx_dma_eps = 0;
	gta8_role_ticks = 0;
	memset(gta8_role_last, 0, sizeof(gta8_role_last));
	gta8_dbg_musb = NULL;
	if (gta8_nodes)
		dma_free_coherent(musb->controller, 32 * 16, gta8_nodes, gta8_nodes_dma);
	gta8_nodes = NULL;
	if (gta8_tx_bounce)
		dma_free_coherent(musb->controller, 16 * GTA8_TX_BOUNCE, gta8_tx_bounce, gta8_tx_bounce_dma);
	gta8_tx_bounce = NULL;
	return 0;
}

static const struct musb_platform_ops gta8_musb_ops = {
	.init		= gta8_musb_init,
	.exit		= gta8_musb_exit,
	.read_fifo	= gta8_read_fifo,
	.rx_start	= gta8_rx_start,
	.rx_abort	= gta8_rx_abort,
	.tx_start	= gta8_tx_start,
	.tx_abort	= gta8_tx_abort,
	.write_fifo	= gta8_write_fifo,
#if GTA8_HOST
	.enable		= gta8_musb_enable,
	.host_rx_start	= gta8_host_rx_start,
	.host_rx_abort	= gta8_host_rx_abort,
#endif
};

static struct musb_hdrc_platform_data gta8_musb_pdata = {
	.mode		= MUSB_PERIPHERAL,
	.config		= &gta8_musb_config,
	.platform_ops	= &gta8_musb_ops,
};

static int gta8_musb_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct gta8_musb *g;
	int ret;

	g = devm_kzalloc(dev, sizeof(*g), GFP_KERNEL);
	if (!g)
		return -ENOMEM;
	g->aon = devm_ioremap(dev, AON_APB_BASE, 0x1000);
	gta8_dbg_aon = g->aon;
	g->g2 = devm_ioremap(dev, ANA_G2_BASE, 0x1000);
	gta8_dbg_g2 = g->g2;
	g->adi = devm_ioremap(dev, ADI_BASE, 0x40000);
	if (!g->aon || !g->g2 || !g->adi)
		return -ENOMEM;
#if GTA8_HOST
	gta8_host = gta8_mode && sysfs_streq(gta8_mode, "host");
	{
		static bool nb_on;	/* once: it does nothing until we changed the Type-C mode */

		if (!nb_on)
			register_reboot_notifier(&gta8_tc_reboot_nb);
		nb_on = true;
	}
	if (gta8_host) {
		/* SGM41542 OTG boost (CHG=1), found by its regulator name. No vbus-supply in the DT on purpose:
		 * fw_devlink would make even laptop mode wait for the charger chip (review, Dec 22). */
		g->vbus = devm_regulator_get_optional(dev, "sgm41542-otg-vbus");
		if (IS_ERR(g->vbus)) {
			if (PTR_ERR(g->vbus) == -EPROBE_DEFER)
				return -EPROBE_DEFER;
			dev_warn(dev, "gta8-usb: host: no vbus-supply (%ld) - only a self-powered hub will work\n",
				 PTR_ERR(g->vbus));
			g->vbus = NULL;
		}
		INIT_DELAYED_WORK(&g->vbus_work, gta8_vbus_fn);
		INIT_DELAYED_WORK(&g->vbus_watch, gta8_vbus_watch_fn);
		gta8_g = g;
		dev_info(dev, "gta8-usb: HOST mode (gta8_musb.mode=host) role_cycle %u retries %u typec log %d mode '%s'\n",
			 gta8_role_cycle, gta8_role_retries, gta8_typec, gta8_typec_mode);
	}
#endif

	gta8_usb_power_on(dev, g);

	g->nop = usb_phy_generic_register();
	if (IS_ERR(g->nop)) {
		ret = PTR_ERR(g->nop);
		goto err_host;
	}

	g->musb = platform_device_alloc("musb-hdrc", PLATFORM_DEVID_AUTO);
	if (!g->musb) {
		ret = -ENOMEM;
		goto err_nop;
	}
	g->musb->dev.parent = dev;
	g->musb->dev.dma_mask = &g->musb->dev.coherent_dma_mask;
	g->musb->dev.coherent_dma_mask = DMA_BIT_MASK(32);
	platform_device_set_of_node_from_dev(g->musb, dev);
	platform_set_drvdata(pdev, g);

	ret = platform_device_add_resources(g->musb, pdev->resource, pdev->num_resources);
#if GTA8_HOST
	if (!ret && gta8_host) {
		struct musb_hdrc_platform_data hp = gta8_musb_pdata;

		hp.mode = MUSB_HOST;
		hp.config = &gta8_musb_host_config;
		hp.power = 250;		/* x2 mA = 500 mA budget for the root port */
		ret = platform_device_add_data(g->musb, &hp, sizeof(hp));
	} else
#endif
	if (!ret)
		ret = platform_device_add_data(g->musb, &gta8_musb_pdata, sizeof(gta8_musb_pdata));
	if (!ret)
		ret = platform_device_add(g->musb);
	if (ret) {
		platform_device_put(g->musb);
		goto err_nop;
	}
	dev_info(dev, "gta8-usb: musb-hdrc child added\n");
#if GTA8_HOST
	if (gta8_host && g->vbus)
		schedule_delayed_work(gta8_tc_auto ? &g->vbus_watch : &g->vbus_work, HZ);
#endif
	return 0;

err_nop:
	usb_phy_generic_unregister(g->nop);
err_host:
#if GTA8_HOST
	if (gta8_host) {
		gta8_tc_restore();
		gta8_g = NULL;
	}
#endif
	return ret;
}

static void gta8_musb_remove(struct platform_device *pdev)
{
	struct gta8_musb *g = platform_get_drvdata(pdev);

	cancel_delayed_work_sync(&gta8_role_work);	/* it uses gta8_g */
#if GTA8_HOST
	if (gta8_host) {
		mutex_lock(&gta8_pd_lock);
		cancel_delayed_work_sync(&g->vbus_watch);	/* first: it queues vbus_work */
		cancel_delayed_work_sync(&g->vbus_work);
		gta8_g = NULL;
		mutex_unlock(&gta8_pd_lock);
		if (g->vbus_on)
			regulator_disable(g->vbus);
		gta8_tc_restore();
	}
#endif
	platform_device_unregister(g->musb);
	usb_phy_generic_unregister(g->nop);
}

/*
 * Dec 20 (cold-start audit): kexec runs device_shutdown, not remove. Without this the
 * Unisoc RX DMA and the musb irqs stay live into the next kernel, which may already be
 * using the memory our DMA nodes point at. Quiet everything the next probe would quiet.
 */
static void gta8_musb_shutdown(struct platform_device *pdev)
{
	struct musb *m = gta8_dbg_musb;
	unsigned long flags;

	gta8_shut = true;
	cancel_delayed_work_sync(&gta8_dbg_work);
	cancel_delayed_work_sync(&gta8_dbg_work2);
	cancel_delayed_work_sync(&gta8_role_work);
#if GTA8_HOST
	{
		struct gta8_musb *g = platform_get_drvdata(pdev);

		if (gta8_host && g) {
			cancel_delayed_work_sync(&g->vbus_watch);
			cancel_delayed_work_sync(&g->vbus_work);
		}
	}
#endif
	if (!m)
		return;
	/* irq handler holds musb->lock and may run on another CPU until machine_shutdown */
	spin_lock_irqsave(&m->lock, flags);
	musb_writeb(m->mregs, MUSB_POWER, musb_readb(m->mregs, MUSB_POWER) & ~MUSB_POWER_SOFTCONN);
	musb_writeb(m->mregs, MUSB_INTRUSBE, 0);
	musb_writew(m->mregs, MUSB_INTRTXE, 0);
	musb_writew(m->mregs, MUSB_INTRRXE, 0);
	gta8_dma_quiet(m->mregs);
	spin_unlock_irqrestore(&m->lock, flags);
	disable_irq(m->nIrq);	/* waits for a handler already running */
	gta8_dma_quiet(m->mregs);
	dev_info(&pdev->dev, "gta8-usb: shutdown: softconn off, irqs + dma quiet\n");
}

static const struct of_device_id gta8_musb_of_match[] = {
	{ .compatible = "samsung,gta8-musb" },
	{ }
};
MODULE_DEVICE_TABLE(of, gta8_musb_of_match);

static struct platform_driver gta8_musb_driver = {
	.probe	= gta8_musb_probe,
	.remove	= gta8_musb_remove,
	.shutdown = gta8_musb_shutdown,
	.driver	= {
		.name = "gta8-musb",
		.of_match_table = gta8_musb_of_match,
	},
};
module_platform_driver(gta8_musb_driver);

MODULE_DESCRIPTION("Galaxy Tab A8 (UMS512) MUSB glue, gadget only");
MODULE_LICENSE("GPL");
