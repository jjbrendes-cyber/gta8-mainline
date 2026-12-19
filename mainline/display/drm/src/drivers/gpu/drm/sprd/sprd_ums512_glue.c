// SPDX-License-Identifier: GPL-2.0
/*
 * UMS512 (sharkl5Pro) display SoC glue, direct register version.
 *
 * Values come from the vendor 4.14 kernel (sharkl5Pro/global_{dpu,dsi,dphy}.c) and the
 * live register dump of the working vendor display; they are the same values the
 * first-stage bring-up driver (gta8-disp.c) uses and that were proven on a Galaxy Tab A8:
 * panel power mode 0x9d, D-PHY locked, HS video flowing.
 *
 * All of it lives in ONE function, sprd_ums512_glue(), so that it can be replaced by
 * clk/reset/phy API calls once drivers/clk/sprd/ums512-clk.c grows the missing pieces.
 *
 * The register windows are extra, non-requested "reg" entries of the dpu/dsi nodes
 * ("ap-ahb", "ap-clk", "pmu"), because ap_ahb_regs / pmu_apb_regs are already claimed
 * as syscons and there is no ap-clk node in ums512.dtsi.
 */
#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/platform_device.h>

#include "sprd_ums512_glue.h"

extern bool sprd_dpu_no_qos;	/* sprd_dpu.c, bootarg sprd_dpu.no_qos */

/* AP_AHB (0x20100000) */
#define AHB_EB			0x0000
#define AHB_EB_SET		0x1000	/* SC set alias */
#define AHB_RST			0x0004
#define AHB_MISC_CKG_EN		0x0040	/* bits[1:0] = D-PHY ref/cfg clock enables */
#define AHB_QOS			0x00bc	/* [7:0] = awqos_thr | arqos_thr << 4 */
#define BIT_DSI_EB		BIT(0)
#define BIT_DISPC_EB		BIT(1)
#define BIT_DSI_RST		BIT(0)
#define BIT_DPU_RST		BIT(1)

/* AP_CLK (0x20200000) */
#define CLK_DISPC0_CORE		0x009c	/* mux [2:0]: 0 153.6, 1 192, 2 256, 3 307.2, 4 384 MHz */
#define CLK_DISPC0_DPI		0x00a0	/* mux [2:0], div [11:8] */
#define DISPC0_CORE_307M2	3
#define DISPC0_DPI_DPHY_DIV6	6	/* live value; = D-PHY PLL / 6 (166.17 MHz at 997 Mbit/s) */

/* PMU_APB (0x327e0000) */
#define PMU_ANALOG_PHY_PD_CFG	0x035c
#define BIT_DSI_PHY_PD		BIT(3)

static void glue_rmw(void __iomem *reg, u32 mask, u32 val)
{
	writel((readl(reg) & ~mask) | (val & mask), reg);
}

static void __iomem *glue_map_one(struct platform_device *pdev, const char *name)
{
	struct resource *res = platform_get_resource_byname(pdev, IORESOURCE_MEM, name);

	if (!res)
		return NULL;
	/* shared with the syscon / other drivers: map, don't request */
	return devm_ioremap(&pdev->dev, res->start, resource_size(res));
}

int sprd_ums512_glue_map(struct device *dev, struct sprd_ums512_glue *glue)
{
	struct platform_device *pdev = to_platform_device(dev);

	glue->dev = dev;
	glue->ap_ahb = glue_map_one(pdev, "ap-ahb");
	glue->ap_clk = glue_map_one(pdev, "ap-clk");
	glue->pmu = glue_map_one(pdev, "pmu");
	if (!glue->ap_ahb || !glue->ap_clk) {
		dev_err(dev, "ums512 glue: need reg-names \"ap-ahb\" and \"ap-clk\"\n");
		return -EINVAL;
	}
	return 0;
}

void sprd_ums512_glue(struct sprd_ums512_glue *g, enum sprd_ums512_glue_step step)
{
	switch (step) {
	case UMS512_GLUE_DPU_ON:
		writel(BIT_DISPC_EB, g->ap_ahb + AHB_EB_SET);
		if (!sprd_dpu_no_qos)
			glue_rmw(g->ap_ahb + AHB_QOS, 0xff, 0xcf);
		/* 307.2 MHz instead of the vendor 384: no DVFS driver, 700 mV is enough */
		writel(DISPC0_CORE_307M2, g->ap_clk + CLK_DISPC0_CORE);
		/* also resets the GSP (shares 0x20300000); no GSP driver here */
		glue_rmw(g->ap_ahb + AHB_RST, BIT_DPU_RST, BIT_DPU_RST);
		udelay(10);
		glue_rmw(g->ap_ahb + AHB_RST, BIT_DPU_RST, 0);
		break;

	case UMS512_GLUE_DSI_ON:
		if (!g->pmu) {
			dev_err(g->dev, "ums512 glue: no \"pmu\" reg, D-PHY power untouched\n");
			break;
		}
		writel(BIT_DSI_EB, g->ap_ahb + AHB_EB_SET);
		glue_rmw(g->ap_ahb + AHB_RST, BIT_DSI_RST, BIT_DSI_RST);
		udelay(10);
		glue_rmw(g->ap_ahb + AHB_RST, BIT_DSI_RST, 0);
		glue_rmw(g->pmu + PMU_ANALOG_PHY_PD_CFG, BIT_DSI_PHY_PD, 0);
		udelay(100);
		glue_rmw(g->ap_ahb + AHB_MISC_CKG_EN, 0x3, 0x3);
		break;

	case UMS512_GLUE_DPI_CLK:
		/* the dphy/6 parent only ticks once the D-PHY PLL is locked */
		writel(DISPC0_DPI_DPHY_DIV6, g->ap_clk + CLK_DISPC0_DPI);
		break;

	case UMS512_GLUE_DSI_OFF:
		glue_rmw(g->ap_ahb + AHB_MISC_CKG_EN, 0x3, 0);
		if (g->pmu)
			glue_rmw(g->pmu + PMU_ANALOG_PHY_PD_CFG, BIT_DSI_PHY_PD, BIT_DSI_PHY_PD);
		break;
	}
}
