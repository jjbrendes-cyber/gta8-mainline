// SPDX-License-Identifier: GPL-2.0
/*
 * gta8-ap-i2s.c - minimal ASoC CPU DAI + PCM (DMA) for the UMS512 AP I2S0 at 0x70c00000,
 * Samsung Galaxy Tab A8 (SM-X200). Playback only, I2S master, 48 kHz, S16_LE stereo
 * (one 32-bit FIFO word = L16|R16, as the vendor driver does with byte_per_chan = 16 bit).
 *
 * DRAFT (Dec 18 2026, compile-only, NOT run on hardware). Route 3 of sound/NOTES.md.
 * Mainline 7.3.9 has no driver for this block. Minimum port of the vendor driver
 * ~/code/kernel-gta8/sound/soc/sprd/dai/i2s/i2s.c (refs "i2s.c:N") plus the sharkl5pro glue in
 * sound/soc/sprd/include/sprd-audio-agcp.h ("agcp.h:N"). The DMA side follows mainline
 * sound/soc/sprd/sprd-pcm-dma.c (sprd-dma link-list "cyclic" sg), but with ONE DMA channel carrying
 * interleaved stereo (sprd-pcm-dma splits the buffer per channel for the VBC, unusable here).
 *
 * Pad mux: the I2S0 signals only reach the amp pads if the AON pinctrl global field IIS_INFx_SYS_SEL
 * (0x3245000C) selects ap_iis0. The amp pad is INF1: the vendor HAL selects "soc iis1 -> vbc_iism0_1"
 * (INF1 = 0x0f, VBC I2S master 0, 16 bit) every time the speakers play (logs/last_kmsg-kexec-test1.txt:9055-9056,
 * vbc-codec.c:2936-2985 sys_iis_sel_put), and step 0 on UT read 0x3245000C = 0x004393c0 (INF1 = 0xf).
 * Value for ap_iis0 = 0x00 (live.dts:3655 ap-iis0-3, defined only for INF3, so 0x00 on INF1 is the
 * same encoding by assumption). 0x32450030 bit 20 (VBC_IIS_INF_SYS_SEL) only steers VBC iis2 to pad/USB
 * (vbc-codec.c:3356-3376) and is never touched by the HAL in that log -> leave it alone.
 * Default here = LOG ONLY (pad_sel=-1, pad_inf=1). Proposed test value: pad_sel=0.
 */
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/dma/sprd-dma.h>
#include <linux/dmaengine.h>
#include <linux/io.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/scatterlist.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>

/* Registers, i2s.c:52-72 */
#define IIS_TXD		0x00
#define IIS_CLKD	0x04
#define IIS_CTRL0	0x08
#define IIS_CTRL1	0x0c
#define IIS_CTRL3	0x14
#define IIS_CTRL4	0x38	/* i2s.c:66 */
#define IIS_INT_IEN	0x18
#define IIS_INT_CLR	0x1c
#define IIS_STS1	0x28
#define IIS_CTRL5	0x40
#define IIS_CLKML	0x50
#define IIS_CLKMH	0x54
#define IIS_CLKNL	0x58
#define IIS_CLKNH	0x5c

/* CTRL0 fields, i2s.c:448-556 + :709-721 */
#define CTRL0_PCM		BIT(15)	/* :454 bus_type PCM (0 = I2S) */
#define CTRL0_DMA_EN		BIT(14)	/* :712 */
#define CTRL0_CLK_INV		BIT(11)	/* :527 */
#define CTRL0_LRCK_INV		BIT(10)	/* :517 */
#define CTRL0_SYNC		BIT(9)	/* :507 */
#define CTRL0_BUSMODE		BIT(8)	/* :537 i2s_bus_mode: 1 = "COMPATIBLE" (i2s.h I2S_COMPATIBLE), 0 = MSB-justified */
#define CTRL0_RTX_MASK		GENMASK(7, 6)	/* :494 */
#define CTRL0_RTX_TX		(2 << 6)	/* i2s.h I2S_TX_MODE */
#define CTRL0_BPCH_MASK		GENMASK(5, 4)	/* :461 0 8b, 1 16b, 2 32b */
#define CTRL0_SLAVE		BIT(3)	/* :474 (0 = master) */
#define CTRL0_LSB		BIT(2)	/* :484 */

