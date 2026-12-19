// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2020 Unisoc Inc.
 */

#include <linux/component.h>
#include <linux/delay.h>
#include <linux/dma-buf.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/of_graph.h>
#include <linux/platform_device.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

#include <drm/drm_atomic_helper.h>
#include <drm/drm_blend.h>
#include <drm/drm_fb_dma_helper.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_dma_helper.h>
#include <drm/drm_gem_framebuffer_helper.h>

#include "sprd_drm.h"
#include "sprd_dpu.h"
#include "sprd_dsi.h"

/* Global control registers */
#define REG_DPU_CTRL	0x04
#define REG_DPU_CFG0	0x08
#define REG_DPU_CFG1	0x0C	/* r4p0: QoS */
#define REG_DPU_CFG2	0x10	/* r4p0 */
#define REG_PANEL_SIZE	0x20
#define REG_BLEND_SIZE	0x24
#define REG_BG_COLOR	0x2C

/* Layer0 control registers */
#define REG_LAY_BASE_ADDR0	0x30
#define REG_LAY_BASE_ADDR1	0x34
#define REG_LAY_BASE_ADDR2	0x38
#define REG_LAY_CTRL		0x40
#define REG_LAY_SIZE		0x44
#define REG_LAY_PITCH		0x48
#define REG_LAY_POS		0x4C
#define REG_LAY_ALPHA		0x50
#define REG_LAY_CROP_START	0x5C

/* Interrupt control registers */
#define REG_DPU_INT_EN		0x1E0
#define REG_DPU_INT_CLR		0x1E4
#define REG_DPU_INT_STS		0x1E8
#define REG_DPU_INT_RAW		0x1EC
/* dpu-r4p0: IOMMU-VAU interrupts share the DPU irq line (vendor dpu_r4p0.c dpu_isr) */
#define REG_MMU_INT_EN		0x8A0
#define REG_MMU_INT_CLR		0x8A4
#define REG_MMU_INT_STS		0x8A8

/* r4p0 only */
#define REG_WB_CTRL		0x1B4
#define REG_DPU_ENHANCE_CFG	0x200
#define REG_IOMMU_VAU_CFG	0x804	/* dpu-r4p0: IOMMU-VAU block at 0x800 */
#define DPU_R4P0_MAX_LAYERS	8

/* VAU_CFG: b0 enable (off), b1 clock gate enable, b4 VA-out-of-range bypass */
#define IOMMU_VAU_OFF_BYPASS	0x12

/* DPI control registers */
#define REG_DPI_CTRL		0x1F0
#define REG_DPI_H_TIMING	0x1F4
#define REG_DPI_V_TIMING	0x1F8

/* MMU control registers */
#define REG_MMU_EN			0x800
#define REG_MMU_VPN_RANGE		0x80C
#define REG_MMU_PPN1			0x83C
#define REG_MMU_RANGE1			0x840
#define REG_MMU_PPN2			0x844
#define REG_MMU_RANGE2			0x848

/* Global control bits */
#define BIT_DPU_RUN			BIT(0)
#define BIT_DPU_STOP			BIT(1)
#define BIT_DPU_REG_UPDATE		BIT(2)
#define BIT_DPU_IF_EDPI			BIT(0)

/* Layer control bits */
#define BIT_DPU_LAY_EN				BIT(0)
#define BIT_DPU_LAY_LAYER_ALPHA			(0x01 << 2)
#define BIT_DPU_LAY_COMBO_ALPHA			(0x02 << 2)
#define BIT_DPU_LAY_FORMAT_YUV422_2PLANE		(0x00 << 4)
#define BIT_DPU_LAY_FORMAT_YUV420_2PLANE		(0x01 << 4)
#define BIT_DPU_LAY_FORMAT_YUV420_3PLANE		(0x02 << 4)
#define BIT_DPU_LAY_FORMAT_ARGB8888			(0x03 << 4)
#define BIT_DPU_LAY_FORMAT_RGB565			(0x04 << 4)
#define BIT_DPU_LAY_DATA_ENDIAN_B0B1B2B3		(0x00 << 8)
#define BIT_DPU_LAY_DATA_ENDIAN_B3B2B1B0		(0x01 << 8)
#define BIT_DPU_LAY_NO_SWITCH			(0x00 << 10)
#define BIT_DPU_LAY_RB_OR_UV_SWITCH		(0x01 << 10)
#define BIT_DPU_LAY_MODE_BLEND_NORMAL		(0x00 << 16)
#define BIT_DPU_LAY_MODE_BLEND_PREMULT		(0x01 << 16)
#define BIT_DPU_LAY_ROTATION_0		(0x00 << 20)
#define BIT_DPU_LAY_ROTATION_90		(0x01 << 20)
#define BIT_DPU_LAY_ROTATION_180	(0x02 << 20)
#define BIT_DPU_LAY_ROTATION_270	(0x03 << 20)
#define BIT_DPU_LAY_ROTATION_0_M	(0x04 << 20)
#define BIT_DPU_LAY_ROTATION_90_M	(0x05 << 20)
#define BIT_DPU_LAY_ROTATION_180_M	(0x06 << 20)
#define BIT_DPU_LAY_ROTATION_270_M	(0x07 << 20)

/* Interrupt control & status bits */
#define BIT_DPU_INT_DONE		BIT(0)
#define BIT_DPU_INT_TE			BIT(1)
#define BIT_DPU_INT_ERR			BIT(2)
#define BIT_DPU_INT_UPDATE_DONE		BIT(4)
#define BIT_DPU_INT_VSYNC		BIT(5)

/* DPI control bits */
#define BIT_DPU_EDPI_TE_EN		BIT(8)
#define BIT_DPU_EDPI_FROM_EXTERNAL_PAD	BIT(10)
#define BIT_DPU_DPI_HALT_EN		BIT(16)

