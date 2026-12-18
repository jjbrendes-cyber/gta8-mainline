// SPDX-License-Identifier: GPL-2.0
/*
 * Samsung Galaxy Tab A8 (SM-X200) panel: Himax HX83102E TDDI ("lcd_hx83102e_xy_hsd_mipi_hdp"),
 * 1200x1920, 4-lane MIPI DSI, RGB888, burst video mode, 997 Mbit/s per lane.
 *
 * The init sequence and timings come from the device's own (Samsung/Unisoc) device tree,
 * node /lcds/lcd_hx83102e_xy_hsd_mipi_hdp (58 commands, Unisoc format: type, wait_ms,
 * len16 BE, payload). The same table, sent with the same packet types, brought the panel
 * to power mode 0x9d with the first-stage bring-up driver (gta8-disp.c).
 *
 * Backlight: no PWM; DCS 0x51 with a 12-bit value (0..4095), sent in LP during video
 * blanking (the Unisoc DSI host sets lp_cmd_en for this).
 *
 * Upstream note: mainline has panel-himax-hx83102.c; this panel could become another
 * entry there once the init table is decoded into named HX83102 commands.
 */
#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/of.h>

#include <video/mipi_display.h>

#include <drm/drm_connector.h>
#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>
#include <drm/drm_probe_helper.h>

#include "panel-gta8-hx83102e-init.h"

#define GTA8_BL_MAX		4095
#define GTA8_BL_DEFAULT		0x0676	/* live value on the vendor kernel */

/*
 * 1: send each init command with the packet type from the vendor table (0x39 DCS long
 *    write even for 1-2 byte payloads, 0x05 for sleep-out/display-on) = what was proven
 *    on hardware. 0: use mipi_dsi_dcs_write_buffer() (picks 0x05/0x15/0x39 by length).
 */
static bool exact_types = true;
module_param(exact_types, bool, 0644);
MODULE_PARM_DESC(exact_types, "send init commands with the vendor packet types (default 1)");

struct gta8_panel {
	struct drm_panel base;
	struct mipi_dsi_device *dsi;
	struct gpio_desc *reset, *avdd, *avee;
	bool on;		/* init sent, link usable for DCS 0x51 */
};

static inline struct gta8_panel *to_gta8(struct drm_panel *p)
{
	return container_of(p, struct gta8_panel, base);
}

/* live DT timing0: hfp 40, hsync 12, hbp 16; vfp 224, vsync 12, vbp 28; 166.159 MHz = 60 Hz */
static const struct drm_display_mode gta8_mode = {
	.clock = 166159,
	.hdisplay = 1200,
	.hsync_start = 1200 + 40,
	.hsync_end = 1200 + 40 + 12,
	.htotal = 1200 + 40 + 12 + 16,
	.vdisplay = 1920,
	.vsync_start = 1920 + 224,
	.vsync_end = 1920 + 224 + 12,
	.vtotal = 1920 + 224 + 12 + 28,
	.width_mm = 136,
	.height_mm = 225,
	.type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED,
};

static ssize_t gta8_write_typed(struct gta8_panel *ctx, u8 type, const u8 *buf, u16 len)
{
	struct mipi_dsi_device *dsi = ctx->dsi;
	struct mipi_dsi_msg msg = {
		.channel = dsi->channel,
		.type = type,
		.flags = MIPI_DSI_MSG_USE_LPM,
		.tx_buf = buf,
		.tx_len = len,
	};

	if (!exact_types)
		return mipi_dsi_dcs_write_buffer(dsi, buf, len);

	/* bypasses mipi_dsi_dcs_write_buffer() only to keep the vendor packet type */
	if (!dsi->host || !dsi->host->ops || !dsi->host->ops->transfer)
		return -ENODEV;
	return dsi->host->ops->transfer(dsi->host, &msg);
}

static int gta8_send_init(struct gta8_panel *ctx)
{
	const u8 *b = gta8_panel_init;
	size_t i = 0, n = sizeof(gta8_panel_init);
	int cmds = 0;
	ssize_t ret;

	while (i + 4 <= n) {
		u8 type = b[i], wait = b[i + 1];
		u16 len = (b[i + 2] << 8) | b[i + 3];

		if (!len || i + 4 + len > n)
			return -EINVAL;
		ret = gta8_write_typed(ctx, type, b + i + 4, len);
		if (ret < 0) {
			dev_err(&ctx->dsi->dev, "init cmd %d type 0x%02x (0x%02x) failed: %zd\n",
				cmds, type, b[i + 4], ret);
			return ret;
		}
		if (wait)
			msleep(wait);
		i += 4 + len;
		cmds++;
	}
	dev_info(&ctx->dsi->dev, "sent %d init commands\n", cmds);
	return 0;
}

