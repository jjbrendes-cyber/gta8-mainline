// READ-ONLY: dump the AP watchdog (0x322f0000, sprd wdt-r2p0) registers twice, 1 s apart. Never stays loaded.
#include <linux/module.h>
#include <linux/io.h>
#include <linux/delay.h>
static int __init in(void)
{
	void __iomem *p = ioremap(0x322f0000, 0x40);
	int pass, i;
	if (!p) return -ENOMEM;
	for (pass = 0; pass < 2; pass++) {
		for (i = 0; i < 0x38; i += 4)
			pr_info("gta8-wdtdump: p%d +0x%02x = 0x%08x\n", pass, i, readl(p + i));
		if (!pass) msleep(1000);
	}
	iounmap(p);
	return -EAGAIN;
}
module_init(in);
MODULE_LICENSE("GPL");
