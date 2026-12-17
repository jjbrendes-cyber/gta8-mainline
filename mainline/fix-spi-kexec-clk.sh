#!/bin/bash
# kexec fix 3: sprd-spi only set_parent()s its "spi" clock and never enables it, relying on the bootloader
# having left the source (TWPLL 192M gate) running. After kexec the old kernel had gated it -> SError on
# first SPI register read (chipselect during controller registration). Enable the clock in clk_init.
# Undo: cd ~/code/kernel-gta8 && git checkout drivers/spi/spi-sprd.c  (also drops debug-spi-probe.sh)
set -e
cd ~/code/kernel-gta8
F=drivers/spi/spi-sprd.c
grep -q GTA8_KEXEC_SPI $F && { echo already applied; exit 0; }
python3 - "$F" <<'PY'
import sys
p=sys.argv[1]; s=open(p).read()
old='''	if (!clk_set_parent(clk_spi, clk_parent))
		ss->src_clk = clk_get_rate(clk_spi);
	else
		ss->src_clk = SPRD_SPI_DEFAULT_SOURCE;
'''
new=old+'''
	/* GTA8_KEXEC_SPI: keep the functional clock (and its PLL gate) on ourselves */
	if (clk_spi && clk_prepare_enable(clk_spi))
		dev_warn(&pdev->dev, "gta8-kexec: could not enable spi clock\\n");
'''
assert s.count(old)==1; s=s.replace(old,new,1)
open(p,'w').write(s)
PY
grep -n GTA8_KEXEC_SPI $F