static const u32 layer_fmts[] = {
	DRM_FORMAT_XRGB8888,
	DRM_FORMAT_XBGR8888,
	DRM_FORMAT_ARGB8888,
	DRM_FORMAT_ABGR8888,
	DRM_FORMAT_RGBA8888,
	DRM_FORMAT_BGRA8888,
	DRM_FORMAT_RGBX8888,
	DRM_FORMAT_RGB565,
	DRM_FORMAT_BGR565,
	DRM_FORMAT_NV12,
	DRM_FORMAT_NV21,
	DRM_FORMAT_NV16,
	DRM_FORMAT_NV61,
	DRM_FORMAT_YUV420,
	DRM_FORMAT_YVU420,
};

struct sprd_plane {
	struct drm_plane base;
};

/*
 * Test 73: with the irq requested, CPU0 got stuck in irq/softirq right after the
 * first modeset (rcu stalls, no userspace). The old kernel leaves MMU_INT_EN = 0xff,
 * and with the VAU in VA-out-of-range bypass every fetch raises VAOR, which nobody
 * cleared -> level irq storm. Default for now: no irq at all, poll INT_RAW, no vblank.
 * sprd_dpu.irq_off=0 on the kernel command line brings the irq back (with the MMU
 * clear and a storm guard).
 */
#undef MODULE_PARAM_PREFIX
#define MODULE_PARAM_PREFIX "sprd_dpu."
bool sprd_dpu_irq_off = true;
module_param_named(irq_off, sprd_dpu_irq_off, bool, 0444);
MODULE_PARM_DESC(irq_off, "1 = no DPU irq: poll INT_RAW, no vblank irq (default 1)");

/*
 * Test 80/82 A/B switches (CPUs stop taking ticks only in DISP=drm builds):
 * sprd_dpu.no_run=1  never set DPU RUN -> no scanout DDR traffic (screen stays dark)
 * sprd_dpu.no_qos=1  skip the QoS writes (AP_AHB 0xbc and DPU CFG1), keep reset values
 */
static bool no_run;
module_param(no_run, bool, 0444);
bool sprd_dpu_no_qos;
module_param_named(no_qos, sprd_dpu_no_qos, bool, 0444);

#define DPU_IRQ_STORM_LIMIT	10000	/* irqs per second */

/*
 * Polled wait for a DPU int bit (RAW or STS). Test 79: pid 1 hung in usleep_range()
 * inside this poll during fbcon takeover (CPU0's timer wakeup never came), so it is a
 * busy-wait now (udelay, no sleeping), bounded to DPU_POLL_US (> 3 frames at 60 Hz).
 * On timeout: log once per bit, then carry on (never block the commit).
 * In polled mode INT_EN still enables DONE/UPDATE_DONE (the irq line itself is never
 * requested, so it stays masked at the GIC) in case RAW only latches enabled sources.
 */
#define DPU_POLL_US	50000
static int dpu_poll_raw(struct sprd_dpu *dpu, u32 bit, const char *what)
{
	struct dpu_context *ctx = &dpu->ctx;
	static u32 warned;
	u32 val;
	int ret;

	ret = readl_poll_timeout_atomic(ctx->base + REG_DPU_INT_RAW, val,
					(val | readl(ctx->base + REG_DPU_INT_STS)) & bit,
					10, DPU_POLL_US);
	writel(bit, ctx->base + REG_DPU_INT_CLR);
	if (ret && !(warned & bit)) {
		warned |= bit;
		drm_err(dpu->drm, "dpu: poll timeout (%s) bit 0x%x raw 0x%x sts 0x%x en 0x%x ctrl 0x%x, continuing (logged once)\n",
			what, bit, val, readl(ctx->base + REG_DPU_INT_STS),
			readl(ctx->base + REG_DPU_INT_EN), readl(ctx->base + REG_DPU_CTRL));
	} else if (!ret && !(warned & (bit << 16))) {
		warned |= bit << 16;
		drm_info(dpu->drm, "dpu: poll ok (%s) bit 0x%x raw 0x%x\n", what, bit, val);
	}
	return ret;
}

static int dpu_wait_stop_done(struct sprd_dpu *dpu)
{
	struct dpu_context *ctx = &dpu->ctx;
	int rc;

	if (ctx->stopped)
		return 0;

	if (ctx->irq_poll) {
		ctx->stopped = true;
		return dpu_poll_raw(dpu, BIT_DPU_INT_DONE, "stop done");
	}

	rc = wait_event_interruptible_timeout(ctx->wait_queue, ctx->evt_stop,
					      msecs_to_jiffies(500));
	ctx->evt_stop = false;

	ctx->stopped = true;

	if (!rc) {
		drm_err(dpu->drm, "dpu wait for stop done time out!\n");
		return -ETIMEDOUT;
	}

	return 0;
}

static int dpu_wait_update_done(struct sprd_dpu *dpu)
{
	struct dpu_context *ctx = &dpu->ctx;
	int rc;

	if (ctx->irq_poll)
		return dpu_poll_raw(dpu, BIT_DPU_INT_UPDATE_DONE, "reg update done");

	ctx->evt_update = false;

	rc = wait_event_interruptible_timeout(ctx->wait_queue, ctx->evt_update,
					      msecs_to_jiffies(500));

	if (!rc) {
		drm_err(dpu->drm, "dpu wait for reg update done time out!\n");
		return -ETIMEDOUT;
	}

	return 0;
}

