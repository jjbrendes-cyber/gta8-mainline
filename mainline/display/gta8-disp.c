// SPDX-License-Identifier: GPL-2.0
/*
 * Galaxy Tab A8 (UMS512) display bring-up, first stage: program the DPU (r4p0), DSI host (dsi_ctrl r1p0),
 * D-PHY (megacores sharkl5) and the HX83102E panel directly, scanning out the reserved logo buffer at
 * 0x9e000000 (1200x1920 XRGB8888). A "simple-framebuffer" DT node over the same memory gives Linux a
 * framebuffer/console. Values: scripts/mainline/display/PORT-DIFF.md + display-live-regs.txt (live 4.14 state).
 * A proper DRM driver comes later; this proves the hardware path.
 */
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include "gta8_panel_init.h"

#define AP_AHB	0x20100000
#define AP_CLK	0x20200000
#define DPU	0x20300000
#define DSI	0x20400000
#define PMU	0x327e0000
#define G1PLL	0x323a0000
#define FB_PA	0x9e000000

static void __iomem *ahb, *clk, *dpu, *dsi, *pmu, *g1;

static void rmw(void __iomem *a, u32 mask, u32 val)
{
	writel((readl(a) & ~mask) | (val & mask), a);
}

/* ---- D-PHY test interface (DSI 0xF0/0xF4) ---- */
static void phy_w(u8 reg, u8 val)
{
	rmw(dsi + 0xf4, BIT(16), BIT(16));
	rmw(dsi + 0xf4, 0xff, reg);
	rmw(dsi + 0xf0, BIT(1), BIT(1));
	rmw(dsi + 0xf0, BIT(1), 0);
	rmw(dsi + 0xf4, BIT(16), 0);
	rmw(dsi + 0xf4, 0xff, val);
	rmw(dsi + 0xf0, BIT(1), BIT(1));
	rmw(dsi + 0xf0, BIT(1), 0);
}

static int phy_init(void)
{
	static const u8 pll[][2] = {	/* 997 MHz lane rate, PORT-DIFF 3.2; 0x06 last */
		{0x02, 0xe0}, {0x03, 0x03}, {0x04, 0xc8}, {0x07, 0x00}, {0x08, 0x0f}, {0x09, 0xb1},
		{0x0a, 0x3b}, {0x0b, 0x12}, {0x0c, 0x00}, {0x0d, 0x00}, {0x0e, 0x10}, {0x0f, 0x01},
		{0x06, 0x4c}, {0x25, 0x05},
	};
	/* timing: REQUEST 23/23, PREPARE 16/16, ZERO 77/40, TRAIL 30/22 (+sharkl5 trims), EXIT 23/23 (+trims), CLKPOST 26 */
	static const u8 tim[][2] = {
		{0x31, 23}, {0x41, 23}, {0x51, 23}, {0x61, 23}, {0x71, 23}, {0x90, 23}, {0xa0, 23}, {0xb0, 23}, {0xc0, 23}, {0xd0, 23},
		{0x32, 16}, {0x42, 16}, {0x52, 16}, {0x62, 16}, {0x72, 16}, {0x91, 16}, {0xa1, 16}, {0xb1, 16}, {0xc1, 16}, {0xd1, 16},
		{0x33, 77}, {0x43, 40}, {0x53, 40}, {0x63, 40}, {0x73, 40}, {0x92, 77}, {0xa2, 40}, {0xb2, 40}, {0xc2, 40}, {0xd2, 40},
		{0x34, 29}, {0x44, 19}, {0x54, 22}, {0x64, 22}, {0x74, 22}, {0x93, 30}, {0xa3, 22}, {0xb3, 22}, {0xc3, 22}, {0xd3, 22},
		{0x36, 23}, {0x46, 20}, {0x56, 22}, {0x66, 22}, {0x76, 22}, {0x95, 23}, {0xa5, 23}, {0xb5, 23}, {0xc5, 23}, {0xd5, 23},
		{0x35, 26}, {0x94, 26},
	};
	int i;

	rmw(dsi + 0x78, BIT(1), 0);	/* RESET_N */
	rmw(dsi + 0x78, BIT(0), 0);	/* SHUTDOWN */
	rmw(dsi + 0x78, BIT(2), 0);	/* CLK_EN */
	rmw(dsi + 0xf0, BIT(0), 0);
	rmw(dsi + 0xf0, BIT(0), BIT(0));
	rmw(dsi + 0xf0, BIT(0), 0);
	for (i = 0; i < ARRAY_SIZE(pll); i++)
		phy_w(pll[i][0], pll[i][1]);
	for (i = 0; i < ARRAY_SIZE(tim); i++)
		phy_w(tim[i][0], tim[i][1]);
	rmw(dsi + 0x78, BIT(0), BIT(0));
	rmw(dsi + 0x78, BIT(1), BIT(1));
	writel(0x1c, dsi + 0xa0);
	rmw(dsi + 0x78, BIT(2), BIT(2));
	writel(3, dsi + 0xa4);		/* 4 lanes */
	for (i = 0; i < 2000; i++) {
		if (readl(dsi + 0x9c) & BIT(1))
			return 0;
		udelay(10);
	}
	return -ETIMEDOUT;
}

