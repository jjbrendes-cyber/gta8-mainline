// READ-ONLY: dump the sc2730 PMIC watchdog registers twice, 1 s apart, then refuse to stay loaded.
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/of.h>
#include <linux/delay.h>
static const char *nm[] = {"LOAD_LOW","LOAD_HIGH","CTRL","INT_CLR","INT_RAW","INT_MSK","CNT_LOW","CNT_HIGH","LOCK","0x24","0x28","IRQ_LOAD_LOW","IRQ_LOAD_HIGH","0x34"};
static int __init pd_init(void)
{
	struct device *d = bus_find_device_by_name(&platform_bus_type, NULL, "sc27xx-wdt");
	struct regmap *rm; u32 base = 0, v; int i, pass;
	if (!d) { pr_info("gta8-pmicdump: no sc27xx-wdt\n"); return -ENODEV; }
	rm = dev_get_regmap(d->parent, NULL);
	of_property_read_u32(d->of_node, "reg", &base);
	pr_info("gta8-pmicdump: dev %s parent %s base 0x%x regmap %p\n", dev_name(d), d->parent ? dev_name(d->parent) : "-", base, rm);
	if (!rm) { put_device(d); return -ENODEV; }
	for (pass = 0; pass < 2; pass++) {
		for (i = 0; i < ARRAY_SIZE(nm); i++) {
			v = 0xdead; regmap_read(rm, base + i * 4, &v);
			pr_info("gta8-pmicdump: p%d 0x%02x %-13s = 0x%04x\n", pass, base + i * 4, nm[i], v);
		}
		if (!pass) msleep(1000);
	}
	put_device(d);
	return -EAGAIN;	/* never stays loaded */
}
module_init(pd_init);
MODULE_LICENSE("GPL");