static u32 drm_format_to_dpu(struct drm_framebuffer *fb)
{
	u32 format = 0;

	switch (fb->format->format) {
	case DRM_FORMAT_BGRA8888:
		/* BGRA8888 -> ARGB8888 */
		format |= BIT_DPU_LAY_DATA_ENDIAN_B3B2B1B0;
		format |= BIT_DPU_LAY_FORMAT_ARGB8888;
		break;
	case DRM_FORMAT_RGBX8888:
	case DRM_FORMAT_RGBA8888:
		/* RGBA8888 -> ABGR8888 */
		format |= BIT_DPU_LAY_DATA_ENDIAN_B3B2B1B0;
		fallthrough;
	case DRM_FORMAT_ABGR8888:
		/* RB switch */
		format |= BIT_DPU_LAY_RB_OR_UV_SWITCH;
		fallthrough;
	case DRM_FORMAT_ARGB8888:
		format |= BIT_DPU_LAY_FORMAT_ARGB8888;
		break;
	case DRM_FORMAT_XBGR8888:
		/* RB switch */
		format |= BIT_DPU_LAY_RB_OR_UV_SWITCH;
		fallthrough;
	case DRM_FORMAT_XRGB8888:
		format |= BIT_DPU_LAY_FORMAT_ARGB8888;
		break;
	case DRM_FORMAT_BGR565:
		/* RB switch */
		format |= BIT_DPU_LAY_RB_OR_UV_SWITCH;
		fallthrough;
	case DRM_FORMAT_RGB565:
		format |= BIT_DPU_LAY_FORMAT_RGB565;
		break;
	case DRM_FORMAT_NV12:
		/* 2-Lane: Yuv420 */
		format |= BIT_DPU_LAY_FORMAT_YUV420_2PLANE;
		/* Y endian */
		format |= BIT_DPU_LAY_DATA_ENDIAN_B0B1B2B3;
		/* UV endian */
		format |= BIT_DPU_LAY_NO_SWITCH;
		break;
	case DRM_FORMAT_NV21:
		/* 2-Lane: Yuv420 */
		format |= BIT_DPU_LAY_FORMAT_YUV420_2PLANE;
		/* Y endian */
		format |= BIT_DPU_LAY_DATA_ENDIAN_B0B1B2B3;
		/* UV endian */
		format |= BIT_DPU_LAY_RB_OR_UV_SWITCH;
		break;
	case DRM_FORMAT_NV16:
		/* 2-Lane: Yuv422 */
		format |= BIT_DPU_LAY_FORMAT_YUV422_2PLANE;
		/* Y endian */
		format |= BIT_DPU_LAY_DATA_ENDIAN_B3B2B1B0;
		/* UV endian */
		format |= BIT_DPU_LAY_RB_OR_UV_SWITCH;
		break;
	case DRM_FORMAT_NV61:
		/* 2-Lane: Yuv422 */
		format |= BIT_DPU_LAY_FORMAT_YUV422_2PLANE;
		/* Y endian */
		format |= BIT_DPU_LAY_DATA_ENDIAN_B0B1B2B3;
		/* UV endian */
		format |= BIT_DPU_LAY_NO_SWITCH;
		break;
	case DRM_FORMAT_YUV420:
		format |= BIT_DPU_LAY_FORMAT_YUV420_3PLANE;
		/* Y endian */
		format |= BIT_DPU_LAY_DATA_ENDIAN_B0B1B2B3;
		/* UV endian */
		format |= BIT_DPU_LAY_NO_SWITCH;
		break;
	case DRM_FORMAT_YVU420:
		format |= BIT_DPU_LAY_FORMAT_YUV420_3PLANE;
		/* Y endian */
		format |= BIT_DPU_LAY_DATA_ENDIAN_B0B1B2B3;
		/* UV endian */
		format |= BIT_DPU_LAY_RB_OR_UV_SWITCH;
		break;
	default:
		break;
	}

	return format;
}

static u32 drm_rotation_to_dpu(struct drm_plane_state *state)
{
	u32 rotation = 0;

	switch (state->rotation) {
	default:
	case DRM_MODE_ROTATE_0:
		rotation = BIT_DPU_LAY_ROTATION_0;
		break;
	case DRM_MODE_ROTATE_90:
		rotation = BIT_DPU_LAY_ROTATION_90;
		break;
	case DRM_MODE_ROTATE_180:
		rotation = BIT_DPU_LAY_ROTATION_180;
		break;
	case DRM_MODE_ROTATE_270:
		rotation = BIT_DPU_LAY_ROTATION_270;
		break;
	case DRM_MODE_REFLECT_Y:
		rotation = BIT_DPU_LAY_ROTATION_180_M;
		break;
	case (DRM_MODE_REFLECT_Y | DRM_MODE_ROTATE_90):
		rotation = BIT_DPU_LAY_ROTATION_90_M;
		break;
	case DRM_MODE_REFLECT_X:
		rotation = BIT_DPU_LAY_ROTATION_0_M;
		break;
	case (DRM_MODE_REFLECT_X | DRM_MODE_ROTATE_90):
		rotation = BIT_DPU_LAY_ROTATION_270_M;
		break;
	}

	return rotation;
}

static u32 drm_blend_to_dpu(struct drm_plane_state *state)
{
	u32 blend = 0;

	switch (state->pixel_blend_mode) {
	case DRM_MODE_BLEND_COVERAGE:
		/* alpha mode select - combo alpha */
		blend |= BIT_DPU_LAY_COMBO_ALPHA;
		/* Normal mode */
		blend |= BIT_DPU_LAY_MODE_BLEND_NORMAL;
		break;
	case DRM_MODE_BLEND_PREMULTI:
		/* alpha mode select - combo alpha */
		blend |= BIT_DPU_LAY_COMBO_ALPHA;
		/* Pre-mult mode */
		blend |= BIT_DPU_LAY_MODE_BLEND_PREMULT;
		break;
	case DRM_MODE_BLEND_PIXEL_NONE:
	default:
		/* don't do blending, maybe RGBX */
		/* alpha mode select - layer alpha */
		blend |= BIT_DPU_LAY_LAYER_ALPHA;
		break;
	}

	return blend;
}