#define I2S_FIFO_DEPTH	32	/* sprd-i2s.h:19 */
#define I2S_TX_WM	12	/* i2s.c:165 def_i2s_config.tx_watermark */
#define I2S_RX_WM	20	/* i2s.c:166 */
/* DMA fragment = (FIFO_DEPTH - tx_wm) words * 4 bytes, sprd-dmaengine-pcm.c:900-902 */
#define I2S_FRAG_BYTES	((I2S_FIFO_DEPTH - I2S_TX_WM) * 4)

/* AP APB (syscon 0x71000000) soft reset, agcp.h:415-421 + :506-526; SC set/clr aliases +0x1000/+0x2000 */
#define AP_APB_RST		0x4
#define AP_APB_IIS0_RST		BIT(1)
#define SPRD_REG_SET		0x1000
#define SPRD_REG_CLR		0x2000

/* AON pinctrl globals, pinctrl-sprd-sharkl5Pro.c:45-52, :99 (vendor tree) */
#define PIN_BASE		0x32450000
#define PIN_IIS_SYS_SEL		0x0c	/* reg 3: INF0 3:0, INF1 9:6, INF2 14:11, INF3 18:15, INF4 22:19 */
#define PIN_VBC_SEL		0x30	/* reg 12 bit 20 VBC_IIS_INF_SYS_SEL */
static const u8 pin_inf_shift[5] = { 0, 6, 11, 15, 19 };

#define GTA8_PERIODS_MAX	32
#define GTA8_LL_NODE		64	/* sprd-pcm-dma.c:17 SPRD_PCM_DMA_LINKLIST_SIZE */
#define GTA8_BUF_MAX		(64 * 1024)

static int pad_sel = -1;
module_param(pad_sel, int, 0444);
MODULE_PARM_DESC(pad_sel, "IIS_INFx_SYS_SEL value to write at probe (-1 = log only, default; 0 = ap_iis0 = proposed)");
static unsigned int pad_inf = 1;
module_param(pad_inf, uint, 0444);
MODULE_PARM_DESC(pad_inf, "Which IIS_INFx field pad_sel goes to (0..4, default 1 = amp pad, vendor vbc_iism0_1)");
static int bus_mode = -1;
module_param(bus_mode, int, 0644);
MODULE_PARM_DESC(bus_mode, "CTRL0 bit 8: -1 auto from DAI format (I2S -> 1), 0 or 1 force");
static bool lrck_inv;
module_param(lrck_inv, bool, 0644);
MODULE_PARM_DESC(lrck_inv, "Invert LRCK (CTRL0 bit 10) if left/right come out swapped");

struct gta8_i2s {
	struct device *dev;
	void __iomem *base;
	phys_addr_t phys;
	struct clk *clk_eb, *clk_iis, *clk_src;
	struct regmap *apb;
	void __iomem *pin;
	u32 pin_orig;
	bool pin_written;
	spinlock_t lock;
	bool busmode_i2s;

	/* playback DMA */
	struct dma_chan *chan;
	dma_cookie_t cookie;
	void *ll_virt;
	dma_addr_t ll_phys;
	struct scatterlist sg[GTA8_PERIODS_MAX];
	unsigned int nsg;
	struct snd_pcm_substream *ss;
};

static void i2s_update(struct gta8_i2s *p, u32 reg, u32 mask, u32 val)
{
	unsigned long flags;
	u32 v;

	spin_lock_irqsave(&p->lock, flags);	/* i2s.c:199-211 */
	v = readl_relaxed(p->base + reg);
	writel_relaxed((v & ~mask) | (val & mask), p->base + reg);
	spin_unlock_irqrestore(&p->lock, flags);
}

