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
 */
#include <linux/delay.h>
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

	if (!ep || ep > 15 || !gta8_nodes || r->length > 0xfffc)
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
		return;
	}
	req->request.actual = rem <= x->len ? x->len - rem : 0;
	if (gta8_rx_done_cnt++ < 8)
		pr_info("gta8-usb: rx dma ep%d done: len %u rem %u -> %u bytes: %*ph\n", ep, x->len, rem,
			req->request.actual, 16, req->request.buf);
	musb_g_giveback(mep, &req->request, 0);
	req = next_request(mep);
	if (req && mep->desc)
		gta8_rx_start(musb, mep, req);
}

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
			gta8_rx_done(musb, n - 15);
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
		ret = musb_interrupt(musb);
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
	musb->xceiv = devm_usb_get_phy(musb->controller->parent, USB_PHY_TYPE_USB2);
	if (IS_ERR(musb->xceiv)) {
		if (PTR_ERR(musb->xceiv) == -ENXIO || PTR_ERR(musb->xceiv) == -ENODEV)
			return -EPROBE_DEFER;
		dev_err(musb->controller, "gta8-usb: no transceiver (%ld)\n", PTR_ERR(musb->xceiv));
		return PTR_ERR(musb->xceiv);
	}
	dev_info(musb->controller, "gta8-usb: dma intr status before quiet 0x%08x\n",
		 readl(musb->mregs + SPRD_DMA_INTR_MASK_STATUS));
	gta8_dma_quiet(musb->mregs);
	gta8_nodes = dma_alloc_coherent(musb->controller, 16 * 16, &gta8_nodes_dma, GFP_KERNEL);
	if (!gta8_nodes)
		dev_warn(musb->controller, "gta8-usb: no memory for dma nodes, rx will not work\n");
	musb->isr = gta8_musb_interrupt;
	gta8_dbg_musb = musb;
	schedule_delayed_work(&gta8_dbg_work, 75 * HZ);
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

static int gta8_musb_exit(struct musb *musb)
{
	return 0;
}

static const struct musb_platform_ops gta8_musb_ops = {
	.init		= gta8_musb_init,
	.exit		= gta8_musb_exit,
	.read_fifo	= gta8_read_fifo,
	.rx_start	= gta8_rx_start,
	.write_fifo	= gta8_write_fifo,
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
	g->g2 = devm_ioremap(dev, ANA_G2_BASE, 0x1000);
	g->adi = devm_ioremap(dev, ADI_BASE, 0x40000);
	if (!g->aon || !g->g2 || !g->adi)
		return -ENOMEM;

	gta8_usb_power_on(dev, g);

	g->nop = usb_phy_generic_register();
	if (IS_ERR(g->nop))
		return PTR_ERR(g->nop);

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
	if (!ret)
		ret = platform_device_add_data(g->musb, &gta8_musb_pdata, sizeof(gta8_musb_pdata));
	if (!ret)
		ret = platform_device_add(g->musb);
	if (ret) {
		platform_device_put(g->musb);
		goto err_nop;
	}
	dev_info(dev, "gta8-usb: musb-hdrc child added\n");
	return 0;

err_nop:
	usb_phy_generic_unregister(g->nop);
	return ret;
}

static void gta8_musb_remove(struct platform_device *pdev)
{
	struct gta8_musb *g = platform_get_drvdata(pdev);

	platform_device_unregister(g->musb);
	usb_phy_generic_unregister(g->nop);
}

static const struct of_device_id gta8_musb_of_match[] = {
	{ .compatible = "samsung,gta8-musb" },
	{ }
};
MODULE_DEVICE_TABLE(of, gta8_musb_of_match);

static struct platform_driver gta8_musb_driver = {
	.probe	= gta8_musb_probe,
	.remove	= gta8_musb_remove,
	.driver	= {
		.name = "gta8-musb",
		.of_match_table = gta8_musb_of_match,
	},
};
module_platform_driver(gta8_musb_driver);

MODULE_DESCRIPTION("Galaxy Tab A8 (UMS512) MUSB glue, gadget only");
MODULE_LICENSE("GPL");