static void sprd_dpu_layer(struct sprd_dpu *dpu, struct drm_plane_state *state)
{
	struct dpu_context *ctx = &dpu->ctx;
	struct drm_gem_dma_object *dma_obj;
	struct drm_framebuffer *fb = state->fb;
	u32 addr, size, offset, pitch, blend, format, rotation;
	u32 src_x = state->src_x >> 16;
	u32 src_y = state->src_y >> 16;
	u32 src_w = state->src_w >> 16;
	u32 src_h = state->src_h >> 16;
	u32 dst_x = state->crtc_x;
	u32 dst_y = state->crtc_y;
	u32 alpha = state->alpha;
	u32 index = state->zpos;
	int i;

	offset = (dst_x & 0xffff) | (dst_y << 16);
	size = (src_w & 0xffff) | (src_h << 16);

	for (i = 0; i < fb->format->num_planes; i++) {
		dma_obj = drm_fb_dma_get_gem_obj(fb, i);
		addr = dma_obj->dma_addr + fb->offsets[i];
		if (upper_32_bits(dma_obj->dma_addr + fb->offsets[i]) || !ctx->addr_logged) {
			ctx->addr_logged = true;
			drm_info(dpu->drm, "dpu: layer %u plane %d scanout dma 0x%llx (%ux%u pitch %u)%s\n",
				 index, i, (u64)(dma_obj->dma_addr + fb->offsets[i]),
				 fb->width, fb->height, fb->pitches[i],
				 upper_32_bits(dma_obj->dma_addr + fb->offsets[i]) ?
				 " ABOVE 4 GiB - truncated!" : "");
		}

		if (i == 0)
			layer_reg_wr(ctx, REG_LAY_BASE_ADDR0, addr, index);
		else if (i == 1)
			layer_reg_wr(ctx, REG_LAY_BASE_ADDR1, addr, index);
		else
			layer_reg_wr(ctx, REG_LAY_BASE_ADDR2, addr, index);
	}

	if (fb->format->num_planes == 3) {
		/* UV pitch is 1/2 of Y pitch */
		pitch = (fb->pitches[0] / fb->format->cpp[0]) |
				(fb->pitches[0] / fb->format->cpp[0] << 15);
	} else {
		pitch = fb->pitches[0] / fb->format->cpp[0];
	}

	layer_reg_wr(ctx, REG_LAY_POS, offset, index);
	layer_reg_wr(ctx, REG_LAY_SIZE, size, index);
	layer_reg_wr(ctx, REG_LAY_CROP_START,
		     src_y << 16 | src_x, index);
	layer_reg_wr(ctx, REG_LAY_ALPHA, alpha, index);
	layer_reg_wr(ctx, REG_LAY_PITCH, pitch, index);

	format = drm_format_to_dpu(fb);
	blend = drm_blend_to_dpu(state);
	rotation = drm_rotation_to_dpu(state);

	layer_reg_wr(ctx, REG_LAY_CTRL, BIT_DPU_LAY_EN |
				format |
				blend |
				rotation,
				index);
}

static void sprd_dpu_flip(struct sprd_dpu *dpu)
{
	struct dpu_context *ctx = &dpu->ctx;

	/*
	 * Make sure the dpu is in stop status. DPU has no shadow
	 * registers in EDPI mode. So the config registers can only be
	 * updated in the rising edge of DPU_RUN bit.
	 */
	if (ctx->if_type == SPRD_DPU_IF_EDPI)
		dpu_wait_stop_done(dpu);

	/* update trigger and wait */
	if (ctx->if_type == SPRD_DPU_IF_DPI) {
		if (!ctx->stopped) {
			if (ctx->irq_poll)	/* drop a stale latched UPDATE_DONE */
				writel(BIT_DPU_INT_UPDATE_DONE, ctx->base + REG_DPU_INT_CLR);
			dpu_reg_set(ctx, REG_DPU_CTRL, BIT_DPU_REG_UPDATE);
			dpu_wait_update_done(dpu);
		}

		if (!ctx->irq_poll)
			dpu_reg_set(ctx, REG_DPU_INT_EN, BIT_DPU_INT_ERR);
	} else if (ctx->if_type == SPRD_DPU_IF_EDPI) {
		dpu_reg_set(ctx, REG_DPU_CTRL, BIT_DPU_RUN);

		ctx->stopped = false;
	}
}

/*
 * dpu-r4p0 (ums512): same values as the working bring-up (gta8-disp.c) and the
 * vendor dpu_r4p0.c dpu_init()/dpu_dpi_init(). Scanout is physical: the IOMMU-VAU
 * at 0x800 stays disabled with VA-out-of-range bypass, so DRAM addresses
 * (>= 0x80000000, outside the 0x30000000 IOVA window) pass through.
 */
static void sprd_dpu_init_r4p0(struct sprd_dpu *dpu)
{
	struct dpu_context *ctx = &dpu->ctx;
	int i;

	writel(0x00, ctx->base + REG_BG_COLOR);
	writel(IOMMU_VAU_OFF_BYPASS, ctx->base + REG_IOMMU_VAU_CFG);

	if (ctx->if_type != SPRD_DPU_IF_DPI)
		drm_warn(dpu->drm, "dpu-r4p0: only DPI (video mode) is implemented\n");

	dpu_reg_clr(ctx, REG_DPU_CFG0, BIT_DPU_IF_EDPI);
	if (!sprd_dpu_no_qos)
		writel(ctx->soc->cfg1, ctx->base + REG_DPU_CFG1);
	writel(0x00, ctx->base + REG_DPU_CFG2);
	writel(0x00, ctx->base + REG_DPU_ENHANCE_CFG);
	writel(0x00, ctx->base + REG_WB_CTRL);
	/* the old kernel/bootloader leaves stale layers behind */
	for (i = 0; i < DPU_R4P0_MAX_LAYERS; i++)
		layer_reg_wr(ctx, REG_LAY_CTRL, 0x00, i);
	writel(0xffff, ctx->base + REG_DPU_INT_CLR);
	/* VAU is bypassed: its VA-out-of-range irqs must stay off (old kernel: 0xff) */
	writel(0x00, ctx->base + REG_MMU_INT_EN);
	writel(0xff, ctx->base + REG_MMU_INT_CLR);

	/* r4p0 ENABLES the DPI halt for the Unisoc DSI host (r2p0 clears it), no ext TE */
	dpu_reg_clr(ctx, REG_DPI_CTRL, BIT_DPU_EDPI_TE_EN | BIT_DPU_EDPI_FROM_EXTERNAL_PAD);
	dpu_reg_set(ctx, REG_DPI_CTRL, BIT_DPU_DPI_HALT_EN);

	if (ctx->irq_poll) {
		/* irq line not requested (masked at the GIC): enable only so RAW/STS latch */
		writel(BIT_DPU_INT_DONE | BIT_DPU_INT_UPDATE_DONE, ctx->base + REG_DPU_INT_EN);
		return;
	}
	writel(BIT_DPU_INT_DONE | BIT_DPU_INT_ERR | BIT_DPU_INT_UPDATE_DONE |
	       BIT_DPU_INT_VSYNC, ctx->base + REG_DPU_INT_EN);
}