static void i2s_soft_reset(struct gta8_i2s *p)
{
	if (!p->apb)
		return;
	regmap_write(p->apb, AP_APB_RST + SPRD_REG_SET, AP_APB_IIS0_RST);	/* agcp.h:512 */
	udelay(10);
	regmap_write(p->apb, AP_APB_RST + SPRD_REG_CLR, AP_APB_IIS0_RST);
}

/* ---------------- CPU DAI ---------------- */

static int gta8_i2s_startup(struct snd_pcm_substream *ss, struct snd_soc_dai *dai)
{
	struct gta8_i2s *p = snd_soc_dai_get_drvdata(dai);
	u32 ctrl0;
	int ret;

	ret = clk_prepare_enable(p->clk_eb);	/* iis0-eb, agcp.h:429-445 arch_audio_i2s_enable */
	if (ret)
		return ret;
	/* i2s.c:234-260: 48k family uses clk_twpll_153m6 as parent and source = parent rate */
	ret = clk_set_parent(p->clk_iis, p->clk_src);
	if (!ret)
		ret = clk_set_rate(p->clk_iis, clk_get_rate(p->clk_src));
	if (!ret)
		ret = clk_prepare_enable(p->clk_iis);
	if (ret) {
		clk_disable_unprepare(p->clk_eb);
		return ret;
	}
	i2s_soft_reset(p);		/* i2s.c:737-764 i2s_open order: enable, reset, dma off, config */
	i2s_update(p, IIS_CTRL0, CTRL0_DMA_EN, 0);

	/* i2s.c:675-707 i2s_config_apply with def_i2s_config (i2s.c:152-167) but master + TX only */
	ctrl0 = CTRL0_RTX_TX | (1 << 4);	/* I2S bus, master, 16 bit/chan, MSB first, LRCK sync */
	if (bus_mode >= 0 ? bus_mode : p->busmode_i2s)
		ctrl0 |= CTRL0_BUSMODE;
	if (lrck_inv)
		ctrl0 |= CTRL0_LRCK_INV;
	i2s_update(p, IIS_CTRL0, CTRL0_PCM | CTRL0_CLK_INV | CTRL0_LRCK_INV | CTRL0_SYNC |
		   CTRL0_BUSMODE | CTRL0_RTX_MASK | CTRL0_BPCH_MASK | CTRL0_SLAVE | CTRL0_LSB, ctrl0);
	/* watermarks i2s.c:583-613: CTRL3 rx = full | (depth-full)<<8 ; CTRL4 tx = empty<<8 | (depth-empty) */
	i2s_update(p, IIS_CTRL3, 0x1f1f, I2S_RX_WM | ((I2S_FIFO_DEPTH - I2S_RX_WM) << 8));
	i2s_update(p, IIS_CTRL4, 0x1f1f, (I2S_TX_WM << 8) | (I2S_FIFO_DEPTH - I2S_TX_WM));
	writel_relaxed(0, p->base + IIS_INT_IEN);
	dev_info(p->dev, "startup: CTRL0 %08x src %lu Hz\n", readl_relaxed(p->base + IIS_CTRL0),
		 clk_get_rate(p->clk_src));
	return 0;
}

static void gta8_i2s_shutdown(struct snd_pcm_substream *ss, struct snd_soc_dai *dai)
{
	struct gta8_i2s *p = snd_soc_dai_get_drvdata(dai);

	i2s_update(p, IIS_CTRL0, CTRL0_DMA_EN, 0);
	i2s_soft_reset(p);		/* i2s.c:723-735 i2s_close */
	clk_disable_unprepare(p->clk_iis);
	clk_disable_unprepare(p->clk_eb);
}

static int gta8_i2s_hw_params(struct snd_pcm_substream *ss, struct snd_pcm_hw_params *params,
			      struct snd_soc_dai *dai)
{
	struct gta8_i2s *p = snd_soc_dai_get_drvdata(dai);
	unsigned long src = clk_get_rate(p->clk_src);
	unsigned int bclk = params_rate(params) * 2 * 16;	/* 2 slots x 16 bit, i2s.c:262-264 */
	u32 clkd;

