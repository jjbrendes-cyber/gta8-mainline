#!/bin/bash
# TEMPORARY instrumentation (test 8): markers + dsb around spi_set_cs paths in spi core.
# Undo: cd ~/code/kernel-gta8 && git checkout drivers/spi/spi.c
set -e
cd ~/code/kernel-gta8
F=drivers/spi/spi.c
grep -q GTA8_DBG $F && { echo already; exit 0; }
n=$(grep -n '^static void spi_set_cs(struct spi_device \*spi, bool enable)' $F | cut -d: -f1)
sed -n "$n,$((n+20))p" $F
python3 - "$F" <<'PY'
import sys,re
p=sys.argv[1]; s=open(p).read()
i=s.index('static void spi_set_cs(struct spi_device *spi, bool enable)')
j=s.index('\n}\n',i)
body=s[i:j]
body=body.replace('{\n','{\n\tdsb(sy); isb(); pr_info("gta8-dbg: spi_set_cs %s cs_gpio=%d set_cs=%ps\\n", dev_name(&spi->dev), spi->cs_gpio, spi->controller->set_cs); /* GTA8_DBG */\n',1)
body=body+'\n\tdsb(sy); isb(); pr_info("gta8-dbg: spi_set_cs done\\n");'
s=s[:i]+body+s[j:]
open(p,'w').write(s)
PY
grep -q 'asm/barrier.h' $F || sed -i '0,/#include <linux\/kernel.h>/s//#include <linux\/kernel.h>\n#include <asm\/barrier.h>/' $F
n=$(grep -n '^static void spi_set_cs' $F | cut -d: -f1); sed -n "$n,$((n+25))p" $F