/* ---- DSI generic packets (mainline sprd_dsi.c wr/rd_pkt) ---- */
static int wait_bit(u32 bit, bool set, int us)
{
	while (us-- > 0) {
		if (!!(readl(dsi + 0x98) & bit) == set)
			return 0;
		udelay(1);
	}
	return -ETIMEDOUT;
}

static int dsi_wr(u8 type, const u8 *p, u16 len)
{
	u32 hdr;
	int i, j;

	if (wait_bit(BIT(3), true, 5000))
		return -ETIMEDOUT;
	/* long packet types (DCS/generic long write) always carry a payload, whatever the length */
	if (type == 0x39 || type == 0x29 || len > 2) {
		for (i = 0; i < len; i += 4) {
			u32 w = 0;

			for (j = 0; j < 4 && i + j < len; j++)
				w |= p[i + j] << (j * 8);
			writel(w, dsi + 0x70);
		}
		hdr = type | (len & 0xff) << 8 | (len >> 8) << 16;
	} else {
		hdr = type | (len > 0 ? p[0] : 0) << 8 | (len > 1 ? p[1] : 0) << 16;
	}
	if (wait_bit(BIT(5), true, 5000))
		return -ETIMEDOUT;
	writel(hdr, dsi + 0x6c);
	return wait_bit(BIT(5), true, 20000);
}

static int dsi_rd(u8 dcs, u8 *out)
{
	u8 one = 1, z[2] = { 1, 0 };

	(void)one;
	if (dsi_wr(0x37, z, 2))		/* set max return packet size = 1 */
		return -EIO;
	writel(0x06 | dcs << 8, dsi + 0x6c);	/* DCS read, no param */
	if (wait_bit(BIT(7), true, 100000))
		return -ETIMEDOUT;
	if (readl(dsi + 0x98) & BIT(1))
		return -ENODATA;
	*out = readl(dsi + 0x70) & 0xff;
	return 0;
}

static int panel_init(void)
{
	const u8 *b = gta8_panel_init;
	size_t i = 0, n = sizeof(gta8_panel_init);
	int cmds = 0, ret;

	while (i + 4 <= n) {
		u8 type = b[i], wait = b[i + 1];
		u16 len = (b[i + 2] << 8) | b[i + 3];

		ret = dsi_wr(type, b + i + 4, len);
		if (ret) {
			pr_err("gta8-disp: init cmd %d type 0x%02x (0x%02x) failed %d\n", cmds, type, b[i + 4], ret);
			return ret;
		}
		if (wait)
			msleep(wait);
		i += 4 + len;
		cmds++;
	}
	pr_info("gta8-disp: sent %d panel init commands\n", cmds);
	return 0;
}

static void dpi_clock_search(void);

/* Runtime panel control for unattended tests (light meter):
 *   /sys/module/gta8_disp/parameters/brightness  0..4095 -> DCS 0x51 (12-bit)
 *   /sys/module/gta8_disp/parameters/display     0 = DCS 0x28 display off, 1 = 0x29 display on */
static bool gta8_ready;
static int bl_level = 0x676, disp_on = 1;
static int bl_set(const char *val, const struct kernel_param *kp)
{
	unsigned int v; u8 c[3]; int ret = kstrtouint(val, 0, &v);

	if (ret) return ret;
	if (v > 0xfff) v = 0xfff;
	bl_level = v;
	if (!gta8_ready) return 0;
	c[0] = 0x51; c[1] = (v >> 8) & 0xf; c[2] = v & 0xff;
	ret = dsi_wr(0x39, c, 3);
	pr_info("gta8-disp: brightness %u -> %d\n", v, ret);
	return ret < 0 ? ret : 0;
}
static const struct kernel_param_ops bl_ops = { .set = bl_set, .get = param_get_int };
module_param_cb(brightness, &bl_ops, &bl_level, 0644);
static int disp_set(const char *val, const struct kernel_param *kp)
{
	unsigned int v; u8 c; int ret = kstrtouint(val, 0, &v);

	if (ret) return ret;
	disp_on = !!v;
	if (!gta8_ready) return 0;
	c = disp_on ? 0x29 : 0x28;
	ret = dsi_wr(0x05, &c, 1);
	pr_info("gta8-disp: display %s -> %d\n", disp_on ? "on" : "off", ret);
	return ret < 0 ? ret : 0;
}
static const struct kernel_param_ops disp_ops = { .set = disp_set, .get = param_get_int };
module_param_cb(display, &disp_ops, &disp_on, 0644);