	if (params_format(params) != SNDRV_PCM_FORMAT_S16_LE || params_channels(params) != 2)
		return -EINVAL;
	if (!src || src % (bclk * 2)) {	/* i2s.c:265-266 */
		dev_err(p->dev, "src %lu Hz cannot make bclk %u Hz\n", src, bclk);
		return -EINVAL;
	}
	clkd = src / bclk / 2 - 1;	/* i2s.c:267-268: 153.6 MHz, 48 kHz -> 49 */
	/* plain integer divider: clear the fractional M/N setup (i2s.c:404-417 i2s_clr_clk_m_n) */
	writel_relaxed(0, p->base + IIS_CTRL5);
	writel_relaxed(0, p->base + IIS_CLKNH);
	writel_relaxed(0, p->base + IIS_CLKNL);
	writel_relaxed(0, p->base + IIS_CLKMH);
	writel_relaxed(0, p->base + IIS_CLKML);
	i2s_update(p, IIS_CLKD, 0xffff, clkd);
	dev_info(p->dev, "hw_params %u Hz: bclk %u Hz, CLKD %u\n", params_rate(params), bclk, clkd);
	return 0;
}

static int gta8_i2s_set_fmt(struct snd_soc_dai *dai, unsigned int fmt)
{
	struct gta8_i2s *p = snd_soc_dai_get_drvdata(dai);

	if ((fmt & SND_SOC_DAIFMT_CLOCK_PROVIDER_MASK) != SND_SOC_DAIFMT_BP_FP)
		return -EINVAL;		/* we always drive BCLK/LRCK */
	switch (fmt & SND_SOC_DAIFMT_FORMAT_MASK) {
	case SND_SOC_DAIFMT_I2S:    p->busmode_i2s = true; break;
	case SND_SOC_DAIFMT_LEFT_J: p->busmode_i2s = false; break;
	default: return -EINVAL;
	}
	return 0;
}

static int gta8_i2s_trigger(struct snd_pcm_substream *ss, int cmd, struct snd_soc_dai *dai)
{
	struct gta8_i2s *p = snd_soc_dai_get_drvdata(dai);

	switch (cmd) {	/* i2s.c:867-890 */
	case SNDRV_PCM_TRIGGER_START:
		i2s_update(p, IIS_CTRL0, CTRL0_DMA_EN, CTRL0_DMA_EN);
		return 0;
	case SNDRV_PCM_TRIGGER_STOP:
		i2s_update(p, IIS_CTRL0, CTRL0_DMA_EN, 0);
		return 0;
	}
	return -EINVAL;
}

static const struct snd_soc_dai_ops gta8_i2s_dai_ops = {
	.startup	= gta8_i2s_startup,
	.shutdown	= gta8_i2s_shutdown,
	.hw_params	= gta8_i2s_hw_params,
	.set_fmt	= gta8_i2s_set_fmt,
	.trigger	= gta8_i2s_trigger,
};

static struct snd_soc_dai_driver gta8_i2s_dai = {
	.name = "gta8-ap-i2s0",
	.playback = {
		.stream_name	= "I2S0 Playback",
		.channels_min	= 2,
		.channels_max	= 2,
		.rates		= SNDRV_PCM_RATE_48000,
		.formats	= SNDRV_PCM_FMTBIT_S16_LE,
	},
	.ops = &gta8_i2s_dai_ops,
};

/* ---------------- PCM / DMA (one channel, interleaved) ---------------- */

static const struct snd_pcm_hardware gta8_i2s_pcm_hw = {
	.info = SNDRV_PCM_INFO_MMAP | SNDRV_PCM_INFO_MMAP_VALID | SNDRV_PCM_INFO_INTERLEAVED,
	.formats = SNDRV_PCM_FMTBIT_S16_LE,
	.rates = SNDRV_PCM_RATE_48000,
	.rate_min = 48000,
	.rate_max = 48000,
	.channels_min = 2,
	.channels_max = 2,
	.period_bytes_min = I2S_FRAG_BYTES,
	.period_bytes_max = GTA8_BUF_MAX / 2,
	.periods_min = 2,		/* sprd-dma only links (= loops) with >= 2 sg entries */
	.periods_max = GTA8_PERIODS_MAX,
	.buffer_bytes_max = GTA8_BUF_MAX,
};

