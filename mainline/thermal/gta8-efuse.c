// SPDX-License-Identifier: GPL-2.0
/*
 * Galaxy Tab A8 (UMS512): read-only nvmem for the fuse copy the bootloader leaves in on-chip RAM (0x800, words from
 * +4). Never touches the fuse controller, so it can't program anything. Vendor: drivers/nvmem/sprd_cache_efuse.c.
 * Checked live Dec 22: calibration bytes 0x50..0x5f present after a cold boot.
 */
#include <linux/io.h>
#include <linux/module.h>
#include <linux/nvmem-provider.h>
#include <linux/platform_device.h>

#define EFUSE_WORDS	24

static int gta8_efuse_read(void *ctx, unsigned int off, void *val, size_t bytes)
{
	void __iomem *base = ctx;
	u8 *d = val;

	while (bytes--) {
		*d++ = readl(base + 4 + (off & ~3)) >> ((off & 3) * 8);
		off++;
	}
	return 0;
}

static int gta8_efuse_probe(struct platform_device *pdev)
{
	struct resource *res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	struct nvmem_config c = {
		.dev = &pdev->dev, .name = "gta8-efuse", .read_only = true, .stride = 1, .word_size = 1,
		.size = EFUSE_WORDS * 4, .reg_read = gta8_efuse_read, .add_legacy_fixed_of_cells = true,
	};
	void __iomem *base;
	u32 a, b;

	if (!res)
		return -EINVAL;
	base = devm_ioremap(&pdev->dev, res->start, resource_size(res));
	if (!base)
		return -ENOMEM;
	/* thermal calibration words 14 + 15: empty or all ones = no fuse copy, better no sensors than wrong ones */
	a = readl(base + 4 + 14 * 4);
	b = readl(base + 4 + 15 * 4);
	if (!a || !b || a == ~0u || b == ~0u) {
		dev_err(&pdev->dev, "no fuse copy from the bootloader (0x%08x 0x%08x)\n", a, b);
		return -ENODEV;
	}
	c.priv = (void __force *)base;
	return PTR_ERR_OR_ZERO(devm_nvmem_register(&pdev->dev, &c));
}

static const struct of_device_id gta8_efuse_match[] = { { .compatible = "samsung,gta8-cache-efuse" }, { } };
static struct platform_driver gta8_efuse_driver = {
	.probe = gta8_efuse_probe,
	.driver = { .name = "gta8-efuse", .of_match_table = gta8_efuse_match },
};
builtin_platform_driver(gta8_efuse_driver);
