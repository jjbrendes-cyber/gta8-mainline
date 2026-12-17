#!/bin/bash
# TEMPORARY (test 9): in sprd_spi_probe after pm_runtime_get_sync: dump gate/clock regs, enable
# apb-reg-eb + spi0-lfin-eb (kexec boot only), dump again, then a guarded test read of SPI CTL0.
# Undo: cd ~/code/kernel-gta8 && git checkout drivers/spi/spi-sprd.c  (drops all SPI debug + fix 3; reapply fix-spi-kexec-clk.sh if wanted)
set -e
cd ~/code/kernel-gta8
F=drivers/spi/spi-sprd.c
grep -q GTA8_REGS $F && { echo already; exit 0; }
python3 - "$F" <<'PY'
import sys
p=sys.argv[1]; s=open(p).read()
helper='''
/* GTA8_REGS */
#include <linux/clk-provider.h>
static void gta8_dump(const char *tag)
{
	static const u32 a[] = { 0x71000000, 0x71000004, 0x20200020, 0x20200048, 0x2020004c };
	int i;
	for (i = 0; i < ARRAY_SIZE(a); i++) {
		void __iomem *p = ioremap(a[i], 4);
		if (p) { pr_info("gta8-dbg: %s 0x%08x = 0x%08x\\n", tag, a[i], readl(p)); iounmap(p); }
	}
}
static void gta8_try(const char *n)
{
	struct clk *c = __clk_lookup(n);
	pr_info("gta8-dbg: enable %s -> %d\\n", n, c ? clk_prepare_enable(c) : -99);
}
'''
anchor='static int sprd_spi_probe(struct platform_device *pdev)'
s=s.replace(anchor, helper+anchor,1)
old='\tGTA8_STEP("pm_runtime_get_sync");\n'
assert s.count(old)==1
new=old+'''	if (!strcmp(dev_name(&pdev->dev), "70800000.spi")) {
		gta8_dump("pre");
		gta8_try("apb-reg-eb"); gta8_try("spi0-lfin-eb");
		gta8_dump("post");
		dsb(sy); isb();
		pr_info("gta8-dbg: test read CTL0...\\n");
		pr_info("gta8-dbg: CTL0 = 0x%08x\\n", readl(ss->base + SPRD_SPI_CTL0));
		dsb(sy); isb();
		pr_info("gta8-dbg: CTL0 read survived\\n");
	}
'''
s=s.replace(old,new,1)
open(p,'w').write(s)
PY
grep -c gta8 $F