static int gta8_pcm_open(struct snd_soc_component *c, struct snd_pcm_substream *ss)
{
	struct gta8_i2s *p = snd_soc_component_get_drvdata(c);
	struct snd_pcm_runtime *rt = ss->runtime;
	int ret;

	if (ss->stream != SNDRV_PCM_STREAM_PLAYBACK)
		return -EINVAL;
	snd_soc_set_runtime_hwparams(ss, &gta8_i2s_pcm_hw);
	ret = snd_pcm_hw_constraint_step(rt, 0, SNDRV_PCM_HW_PARAM_PERIOD_BYTES, I2S_FRAG_BYTES);
	if (!ret)
		ret = snd_pcm_hw_constraint_integer(rt, SNDRV_PCM_HW_PARAM_PERIODS);
	if (ret < 0)
		return ret;

	p->chan = dma_request_chan(p->dev, "tx");
	if (IS_ERR(p->chan)) {
		ret = PTR_ERR(p->chan);
		p->chan = NULL;
		return dev_err_probe(p->dev, ret, "no tx dma channel\n");
	}
	p->ll_virt = dma_alloc_coherent(p->dev, GTA8_PERIODS_MAX * GTA8_LL_NODE, &p->ll_phys, GFP_KERNEL);
	if (!p->ll_virt) {
		dma_release_channel(p->chan);
		p->chan = NULL;
		return -ENOMEM;
	}
	p->ss = ss;
	return 0;
}

static int gta8_pcm_close(struct snd_soc_component *c, struct snd_pcm_substream *ss)
{
	struct gta8_i2s *p = snd_soc_component_get_drvdata(c);

	if (p->chan) {
		dmaengine_terminate_sync(p->chan);
		dma_release_channel(p->chan);
		p->chan = NULL;
	}
	if (p->ll_virt)
		dma_free_coherent(p->dev, GTA8_PERIODS_MAX * GTA8_LL_NODE, p->ll_virt, p->ll_phys);
	p->ll_virt = NULL;
	p->ss = NULL;
	return 0;
}

static int gta8_pcm_hw_params(struct snd_soc_component *c, struct snd_pcm_substream *ss,
			      struct snd_pcm_hw_params *params)
{
	struct gta8_i2s *p = snd_soc_component_get_drvdata(c);
	struct snd_pcm_runtime *rt = ss->runtime;
	size_t period = params_period_bytes(params), total = params_buffer_bytes(params);
	struct dma_slave_config cfg = { };
	unsigned int i;
	int ret;

	p->nsg = total / period;
	if (p->nsg < 2 || p->nsg > GTA8_PERIODS_MAX)
		return -EINVAL;

	cfg.direction = DMA_MEM_TO_DEV;
	cfg.src_addr = rt->dma_addr;
	cfg.dst_addr = p->phys + IIS_TXD;
	cfg.src_addr_width = DMA_SLAVE_BUSWIDTH_4_BYTES;	/* i2s.c:111-119: 4-byte, src step 4, dst fixed */
	cfg.dst_addr_width = DMA_SLAVE_BUSWIDTH_4_BYTES;
	cfg.src_maxburst = I2S_FRAG_BYTES;			/* sprd-dma: fragment + block length in bytes */
	ret = dmaengine_slave_config(p->chan, &cfg);
	if (ret)
		return ret;

	sg_init_table(p->sg, p->nsg);
	for (i = 0; i < p->nsg; i++) {
		sg_dma_address(&p->sg[i]) = rt->dma_addr + i * period;
		sg_dma_len(&p->sg[i]) = period;
	}
	dev_info(p->dev, "pcm: %u periods x %zu bytes, buffer %pad, fifo %pa\n",
		 p->nsg, period, &rt->dma_addr, &cfg.dst_addr);
	return 0;
}

static int gta8_pcm_hw_free(struct snd_soc_component *c, struct snd_pcm_substream *ss)
{
	struct gta8_i2s *p = snd_soc_component_get_drvdata(c);

	if (p->chan)
		dmaengine_synchronize(p->chan);
	return 0;
}