static void sprd_dpu_init(struct sprd_dpu *dpu)
{
	struct dpu_context *ctx = &dpu->ctx;
	u32 int_mask = 0;

	if (ctx->soc->r4p0) {
		sprd_dpu_init_r4p0(dpu);
		return;
	}

	writel(0x00, ctx->base + REG_BG_COLOR);
	writel(0x00, ctx->base + REG_MMU_EN);
	writel(0x00, ctx->base + REG_MMU_PPN1);
	writel(0xffff, ctx->base + REG_MMU_RANGE1);
	writel(0x00, ctx->base + REG_MMU_PPN2);
	writel(0xffff, ctx->base + REG_MMU_RANGE2);
	writel(0x1ffff, ctx->base + REG_MMU_VPN_RANGE);

	if (ctx->if_type == SPRD_DPU_IF_DPI) {
		/* use dpi as interface */
		dpu_reg_clr(ctx, REG_DPU_CFG0, BIT_DPU_IF_EDPI);
		/* disable Halt function for SPRD DSI */
		dpu_reg_clr(ctx, REG_DPI_CTRL, BIT_DPU_DPI_HALT_EN);
		/* select te from external pad */
		dpu_reg_set(ctx, REG_DPI_CTRL, BIT_DPU_EDPI_FROM_EXTERNAL_PAD);

		/* enable dpu update done INT */
		int_mask |= BIT_DPU_INT_UPDATE_DONE;
		/* enable dpu done INT */
		int_mask |= BIT_DPU_INT_DONE;
		/* enable dpu dpi vsync */
		int_mask |= BIT_DPU_INT_VSYNC;
		/* enable dpu TE INT */
		int_mask |= BIT_DPU_INT_TE;
		/* enable underflow err INT */
		int_mask |= BIT_DPU_INT_ERR;
	} else if (ctx->if_type == SPRD_DPU_IF_EDPI) {
		/* use edpi as interface */
		dpu_reg_set(ctx, REG_DPU_CFG0, BIT_DPU_IF_EDPI);
		/* use external te */
		dpu_reg_set(ctx, REG_DPI_CTRL, BIT_DPU_EDPI_FROM_EXTERNAL_PAD);
		/* enable te */
		dpu_reg_set(ctx, REG_DPI_CTRL, BIT_DPU_EDPI_TE_EN);

		/* enable stop done INT */
		int_mask |= BIT_DPU_INT_DONE;
		/* enable TE INT */
		int_mask |= BIT_DPU_INT_TE;
	}

	writel(int_mask, ctx->base + REG_DPU_INT_EN);
}

static void sprd_dpu_fini(struct sprd_dpu *dpu)
{
	struct dpu_context *ctx = &dpu->ctx;

	writel(0x00, ctx->base + REG_DPU_INT_EN);
	writel(ctx->soc->r4p0 ? 0xffff : 0xff, ctx->base + REG_DPU_INT_CLR);
}

static void sprd_dpi_init(struct sprd_dpu *dpu)
{
	struct dpu_context *ctx = &dpu->ctx;
	u32 reg_val;
	u32 size;

	size = (ctx->vm.vactive << 16) | ctx->vm.hactive;
	writel(size, ctx->base + REG_PANEL_SIZE);
	writel(size, ctx->base + REG_BLEND_SIZE);

	if (ctx->if_type == SPRD_DPU_IF_DPI) {
		/* set dpi timing */
		reg_val = ctx->vm.hsync_len << 0 |
			  ctx->vm.hback_porch << 8 |
			  ctx->vm.hfront_porch << 20;
		writel(reg_val, ctx->base + REG_DPI_H_TIMING);

		reg_val = ctx->vm.vsync_len << 0 |
			  ctx->vm.vback_porch << 8 |
			  ctx->vm.vfront_porch << 20;
		writel(reg_val, ctx->base + REG_DPI_V_TIMING);
	}
}

void sprd_dpu_run(struct sprd_dpu *dpu)
{
	struct dpu_context *ctx = &dpu->ctx;

	if (no_run) {
		drm_info(dpu->drm, "dpu: no_run=1, DPU RUN not set (no scanout)\n");
		return;
	}
	drm_info(dpu->drm, "dpu: run (scanout starts)\n");
	dpu_reg_set(ctx, REG_DPU_CTRL, BIT_DPU_RUN);

	ctx->stopped = false;
}

void sprd_dpu_stop(struct sprd_dpu *dpu)
{
	struct dpu_context *ctx = &dpu->ctx;

	if (ctx->if_type == SPRD_DPU_IF_DPI)
		dpu_reg_set(ctx, REG_DPU_CTRL, BIT_DPU_STOP);

	dpu_wait_stop_done(dpu);
}

static int sprd_plane_atomic_check(struct drm_plane *plane,
				   struct drm_atomic_commit *state)
{
	struct drm_plane_state *plane_state = drm_atomic_get_new_plane_state(state,
									     plane);
	struct drm_crtc_state *crtc_state;
	u32 fmt;

	if (!plane_state->fb || !plane_state->crtc)
		return 0;

	fmt = drm_format_to_dpu(plane_state->fb);
	if (!fmt)
		return -EINVAL;

	crtc_state = drm_atomic_get_crtc_state(plane_state->state, plane_state->crtc);
	if (IS_ERR(crtc_state))
		return PTR_ERR(crtc_state);

	return drm_atomic_helper_check_plane_state(plane_state, crtc_state,
						  DRM_PLANE_NO_SCALING,
						  DRM_PLANE_NO_SCALING,
						  true, true);
}

static void sprd_plane_atomic_update(struct drm_plane *drm_plane,
				     struct drm_atomic_commit *state)
{
	struct drm_plane_state *new_state = drm_atomic_get_new_plane_state(state,
									   drm_plane);
	struct sprd_dpu *dpu = to_sprd_crtc(new_state->crtc);

	/* start configure dpu layers */
	sprd_dpu_layer(dpu, new_state);
}

static void sprd_plane_atomic_disable(struct drm_plane *drm_plane,
				      struct drm_atomic_commit *state)
{
	struct drm_plane_state *old_state = drm_atomic_get_old_plane_state(state,
									   drm_plane);
	struct sprd_dpu *dpu = to_sprd_crtc(old_state->crtc);