static void gta8_power_off(struct gta8_panel *ctx)
{
	gpiod_set_value_cansleep(ctx->reset, 0);
	gpiod_set_value_cansleep(ctx->avee, 0);
	usleep_range(2000, 3000);
	gpiod_set_value_cansleep(ctx->avdd, 0);
}

/* link is up in LP command mode here (sprd dsi powers DSI + D-PHY in encoder mode_set) */
static int gta8_prepare(struct drm_panel *panel)
{
	struct gta8_panel *ctx = to_gta8(panel);
	u8 mode = 0;
	int ret;

	dev_info(&ctx->dsi->dev, "prepare: power + reset, then init commands\n");
	gpiod_set_value_cansleep(ctx->avdd, 1);		/* sprd,power-vsp-on-delay = 3 */
	msleep(3);
	gpiod_set_value_cansleep(ctx->avee, 1);		/* vsn-on-delay 8 + reset-delay-vspn 5 */
	msleep(13);
	gpiod_set_value_cansleep(ctx->reset, 1);	/* reset-on-sequence 1,5 0,5 1,60 */
	msleep(5);
	gpiod_set_value_cansleep(ctx->reset, 0);
	msleep(5);
	gpiod_set_value_cansleep(ctx->reset, 1);
	msleep(60);

	ret = gta8_send_init(ctx);
	if (ret) {
		dev_err(&ctx->dsi->dev, "prepare: init sequence failed: %d, powering off\n", ret);
		gta8_power_off(ctx);
		return ret;
	}

	/* diagnostic only, like the bring-up: 0x9c/0x9d = booster/sleep-out/display-on */
	ret = mipi_dsi_set_maximum_return_packet_size(ctx->dsi, 1);
	if (!ret)
		ret = mipi_dsi_dcs_get_power_mode(ctx->dsi, &mode);
	dev_info(&ctx->dsi->dev, "power mode 0x%02x (ret %d, expect 0x9c/0x9d)\n", mode, ret);

	ctx->on = true;
	return 0;
}

static int gta8_disable(struct drm_panel *panel)
{
	struct gta8_panel *ctx = to_gta8(panel);

	/* still in video mode with LP commands allowed; the DSI host goes down next */
	dev_info(&ctx->dsi->dev, "disable: display off + sleep in\n");
	mipi_dsi_dcs_set_display_off(ctx->dsi);
	mipi_dsi_dcs_enter_sleep_mode(ctx->dsi);
	msleep(120);
	ctx->on = false;
	return 0;
}

/* no DSI traffic here: the host is already off */
static int gta8_unprepare(struct drm_panel *panel)
{
	struct gta8_panel *ctx = to_gta8(panel);

	dev_info(&ctx->dsi->dev, "unprepare: power off\n");
	ctx->on = false;
	gta8_power_off(ctx);
	return 0;
}

static int gta8_get_modes(struct drm_panel *panel, struct drm_connector *connector)
{
	return drm_connector_helper_get_modes_fixed(connector, &gta8_mode);
}

static enum drm_panel_orientation gta8_get_orientation(struct drm_panel *panel)
{
	return DRM_MODE_PANEL_ORIENTATION_NORMAL;
}

static const struct drm_panel_funcs gta8_funcs = {
	.prepare = gta8_prepare,
	.disable = gta8_disable,
	.unprepare = gta8_unprepare,
	.get_modes = gta8_get_modes,
	.get_orientation = gta8_get_orientation,
};

/* drm_panel_enable() -> backlight_enable() -> here = "enable" of the panel */
static int gta8_bl_update(struct backlight_device *bl)
{
	struct gta8_panel *ctx = bl_get_data(bl);
	u16 v = backlight_get_brightness(bl);
	u8 buf[3] = { MIPI_DCS_SET_DISPLAY_BRIGHTNESS, (v >> 8) & 0x0f, v & 0xff };
	ssize_t ret;

	if (!ctx->on) {
		/* applied by the next enable; nothing reaches the panel before prepare */
		dev_info(&ctx->dsi->dev, "backlight %u stored, panel not prepared yet\n", v);
		return 0;
	}
	ret = gta8_write_typed(ctx, MIPI_DSI_DCS_LONG_WRITE, buf, sizeof(buf));
	if (ret < 0)
		dev_err(&ctx->dsi->dev, "backlight DCS 0x51 %u failed: %zd\n", v, ret);
	else
		dev_info(&ctx->dsi->dev, "backlight DCS 0x51 = %u sent\n", v);
	return ret < 0 ? ret : 0;
}