static void gta8_pcm_dma_done(void *arg)
{
	struct gta8_i2s *p = arg;

	if (p->ss)
		snd_pcm_period_elapsed(p->ss);
}

static int gta8_pcm_trigger(struct snd_soc_component *c, struct snd_pcm_substream *ss, int cmd)
{
	struct gta8_i2s *p = snd_soc_component_get_drvdata(c);
	struct sprd_dma_linklist link = { };
	struct dma_async_tx_descriptor *desc;
	unsigned long flags;

	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
		/* sprd-pcm-dma.c:272-290: link-list in our coherent buffer, one interrupt per sg entry */
		link.virt_addr = (unsigned long)p->ll_virt;
		link.phy_addr = p->ll_phys;
		flags = SPRD_DMA_FLAGS(SPRD_DMA_CHN_MODE_NONE, SPRD_DMA_NO_TRG,
				       SPRD_DMA_FRAG_REQ, SPRD_DMA_TRANS_INT);
		desc = p->chan->device->device_prep_slave_sg(p->chan, p->sg, p->nsg,
							     DMA_MEM_TO_DEV, flags, &link);
		if (!desc)
			return -ENOMEM;
		desc->callback = gta8_pcm_dma_done;
		desc->callback_param = p;
		p->cookie = dmaengine_submit(desc);
		if (dma_submit_error(p->cookie))
			return -EIO;
		dma_async_issue_pending(p->chan);
		return 0;
	case SNDRV_PCM_TRIGGER_STOP:
		dmaengine_terminate_async(p->chan);
		return 0;
	}
	return -EINVAL;
}

static snd_pcm_uframes_t gta8_pcm_pointer(struct snd_soc_component *c, struct snd_pcm_substream *ss)
{
	struct gta8_i2s *p = snd_soc_component_get_drvdata(c);
	struct snd_pcm_runtime *rt = ss->runtime;
	struct dma_tx_state st = { };
	size_t pos = 0, bytes = frames_to_bytes(rt, rt->buffer_size);

	/* sprd-dma reports the current source ADDRESS as "residue" (sprd-dma.c tx_status, sprd-pcm-dma.c:390-400) */
	dmaengine_tx_status(p->chan, p->cookie, &st);
	if (st.residue >= rt->dma_addr && st.residue < rt->dma_addr + bytes)
		pos = st.residue - rt->dma_addr;
	return bytes_to_frames(rt, pos);
}

static int gta8_pcm_construct(struct snd_soc_component *c, struct snd_soc_pcm_runtime *rtd)
{
	snd_pcm_set_managed_buffer_all(rtd->pcm, SNDRV_DMA_TYPE_DEV, c->dev, GTA8_BUF_MAX, GTA8_BUF_MAX);
	return 0;
}

static const struct snd_soc_component_driver gta8_i2s_component = {
	.name		= "gta8-ap-i2s",
	.open		= gta8_pcm_open,
	.close		= gta8_pcm_close,
	.hw_params	= gta8_pcm_hw_params,
	.hw_free	= gta8_pcm_hw_free,
	.trigger	= gta8_pcm_trigger,
	.pointer	= gta8_pcm_pointer,
	.pcm_new	= gta8_pcm_construct,
};

/* ---------------- pad mux (log only by default) ---------------- */