	layer_reg_wr(&dpu->ctx, REG_LAY_CTRL, 0x00, old_state->zpos);
}

static void sprd_plane_create_properties(struct sprd_plane *plane, int index)
{
	unsigned int supported_modes = BIT(DRM_MODE_BLEND_PIXEL_NONE) |
				       BIT(DRM_MODE_BLEND_PREMULTI) |
				       BIT(DRM_MODE_BLEND_COVERAGE);

	/* create rotation property */
	drm_plane_create_rotation_property(&plane->base,
					   DRM_MODE_ROTATE_0,
					   DRM_MODE_ROTATE_MASK |
					   DRM_MODE_REFLECT_MASK);

	/* create alpha property */
	drm_plane_create_alpha_property(&plane->base);

	/* create blend mode property */
	drm_plane_create_blend_mode_property(&plane->base, supported_modes);

	/* create zpos property */
	drm_plane_create_zpos_immutable_property(&plane->base, index);
}

static const struct drm_plane_helper_funcs sprd_plane_helper_funcs = {
	.atomic_check = sprd_plane_atomic_check,
	.atomic_update = sprd_plane_atomic_update,
	.atomic_disable = sprd_plane_atomic_disable,
};

static const struct drm_plane_funcs sprd_plane_funcs = {
	.update_plane = drm_atomic_helper_update_plane,
	.disable_plane	= drm_atomic_helper_disable_plane,
	/* no .destroy: drmm_universal_plane_alloc() cleans up (and WARNs/-EINVAL if set) */
	.reset = drm_atomic_helper_plane_reset,
	.atomic_duplicate_state = drm_atomic_helper_plane_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_plane_destroy_state,
};

static struct sprd_plane *sprd_planes_init(struct drm_device *drm, int num_planes)
{
	struct sprd_plane *plane, *primary;
	enum drm_plane_type plane_type;
	int i;

	for (i = 0; i < num_planes; i++) {
		plane_type = (i == 0) ? DRM_PLANE_TYPE_PRIMARY :
					DRM_PLANE_TYPE_OVERLAY;

		plane = drmm_universal_plane_alloc(drm, struct sprd_plane, base,
						   1, &sprd_plane_funcs,
						   layer_fmts, ARRAY_SIZE(layer_fmts),
						   NULL, plane_type, NULL);
		if (IS_ERR(plane)) {
			drm_err(drm, "failed to init drm plane: %d\n", i);
			return plane;
		}

		drm_plane_helper_add(&plane->base, &sprd_plane_helper_funcs);

		sprd_plane_create_properties(plane, i);

		if (i == 0)
			primary = plane;
	}

	return primary;
}

static void sprd_crtc_mode_set_nofb(struct drm_crtc *crtc)
{
	struct sprd_dpu *dpu = to_sprd_crtc(crtc);
	struct drm_display_mode *mode = &crtc->state->adjusted_mode;
	struct drm_encoder *encoder;
	struct sprd_dsi *dsi;

	drm_display_mode_to_videomode(mode, &dpu->ctx.vm);

	/*
	 * ums512: no usable clk/reset providers, so the DPU bus gate, QoS, core
	 * clock and reset are programmed here. This runs before the encoder's
	 * mode_set (DSI/D-PHY bring-up) and before any other DPU register access
	 * of the commit. After the reset the DPU is stopped until sprd_dpu_run().
	 */
	drm_info(dpu->drm, "dpu: mode_set_nofb %dx%d pclk %d kHz\n",
		 mode->hdisplay, mode->vdisplay, mode->clock);
	if (dpu->ctx.soc->has_glue) {
		sprd_ums512_glue(&dpu->ctx.glue, UMS512_GLUE_DPU_ON);
		dpu->ctx.stopped = true;
	}

	drm_for_each_encoder_mask(encoder, crtc->dev,
				  crtc->state->encoder_mask) {
		dsi = encoder_to_dsi(encoder);

		if (dsi->slave->mode_flags & MIPI_DSI_MODE_VIDEO)
			dpu->ctx.if_type = SPRD_DPU_IF_DPI;
		else
			dpu->ctx.if_type = SPRD_DPU_IF_EDPI;
	}

	sprd_dpi_init(dpu);
}

static void sprd_crtc_atomic_enable(struct drm_crtc *crtc,
				    struct drm_atomic_commit *state)
{
	struct sprd_dpu *dpu = to_sprd_crtc(crtc);

	drm_info(dpu->drm, "dpu: crtc atomic_enable (%s)\n",
		 dpu->ctx.irq_poll ? "polled, no irq" : "irq");
	sprd_dpu_init(dpu);

	if (drm_dev_has_vblank(dpu->drm))
		drm_crtc_vblank_on(&dpu->base);
}

static void sprd_crtc_atomic_disable(struct drm_crtc *crtc,
				     struct drm_atomic_commit *state)
{
	struct sprd_dpu *dpu = to_sprd_crtc(crtc);
	struct drm_device *drm = dpu->base.dev;

	drm_info(dpu->drm, "dpu: crtc atomic_disable\n");
	if (drm_dev_has_vblank(dpu->drm))
		drm_crtc_vblank_off(&dpu->base);

	sprd_dpu_fini(dpu);

	spin_lock_irq(&drm->event_lock);
	if (crtc->state->event) {
		drm_crtc_send_vblank_event(crtc, crtc->state->event);
		crtc->state->event = NULL;
	}
	spin_unlock_irq(&drm->event_lock);
}

static void sprd_crtc_atomic_flush(struct drm_crtc *crtc,
				   struct drm_atomic_commit *state)

{
	struct sprd_dpu *dpu = to_sprd_crtc(crtc);
	struct drm_device *drm = dpu->base.dev;

	sprd_dpu_flip(dpu);

	spin_lock_irq(&drm->event_lock);
	if (crtc->state->event) {
		drm_crtc_send_vblank_event(crtc, crtc->state->event);
		crtc->state->event = NULL;
	}
	spin_unlock_irq(&drm->event_lock);
}

