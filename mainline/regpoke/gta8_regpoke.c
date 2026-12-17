// GTA8 test: which AP-APB enable bits (0x71000000) can Linux set? Each currently-off bit is set via
// +0x1000 and immediately cleared via +0x2000. Does NOT touch any device registers.
#include <linux/module.h>
#include <linux/io.h>
#include <linux/delay.h>
static int __init rp_init(void)
{
	void __iomem *b = ioremap(0x71000000, 0x3000);
	u32 v0, stuck = 0, ok = 0; int i;
	if (!b) return -ENOMEM;
	v0 = readl(b);
	for (i = 0; i < 32; i++) {
		if (v0 & BIT(i)) continue;
		writel(BIT(i), b + 0x1000); udelay(2);
		if (readl(b) & BIT(i)) ok |= BIT(i); else stuck |= BIT(i);
		writel(BIT(i), b + 0x2000); udelay(2);
	}
	pr_info("gta8-regpoke: eb before 0x%08x settable 0x%08x NOT-settable 0x%08x after 0x%08x\n", v0, ok, stuck, readl(b));
	iounmap(b);
	return 0;
}
static void __exit rp_exit(void) {}
module_init(rp_init); module_exit(rp_exit);
MODULE_LICENSE("GPL");
