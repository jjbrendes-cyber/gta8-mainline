#!/bin/bash
# TEMPORARY (test 10): print which clock ss->clk is + its enable count/hw state, then force SPI0 eb (bit5)
# via the set register 0x71001000 and retry the CTL0 read. Undo: git checkout drivers/spi/spi-sprd.c
set -e
cd ~/code/kernel-gta8
F=drivers/spi/spi-sprd.c
grep -q GTA8_REGS2 $F && { echo already; exit 0; }
python3 - "$F" <<'PY'
import sys
p=sys.argv[1]; s=open(p).read()
old='''		gta8_try("apb-reg-eb"); gta8_try("spi0-lfin-eb");
'''
new='''		/* GTA8_REGS2 */
		pr_info("gta8-dbg: ss->clk=%s count=%u hw_on=%d\\n", __clk_get_name(ss->clk),
			__clk_get_enable_count(ss->clk), __clk_is_enabled(ss->clk));
		{ struct clk *e = __clk_lookup("spi0-eb");
		  pr_info("gta8-dbg: spi0-eb lookup=%p same=%d count=%u\\n", e, e == clk_get_parent(ss->clk) || (e && !strcmp(__clk_get_name(e), __clk_get_name(ss->clk))), e ? __clk_get_enable_count(e) : 0); }
		{ void __iomem *sr = ioremap(0x71001000, 4); if (sr) { writel(BIT(5), sr); iounmap(sr); } }
		pr_info("gta8-dbg: forced bit5 via 0x71001000\\n");
'''
assert s.count(old)==1; s=s.replace(old,new,1)
open(p,'w').write(s)
PY
grep -c gta8 $F