static int sprd_crtc_enable_vblank(struct drm_crtc *crtc)
{
	struct sprd_dpu *dpu = to_sprd_crtc(crtc);

	dpu_reg_set(&dpu->ctx, REG_DPU_INT_EN, BIT_DPU_INT_VSYNC);

	return 0;
}

static void sprd_crtc_disable_vblank(struct drm_crtc *crtc)
{
	struct sprd_dpu *dpu = to_sprd_crtc(crtc);

	dpu_reg_clr(&dpu->ctx, REG_DPU_INT_EN, BIT_DPU_INT_VSYNC);
}

static const struct drm_crtc_helper_funcs sprd_crtc_helper_funcs = {
	.mode_set_nofb	= sprd_crtc_mode_set_nofb,
	.atomic_flush	= sprd_crtc_atomic_flush,
	.atomic_enable	= sprd_crtc_atomic_enable,
	.atomic_disable	= sprd_crtc_atomic_disable,
};

/* no .destroy: drmm_crtc_alloc_with_planes() cleans up (and rejects .destroy) */
static const struct drm_crtc_funcs sprd_crtc_funcs = {
	.set_config	= drm_atomic_helper_set_config,
	.page_flip	= drm_atomic_helper_page_flip,
	.reset		= drm_atomic_helper_crtc_reset,
	.atomic_duplicate_state	= drm_atomic_helper_crtc_duplicate_state,
	.atomic_destroy_state	= drm_atomic_helper_crtc_destroy_state,
	.enable_vblank	= sprd_crtc_enable_vblank,
	.disable_vblank	= sprd_crtc_disable_vblank,
};

static struct sprd_dpu *sprd_crtc_init(struct drm_device *drm,
				       struct drm_plane *primary, struct device *dev)
{
	struct device_node *port;
	struct sprd_dpu *dpu;

	dpu = drmm_crtc_alloc_with_planes(drm, struct sprd_dpu, base,
					  primary, NULL,
					&sprd_crtc_funcs, NULL);
	if (IS_ERR(dpu)) {
		drm_err(drm, "failed to init crtc\n");
		return dpu;
	}
	drm_crtc_helper_add(&dpu->base, &sprd_crtc_helper_funcs);

	/*
	 * set crtc port so that drm_of_find_possible_crtcs call works
	 */
	port = of_graph_get_port_by_id(dev->of_node, 0);
	if (!port) {
		drm_err(drm, "failed to found crtc output port for %s\n",
			dev->of_node->full_name);
		return ERR_PTR(-EINVAL);
	}
	dpu->base.port = port;
	of_node_put(port);

	return dpu;
}

static irqreturn_t sprd_dpu_isr(int irq, void *data)
{
	struct sprd_dpu *dpu = data;
	struct dpu_context *ctx = &dpu->ctx;
	u32 reg_val, int_mask = 0, mmu_val = 0;

	/* storm guard: > DPU_IRQ_STORM_LIMIT irqs in 1 s -> mask everything, fall back to polling */
	if (time_after(jiffies, ctx->irq_window + HZ)) {
		ctx->irq_window = jiffies;
		ctx->irq_count = 0;
	}
	if (++ctx->irq_count > DPU_IRQ_STORM_LIMIT) {
		pr_err("sprd-dpu: IRQ STORM (> %d/s): int_en 0x%x sts 0x%x raw 0x%x mmu_en 0x%x mmu_sts 0x%x -> irq disabled, polling\n",
		       DPU_IRQ_STORM_LIMIT, readl(ctx->base + REG_DPU_INT_EN),
		       readl(ctx->base + REG_DPU_INT_STS), readl(ctx->base + REG_DPU_INT_RAW),
		       ctx->soc->r4p0 ? readl(ctx->base + REG_MMU_INT_EN) : 0,
		       ctx->soc->r4p0 ? readl(ctx->base + REG_MMU_INT_STS) : 0);
		writel(0x00, ctx->base + REG_DPU_INT_EN);
		writel(0xffff, ctx->base + REG_DPU_INT_CLR);
		if (ctx->soc->r4p0) {
			writel(0x00, ctx->base + REG_MMU_INT_EN);
			writel(0xff, ctx->base + REG_MMU_INT_CLR);
		}
		ctx->irq_poll = true;
		disable_irq_nosync(irq);
		/* wake any waiter; it times out and the next wait polls */
		ctx->evt_update = true;
		ctx->evt_stop = true;
		wake_up_interruptible_all(&ctx->wait_queue);
		return IRQ_HANDLED;
	}

	if (ctx->soc->r4p0) {
		mmu_val = readl(ctx->base + REG_MMU_INT_STS);
		if (mmu_val) {
			writel(mmu_val, ctx->base + REG_MMU_INT_CLR);
			dpu_reg_clr(ctx, REG_MMU_INT_EN, mmu_val);
			pr_warn_ratelimited("sprd-dpu: mmu int 0x%x cleared + masked\n", mmu_val);
		}
	}

	reg_val = readl(ctx->base + REG_DPU_INT_STS);

	/* disable err interrupt */
	if (reg_val & BIT_DPU_INT_ERR) {
		int_mask |= BIT_DPU_INT_ERR;
		drm_warn(dpu->drm, "Warning: dpu underflow!\n");
	}

	/* dpu update done isr */
	if (reg_val & BIT_DPU_INT_UPDATE_DONE) {
		ctx->evt_update = true;
		wake_up_interruptible_all(&ctx->wait_queue);
	}

	/* dpu stop done isr */
	if (reg_val & BIT_DPU_INT_DONE) {
		ctx->evt_stop = true;
		wake_up_interruptible_all(&ctx->wait_queue);
	}

	if ((reg_val & BIT_DPU_INT_VSYNC) && drm_dev_has_vblank(dpu->drm))
		drm_crtc_handle_vblank(&dpu->base);

	writel(reg_val, ctx->base + REG_DPU_INT_CLR);
	dpu_reg_clr(ctx, REG_DPU_INT_EN, int_mask);

	return IRQ_HANDLED;
}

static int sprd_dpu_context_init(struct sprd_dpu *dpu,
				 struct device *dev)
{
	struct platform_device *pdev = to_platform_device(dev);
	struct dpu_context *ctx = &dpu->ctx;
	int ret;