static const struct backlight_ops gta8_bl_ops = {
	.options = BL_CORE_SUSPENDRESUME,
	.update_status = gta8_bl_update,
};

static int gta8_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	const struct backlight_properties props = {
		.type = BACKLIGHT_RAW,
		.brightness = GTA8_BL_DEFAULT,
		.max_brightness = GTA8_BL_MAX,
	};
	struct gta8_panel *ctx;
	int ret;

	ctx = devm_drm_panel_alloc(dev, struct gta8_panel, base, &gta8_funcs,
				   DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);
	ctx->dsi = dsi;
	mipi_dsi_set_drvdata(dsi, ctx);

	/* GPIOD_ASIS: don't cut power to a panel the bootloader/old kernel left lit */
	ctx->reset = devm_gpiod_get(dev, "reset", GPIOD_ASIS);
	if (IS_ERR(ctx->reset))
		return dev_err_probe(dev, PTR_ERR(ctx->reset), "reset gpio\n");
	ctx->avdd = devm_gpiod_get(dev, "avdd", GPIOD_ASIS);
	if (IS_ERR(ctx->avdd))
		return dev_err_probe(dev, PTR_ERR(ctx->avdd), "avdd gpio\n");
	ctx->avee = devm_gpiod_get(dev, "avee", GPIOD_ASIS);
	if (IS_ERR(ctx->avee))
		return dev_err_probe(dev, PTR_ERR(ctx->avee), "avee gpio\n");
	gpiod_direction_output(ctx->reset, gpiod_get_value_cansleep(ctx->reset));
	gpiod_direction_output(ctx->avdd, gpiod_get_value_cansleep(ctx->avdd));
	gpiod_direction_output(ctx->avee, gpiod_get_value_cansleep(ctx->avee));

	ctx->base.prepare_prev_first = true;
	ctx->base.backlight = devm_backlight_device_register(dev, dev_name(dev), dev, ctx,
							     &gta8_bl_ops, &props);
	if (IS_ERR(ctx->base.backlight))
		return dev_err_probe(dev, PTR_ERR(ctx->base.backlight), "backlight\n");

	drm_panel_add(&ctx->base);

	dsi->lanes = 4;
	dsi->format = MIPI_DSI_FMT_RGB888;
	dsi->mode_flags = MIPI_DSI_MODE_VIDEO | MIPI_DSI_MODE_VIDEO_BURST | MIPI_DSI_MODE_LPM;
	dsi->hs_rate = 997000000;	/* Hz; 4 x 997 / 24 = 166.17 MHz = pclk (DPI = PHY/6) */
	dsi->lp_rate = 20000000;	/* 20 MHz escape clock */

	ret = mipi_dsi_attach(dsi);
	if (ret) {
		drm_panel_remove(&ctx->base);
		return dev_err_probe(dev, ret, "dsi attach\n");
	}
	dev_info(dev, "probed, attached to DSI host (gpios reset %d avdd %d avee %d)\n",
		 gpiod_get_value_cansleep(ctx->reset), gpiod_get_value_cansleep(ctx->avdd),
		 gpiod_get_value_cansleep(ctx->avee));
	return 0;
}

static void gta8_remove(struct mipi_dsi_device *dsi)
{
	struct gta8_panel *ctx = mipi_dsi_get_drvdata(dsi);

	mipi_dsi_detach(dsi);
	drm_panel_remove(&ctx->base);
}

static const struct of_device_id gta8_of_match[] = {
	{ .compatible = "samsung,gta8-hx83102e" },
	{ }
};
MODULE_DEVICE_TABLE(of, gta8_of_match);

static struct mipi_dsi_driver gta8_driver = {
	.probe = gta8_probe,
	.remove = gta8_remove,
	.driver = {
		.name = "panel-gta8-hx83102e",
		.of_match_table = gta8_of_match,
	},
};
module_mipi_dsi_driver(gta8_driver);

MODULE_DESCRIPTION("Samsung Galaxy Tab A8 Himax HX83102E DSI panel");
MODULE_LICENSE("GPL");
