// SPDX-License-Identifier: GPL-2.0
/*
 * Galaxy Tab A8 (SM-X200) panel: Himax HX83102E TDDI, 1200x1920, 4-lane MIPI DSI video mode.
 * Init sequence and timings copied from the device's own (Samsung/Unisoc) device tree,
 * node /lcds/lcd_hx83102e_xy_hsd_mipi_hdp. Backlight = DCS 0x51, 12-bit (level 0-255 -> value*16).
 */
#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/of.h>
#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>
#include <drm/drm_connector.h>
#include <drm/drm_probe_helper.h>
#include "gta8_panel_init.h"

struct gta8_panel {
	struct drm_panel base;
	struct mipi_dsi_device *dsi;
	struct gpio_desc *reset, *avdd, *avee;
};

static inline struct gta8_panel *to_gta8(struct drm_panel *p)
{
	return container_of(p, struct gta8_panel, base);
}

static const struct drm_display_mode gta8_mode = {
	.clock = 166159,
	.hdisplay = 1200, .hsync_start = 1200 + 40, .hsync_end = 1200 + 40 + 12, .htotal = 1200 + 40 + 12 + 16,
	.vdisplay = 1920, .vsync_start = 1920 + 224, .vsync_end = 1920 + 224 + 12, .vtotal = 1920 + 224 + 12 + 28,
	.width_mm = 136, .height_mm = 225,
	.type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED,
};

static int gta8_send_init(struct gta8_panel *ctx)
{
	const u8 *b = gta8_panel_init;
	size_t i = 0, n = sizeof(gta8_panel_init);
	int ret, cmds = 0;

	while (i + 4 <= n) {
		u8 wait = b[i + 1];
		u16 len = (b[i + 2] << 8) | b[i + 3];

		if (i + 4 + len > n)
			return -EINVAL;
		ret = mipi_dsi_dcs_write_buffer(ctx->dsi, b + i + 4, len);
		if (ret < 0) {
			dev_err(&ctx->dsi->dev, "init cmd %d (0x%02x) failed: %d\n", cmds, b[i + 4], ret);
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

static int gta8_prepare(struct drm_panel *panel)
{
	struct gta8_panel *ctx = to_gta8(panel);
	u8 mode = 0;
	int ret;

	gpiod_set_value_cansleep(ctx->avdd, 1);	/* sprd,power-vsp-on-delay = 3 */
	msleep(3);
	gpiod_set_value_cansleep(ctx->avee, 1);	/* sprd,power-vsn-on-delay = 8 */
	msleep(8);
	msleep(5);				/* sprd,reset-delay-vspn-ms */
	gpiod_set_value_cansleep(ctx->reset, 1);	/* reset-on-sequence 1,5 0,5 1,60 */
	msleep(5);
	gpiod_set_value_cansleep(ctx->reset, 0);
	msleep(5);
	gpiod_set_value_cansleep(ctx->reset, 1);
	msleep(60);

	ctx->dsi->mode_flags |= MIPI_DSI_MODE_LPM;
	ret = gta8_send_init(ctx);
	if (ret)
		return ret;
	ret = mipi_dsi_dcs_get_power_mode(ctx->dsi, &mode);
	dev_info(&ctx->dsi->dev, "panel power mode read: ret %d mode 0x%02x (expect 0x9c/0x9d)\n", ret, mode);
	return 0;
}

static int gta8_unprepare(struct drm_panel *panel)
{
	struct gta8_panel *ctx = to_gta8(panel);

	mipi_dsi_dcs_set_display_off(ctx->dsi);
	mipi_dsi_dcs_enter_sleep_mode(ctx->dsi);
	msleep(120);
	gpiod_set_value_cansleep(ctx->reset, 0);
	gpiod_set_value_cansleep(ctx->avee, 0);
	msleep(2);
	gpiod_set_value_cansleep(ctx->avdd, 0);
	return 0;
}

static int gta8_get_modes(struct drm_panel *panel, struct drm_connector *connector)
{
	return drm_connector_helper_get_modes_fixed(connector, &gta8_mode);
}

static const struct drm_panel_funcs gta8_funcs = {
	.prepare = gta8_prepare,
	.unprepare = gta8_unprepare,
	.get_modes = gta8_get_modes,
};

static int gta8_bl_update(struct backlight_device *bl)
{
	struct mipi_dsi_device *dsi = bl_get_data(bl);
	u16 v = backlight_get_brightness(bl) * 16;
	u8 buf[3] = { 0x51, (v >> 8) & 0x0f, v & 0xff };

	return mipi_dsi_dcs_write_buffer(dsi, buf, sizeof(buf)) < 0 ? -EIO : 0;
}

static const struct backlight_ops gta8_bl_ops = {
	.update_status = gta8_bl_update,
};

static int gta8_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	const struct backlight_properties props = {
		.type = BACKLIGHT_RAW, .brightness = 102, .max_brightness = 255,
	};
	struct gta8_panel *ctx;
	int ret;

	ctx = devm_drm_panel_alloc(dev, __typeof(*ctx), base, &gta8_funcs, DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);
	ctx->dsi = dsi;
	mipi_dsi_set_drvdata(dsi, ctx);

	ctx->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(ctx->reset))
		return dev_err_probe(dev, PTR_ERR(ctx->reset), "reset gpio\n");
	ctx->avdd = devm_gpiod_get(dev, "avdd", GPIOD_OUT_LOW);
	if (IS_ERR(ctx->avdd))
		return dev_err_probe(dev, PTR_ERR(ctx->avdd), "avdd gpio\n");
	ctx->avee = devm_gpiod_get(dev, "avee", GPIOD_OUT_LOW);
	if (IS_ERR(ctx->avee))
		return dev_err_probe(dev, PTR_ERR(ctx->avee), "avee gpio\n");

	ctx->base.prepare_prev_first = true;	/* DSI link up (LP-11) before panel init */
	ctx->base.backlight = devm_backlight_device_register(dev, dev_name(dev), dev, dsi, &gta8_bl_ops, &props);
	if (IS_ERR(ctx->base.backlight))
		return PTR_ERR(ctx->base.backlight);
	drm_panel_add(&ctx->base);

	dsi->lanes = 4;
	dsi->format = MIPI_DSI_FMT_RGB888;
	dsi->mode_flags = MIPI_DSI_MODE_VIDEO | MIPI_DSI_MODE_VIDEO_BURST | MIPI_DSI_MODE_LPM;
	ret = mipi_dsi_attach(dsi);
	if (ret) {
		drm_panel_remove(&ctx->base);
		return dev_err_probe(dev, ret, "dsi attach\n");
	}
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
	.driver = { .name = "panel-gta8-hx83102e", .of_match_table = gta8_of_match },
};
module_mipi_dsi_driver(gta8_driver);
MODULE_DESCRIPTION("Galaxy Tab A8 HX83102E panel");
MODULE_LICENSE("GPL");