	if (ctx->soc->has_glue)
		/* "dpu" covers 0x20300000-0x20300fff incl. the IOMMU-VAU at 0x800 */
		ctx->base = devm_platform_ioremap_resource_byname(pdev, "dpu");
	else
		ctx->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(ctx->base)) {
		dev_err(dev, "failed to map dpu registers\n");
		return PTR_ERR(ctx->base);
	}

	ctx->irq = platform_get_irq(pdev, 0);
	if (ctx->irq < 0) {
		dev_err(dev, "dpu: no irq: %d\n", ctx->irq);
		return ctx->irq;
	}

	if (ctx->soc->has_glue) {
		ret = sprd_ums512_glue_map(dev, &ctx->glue);
		if (ret) {
			dev_err(dev, "dpu: glue register map failed: %d\n", ret);
			return ret;
		}
		/* registers are only reachable with dispc-eb on (old kernel may have gated it) */
		sprd_ums512_glue(&ctx->glue, UMS512_GLUE_DPU_ON);
		ctx->stopped = true;
	}

	/* disable and clear interrupts before register dpu IRQ. */
	writel(0x00, ctx->base + REG_DPU_INT_EN);
	writel(ctx->soc->r4p0 ? 0xffff : 0xff, ctx->base + REG_DPU_INT_CLR);
	if (ctx->soc->r4p0) {
		dev_info(dev, "dpu: old mmu_int_en 0x%x mmu_sts 0x%x int_raw 0x%x -> masked\n",
			 readl(ctx->base + REG_MMU_INT_EN), readl(ctx->base + REG_MMU_INT_STS),
			 readl(ctx->base + REG_DPU_INT_RAW));
		writel(0x00, ctx->base + REG_MMU_INT_EN);
		writel(0xff, ctx->base + REG_MMU_INT_CLR);
	}

	init_waitqueue_head(&ctx->wait_queue);
	ctx->irq_window = jiffies;

	if (sprd_dpu_irq_off) {
		ctx->irq_poll = true;
		dev_info(dev, "dpu: irq_off=1: irq %d NOT requested, polling INT_RAW, no vblank irq\n",
			 ctx->irq);
		return 0;
	}

	ret = devm_request_irq(dev, ctx->irq, sprd_dpu_isr,
			       IRQF_TRIGGER_NONE, "DPU", dpu);
	if (ret) {
		dev_err(dev, "failed to register dpu irq handler: %d\n", ret);
		return ret;
	}

	dev_info(dev, "dpu: context ready, irq %d, reg 0x00 = 0x%08x\n", ctx->irq,
		 readl(ctx->base + 0x00));

	return 0;
}

static int sprd_dpu_bind(struct device *dev, struct device *master, void *data)
{
	struct drm_device *drm = data;
	const struct sprd_dpu_soc *soc = of_device_get_match_data(dev);
	struct sprd_dpu *dpu;
	struct sprd_plane *plane;
	int ret;

	dev_info(dev, "dpu: component bind start\n");
	if (!soc) {
		dev_err(dev, "dpu: no match data\n");
		return -ENODEV;
	}

	plane = sprd_planes_init(drm, soc->num_planes);
	if (IS_ERR(plane)) {
		dev_err(dev, "dpu: planes init failed: %ld\n", PTR_ERR(plane));
		return PTR_ERR(plane);
	}

	dpu = sprd_crtc_init(drm, &plane->base, dev);
	if (IS_ERR(dpu)) {
		dev_err(dev, "dpu: crtc init failed: %ld\n", PTR_ERR(dpu));
		return PTR_ERR(dpu);
	}

	dpu->drm = drm;
	dpu->ctx.soc = soc;
	dev_set_drvdata(dev, dpu);

	ret = sprd_dpu_context_init(dpu, dev);
	if (ret) {
		dev_err(dev, "dpu: context init failed: %d\n", ret);
		return ret;
	}

	dev_info(dev, "dpu: component bind done (crtc %u, port %pOF)\n",
		 drm_crtc_index(&dpu->base), dpu->base.port);
	return 0;
}

static const struct component_ops dpu_component_ops = {
	.bind = sprd_dpu_bind,
};

static const struct sprd_dpu_soc sharkl3_dpu_soc = {
	.num_planes = 6,
};

/* cfg1 = awqos_high 0xa << 12 | awqos_low 0xa << 8 | arqos_high 0xd << 4 | arqos_low 0xc | BIT18 | BIT22 */
static const struct sprd_dpu_soc ums512_dpu_soc = {
	.r4p0 = true,
	.num_planes = 4,	/* vendor max_layers; layer 7 is reserved for WB/secure */
	.cfg1 = 0x0044aadc,
	.has_glue = true,
};

static const struct of_device_id dpu_match_table[] = {
	{ .compatible = "sprd,sharkl3-dpu", .data = &sharkl3_dpu_soc },
	{ .compatible = "sprd,ums512-dpu", .data = &ums512_dpu_soc },
	{ /* sentinel */ },
};
MODULE_DEVICE_TABLE(of, dpu_match_table);

static int sprd_dpu_probe(struct platform_device *pdev)
{
	int ret = component_add(&pdev->dev, &dpu_component_ops);

	if (ret)
		dev_err(&pdev->dev, "dpu: component_add failed: %d\n", ret);
	else
		dev_info(&pdev->dev, "dpu: probed, component added\n");
	return ret;
}

static void sprd_dpu_remove(struct platform_device *pdev)
{
	component_del(&pdev->dev, &dpu_component_ops);
}

struct platform_driver sprd_dpu_driver = {
	.probe = sprd_dpu_probe,
	.remove = sprd_dpu_remove,
	.driver = {
		.name = "sprd-dpu-drv",
		.of_match_table = dpu_match_table,
	},
};

MODULE_AUTHOR("Leon He <leon.he@unisoc.com>");
MODULE_AUTHOR("Kevin Tang <kevin.tang@unisoc.com>");
MODULE_DESCRIPTION("Unisoc Display Controller Driver");
MODULE_LICENSE("GPL v2");
