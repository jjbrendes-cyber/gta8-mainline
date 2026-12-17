/* SPDX-License-Identifier: GPL-2.0 */
/*
 * UMS512 (sharkl5Pro) display SoC glue: AHB gates, resets, QoS, D-PHY power and the
 * DPU core / DPI clock muxes, programmed by direct register writes because the mainline
 * ums512 clock driver does not (yet) describe these clocks (no dphy-273m DPI parent,
 * no g1-pll provider, dsi/dispc gates without CLK_IGNORE_UNUSED).
 */
#ifndef __SPRD_UMS512_GLUE_H__
#define __SPRD_UMS512_GLUE_H__

#include <linux/device.h>
#include <linux/types.h>

enum sprd_ums512_glue_step {
	UMS512_GLUE_DPU_ON,	/* dispc-eb, QoS, DPU core clock, DPU (+GSP) reset */
	UMS512_GLUE_DSI_ON,	/* dsi-eb, DSI reset, D-PHY power + enable */
	UMS512_GLUE_DPI_CLK,	/* DPI pixel clock = D-PHY PLL / 6 (only after PLL lock) */
	UMS512_GLUE_DSI_OFF,	/* D-PHY disable + power down (gates are left on) */
};

struct sprd_ums512_glue {
	struct device *dev;
	void __iomem *ap_ahb;	/* 0x20100000 AP_AHB glb regs (gates, resets, QoS, MISC_CKG) */
	void __iomem *ap_clk;	/* 0x20200000 AP clock muxes (dispc0 core / dpi) */
	void __iomem *pmu;	/* 0x327e0000 PMU_APB (ANALOG_PHY_PD_CFG), may be NULL for the DPU */
};

int sprd_ums512_glue_map(struct device *dev, struct sprd_ums512_glue *glue);
void sprd_ums512_glue(struct sprd_ums512_glue *glue, enum sprd_ums512_glue_step step);

#endif
