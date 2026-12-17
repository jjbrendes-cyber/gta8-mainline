// Read-only register dump for kexec debugging (GTA8). Reads clock/gate/reset control registers only,
// never device registers of possibly-gated blocks. Load, read dmesg, rmmod.
#include <linux/module.h>
#include <linux/io.h>
static const struct { u32 base, off; const char *name; } r[] = {
	{0x71000000, 0x00, "apapb eb"}, {0x71000000, 0x04, "apapb rst"},
	{0x71000000, 0x08, "apapb +08"}, {0x71000000, 0x0c, "apapb +0c"},
	{0x71000000, 0x10, "apapb +10"}, {0x71000000, 0x14, "apapb +14"},
	{0x71000000, 0x18, "apapb +18"}, {0x71000000, 0x1c, "apapb +1c"},
	{0x71000000, 0x20, "apapb +20"}, {0x71000000, 0x24, "apapb +24"},
	{0x20200000, 0x20, "apclk ap-apb sel"}, {0x20200000, 0x48, "apclk spi0 sel"},
	{0x20200000, 0x4c, "apclk spi0 div"},
	{0x20100000, 0x00, "apahb eb"}, {0x20100000, 0x04, "apahb rst"},
};
static int __init rd_init(void)
{
	int i;
	for (i = 0; i < ARRAY_SIZE(r); i++) {
		void __iomem *p = ioremap(r[i].base + r[i].off, 4);
		if (!p) continue;
		pr_info("gta8-regdump: %-18s 0x%08x = 0x%08x\n", r[i].name, r[i].base + r[i].off, readl(p));
		iounmap(p);
	}
	return 0;
}
static void __exit rd_exit(void) {}
module_init(rd_init); module_exit(rd_exit);
MODULE_LICENSE("GPL");