static void gta8_i2s_pinmux(struct gta8_i2s *p)
{
	u32 v, vbc, shift;

	p->pin = devm_ioremap(p->dev, PIN_BASE, 0x40);	/* not requested: shared with any pinctrl driver */
	if (!p->pin)
		return;
	v = readl(p->pin + PIN_IIS_SYS_SEL);
	vbc = readl(p->pin + PIN_VBC_SEL);
	p->pin_orig = v;
	dev_info(p->dev, "pinmux 0x3245000c = %08x (INF0 %x INF1 %x INF2 %x INF3 %x INF4 %x), 0x32450030 bit20 = %u\n",
		 v, v & 0xf, (v >> 6) & 0xf, (v >> 11) & 0xf, (v >> 15) & 0xf, (v >> 19) & 0xf,
		 (vbc >> 20) & 1);
	if (pad_sel < 0)
		return;
	if (pad_sel > 15 || pad_inf > 4) {
		dev_err(p->dev, "pad_sel %d / pad_inf %u out of range, not written\n", pad_sel, pad_inf);
		return;
	}
	shift = pin_inf_shift[pad_inf];
	writel((v & ~(0xfu << shift)) | ((u32)pad_sel << shift), p->pin + PIN_IIS_SYS_SEL);
	p->pin_written = true;
	dev_warn(p->dev, "pinmux WRITTEN: INF%u = %x -> 0x3245000c %08x (was %08x)\n",
		 pad_inf, pad_sel, readl(p->pin + PIN_IIS_SYS_SEL), v);
}

static void gta8_i2s_pinmux_restore(struct gta8_i2s *p)
{
	if (p->pin && p->pin_written) {
		writel(p->pin_orig, p->pin + PIN_IIS_SYS_SEL);
		p->pin_written = false;
	}
}

static int gta8_i2s_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct gta8_i2s *p;
	struct resource *res;
	int ret;

	p = devm_kzalloc(dev, sizeof(*p), GFP_KERNEL);
	if (!p)
		return -ENOMEM;
	p->dev = dev;
	p->busmode_i2s = true;
	spin_lock_init(&p->lock);

	p->base = devm_platform_get_and_ioremap_resource(pdev, 0, &res);
	if (IS_ERR(p->base))
		return PTR_ERR(p->base);
	p->phys = res->start;

	p->clk_eb = devm_clk_get(dev, "enable");
	if (IS_ERR(p->clk_eb))
		return dev_err_probe(dev, PTR_ERR(p->clk_eb), "enable clock\n");
	p->clk_iis = devm_clk_get(dev, "iis");
	if (IS_ERR(p->clk_iis))
		return dev_err_probe(dev, PTR_ERR(p->clk_iis), "iis clock\n");
	p->clk_src = devm_clk_get(dev, "source");
	if (IS_ERR(p->clk_src))
		return dev_err_probe(dev, PTR_ERR(p->clk_src), "source clock\n");

	p->apb = syscon_regmap_lookup_by_phandle(dev->of_node, "sprd,syscon-ap-apb");
	if (IS_ERR(p->apb)) {
		dev_warn(dev, "no sprd,syscon-ap-apb: no soft reset\n");
		p->apb = NULL;
	}

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));	/* sprd-dma addresses */
	if (ret)
		return ret;

	gta8_i2s_pinmux(p);
	platform_set_drvdata(pdev, p);

	ret = devm_snd_soc_register_component(dev, &gta8_i2s_component, &gta8_i2s_dai, 1);
	if (ret)
		return ret;
	dev_info(dev, "AP I2S0 at %pa, pad_sel %d (INF%u)\n", &p->phys, pad_sel, pad_inf);
	return 0;
}

static void gta8_i2s_remove(struct platform_device *pdev)
{
	gta8_i2s_pinmux_restore(platform_get_drvdata(pdev));
}

static void gta8_i2s_shutdown_pdev(struct platform_device *pdev)
{
	struct gta8_i2s *p = platform_get_drvdata(pdev);

	if (p)
		gta8_i2s_pinmux_restore(p);
}

static const struct of_device_id gta8_i2s_of_match[] = {
	{ .compatible = "samsung,gta8-ap-i2s" },
	{ }
};
MODULE_DEVICE_TABLE(of, gta8_i2s_of_match);

static struct platform_driver gta8_i2s_driver = {
	.driver = {
		.name = "gta8-ap-i2s",
		.of_match_table = gta8_i2s_of_match,
	},
	.probe = gta8_i2s_probe,
	.remove = gta8_i2s_remove,
	.shutdown = gta8_i2s_shutdown_pdev,
};
module_platform_driver(gta8_i2s_driver);

MODULE_DESCRIPTION("Galaxy Tab A8 AP I2S0 CPU DAI + DMA PCM (draft)");
MODULE_LICENSE("GPL");