static int gta8_disp_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct gpio_desc *rst, *avdd, *avee;
	u8 pm = 0;
	int ret, i;
	u32 st;

	ahb = devm_ioremap(dev, AP_AHB, 0x2000);
	clk = devm_ioremap(dev, AP_CLK, 0x1000);
	dpu = devm_ioremap(dev, DPU, 0x1000);
	dsi = devm_ioremap(dev, DSI, 0x1000);
	pmu = devm_ioremap(dev, PMU, 0x1000);
	g1 = devm_ioremap(dev, G1PLL, 0x2000);
	if (!ahb || !clk || !dpu || !dsi || !pmu || !g1)
		return -ENOMEM;
	rst = devm_gpiod_get(dev, "reset", GPIOD_OUT_LOW);
	avdd = devm_gpiod_get(dev, "avdd", GPIOD_OUT_LOW);
	avee = devm_gpiod_get(dev, "avee", GPIOD_OUT_LOW);
	if (IS_ERR(rst) || IS_ERR(avdd) || IS_ERR(avee))
		return dev_err_probe(dev, -ENODEV, "panel gpios\n");

	pr_info("gta8-disp: before: ahb_en 0x%x ahb_rst 0x%x ahb40 0x%x pmu35c 0x%x clk9c 0x%x clka0 0x%x g1_34 0x%x\n",
		readl(ahb), readl(ahb + 4), readl(ahb + 0x40), readl(pmu + 0x35c), readl(clk + 0x9c),
		readl(clk + 0xa0), readl(g1 + 0x34));

	/* 1-5: SoC glue */
	writel(BIT(0) | BIT(1), ahb + 0x1000);		/* dsi-eb, dispc-eb (set alias) */
	rmw(ahb + 0xbc, 0xff, 0xcf);			/* QoS */
	writel(3, clk + 0x9c);				/* dispc0 core = 307.2 MHz (live 384; safer voltage) */
	rmw(ahb + 4, BIT(0) | BIT(1), BIT(0) | BIT(1));	/* DSI + DPU reset */
	udelay(10);
	rmw(ahb + 4, BIT(0) | BIT(1), 0);
	rmw(pmu + 0x35c, BIT(3), 0);			/* D-PHY power on */
	udelay(100);
	rmw(ahb + 0x40, 0x3, 0x3);			/* D-PHY enable */
	writel(0x12, dpu + 0x804);			/* IOMMU off, VA-out-of-range bypass, clk gate en */

	/* 6: DSI host init (command mode), values = live */
	writel(0, dsi + 0x04);
	writel(0xffffffff, dsi + 0x0c);
	writel(0xffffffff, dsi + 0x14);
	writel(1, dsi + 0x18);
	writel(0, dsi + 0xbc);
	writel(3, dsi + 0xb4);
	writel(1, dsi + 0xb8);
	writel(0, dsi + 0x1c);
	writel(7, dsi + 0x5c);
	writel(0xff4, dsi + 0xb0);
	writel(0x000f003e, dsi + 0xac);
	writel(0x0004000f, dsi + 0xa8);
	writel(5, dsi + 0x20);
	writel(0x4b0, dsi + 0x24);
	writel(0x0009000c, dsi + 0x28);
	writel(0x3b7, dsi + 0x2c);
	writel(0x00c070e0, dsi + 0x30);
	writel(0x780, dsi + 0x34);
	writel(0x8f02, dsi + 0x38);
	writel(6, dsi + 0x40);
	writel(0x3101, dsi + 0x44);
	writel(0x3101, dsi + 0x48);
	writel(0x80, dsi + 0x64);
	writel(0, dsi + 0xc0);
	writel(0x387, dsi + 0xd0);
	writel(0x010f7f00, dsi + 0x68);			/* all commands in LP */
	writel(1, dsi + 0x04);

	/* 7: PHY */
	ret = phy_init();
	pr_info("gta8-disp: dphy %s, PHY_STATUS 0x%x\n", ret ? "NOT LOCKED" : "locked", readl(dsi + 0x9c));
	if (ret)
		return ret;

	/* 8: pixel clock (live: 0xa0 = 6, g1+0x34 = 0) */
	writel(6, clk + 0xa0);

	/* 9: DPU init + layer 0 = logo buffer */
	writel(0, dpu + 0x2c);
	writel(0x078004b0, dpu + 0x20);
	writel(0x078004b0, dpu + 0x24);
	writel(0, dpu + 0x08);
	writel(0x0044aadc, dpu + 0x0c);
	writel(0, dpu + 0x10);
	writel(0, dpu + 0x200);
	writel(0, dpu + 0x1b4);
	for (i = 0; i < 8; i++)
		writel(0, dpu + 0x40 + i * 0x30);
	writel(0xffff, dpu + 0x1e4);
	rmw(dpu + 0x1f0, BIT(16) | BIT(8) | BIT(10), BIT(16));
	writel(0x0280100c, dpu + 0x1f4);
	writel(0x0e001c0c, dpu + 0x1f8);
	writel(0, dpu + 0x1e0);				/* no irq handler yet: poll raw status */
	writel(FB_PA, dpu + 0x30);
	writel(0x078004b0, dpu + 0x44);
	writel(1200, dpu + 0x48);
	writel(0, dpu + 0x4c);
	writel(0, dpu + 0x5c);
	writel(0xff, dpu + 0x50);
	writel(0x35, dpu + 0x40);

	/* 10: panel power + init in LP */
	gpiod_set_value_cansleep(avdd, 1);
	msleep(3);
	gpiod_set_value_cansleep(avee, 1);
	msleep(13);
	gpiod_set_value_cansleep(rst, 1);
	msleep(5);
	gpiod_set_value_cansleep(rst, 0);
	msleep(5);
	gpiod_set_value_cansleep(rst, 1);
	msleep(60);
	ret = panel_init();
	st = readl(dsi + 0x98);
	if (!ret)
		ret = dsi_rd(0x0a, &pm);
	pr_info("gta8-disp: panel power mode 0x%02x (ret %d, want 0x9c/0x9d), cmd status 0x%x\n", pm, ret, st);

	/* 11: video mode, HS clock; 12: DPU run */
	writel(readl(dsi + 0x18) & ~1u, dsi + 0x18);
	writel(0, dsi + 0x04);
	udelay(100);
	writel(1, dsi + 0x04);
	writel(1, dsi + 0x74);
	rmw(dpu + 0x04, BIT(0), BIT(0));

	msleep(100);
	pr_info("gta8-disp: running. DPU int raw 0x%x sts 0x%x, DSI PHY 0x%x err0 0x%x err1 0x%x\n",
		readl(dpu + 0x1ec), readl(dpu + 0x1e8), readl(dsi + 0x9c), readl(dsi + 0x08), readl(dsi + 0x10));
	/* backlight: DCS 0x51 level 102 = 0x0676 (live) needs command mode while in video: LP cmd en (0x38 b15) allows it */
	{
		u8 bl[3] = { 0x51, 0x06, 0x76 };

		ret = dsi_wr(0x39, bl, 3);
		pr_info("gta8-disp: backlight cmd %d\n", ret);
	}
	gta8_ready = true;
	dpi_clock_search();
	return 0;
}

/* fraction (of 2000 samples) where the data lanes are NOT in stop state = HS video flowing */
static int lanes_busy(void)
{
	int i, n = 0;

	for (i = 0; i < 2000; i++) {
		if ((readl(dsi + 0x9c) & 0xf0) != 0xf0)
			n++;
		udelay(5);
	}
	return n;
}

static void dpu_restart(void)
{
	rmw(dpu + 0x04, BIT(1), BIT(1));	/* stop */
	msleep(40);
	writel(0, dsi + 0x04);
	udelay(100);
	writel(1, dsi + 0x04);
	rmw(dpu + 0x04, BIT(0), BIT(0));	/* run */
	msleep(60);
}

static void dpi_clock_search(void)
{
	static const struct { u32 a0; bool gate; } v[] = { {6, false}, {5, false}, {6, true}, {5, true}, {4, true} };
	u32 sts0[4], sts1[4];
	int i, j, busy;

	for (i = 0; i < ARRAY_SIZE(v); i++) {
		writel(v[i].a0, clk + 0xa0);
		rmw(g1 + 0x34, BIT(2), v[i].gate ? BIT(2) : 0);
		dpu_restart();
		for (j = 0; j < 4; j++)
			sts0[j] = readl(dpu + 0x360 + j * 4);
		busy = lanes_busy();
		for (j = 0; j < 4; j++)
			sts1[j] = readl(dpu + 0x360 + j * 4);
		pr_info("gta8-disp: try %d: clka0=%u g1gate=%d -> lanes busy %d/2000, raw 0x%x, dpu_sts %x/%x %x/%x %x/%x %x/%x\n",
			i, v[i].a0, v[i].gate, busy, readl(dpu + 0x1ec), sts0[0], sts1[0], sts0[1], sts1[1],
			sts0[2], sts1[2], sts0[3], sts1[3]);
		writel(0xffff, dpu + 0x1e4);
		if (busy > 500)
			break;
	}
}

static const struct of_device_id gta8_disp_of[] = {
	{ .compatible = "samsung,gta8-disp" },
	{ }
};

static struct platform_driver gta8_disp_driver = {
	.probe = gta8_disp_probe,
	.driver = { .name = "gta8-disp", .of_match_table = gta8_disp_of },
};
builtin_platform_driver(gta8_disp_driver);
