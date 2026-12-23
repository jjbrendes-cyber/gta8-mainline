#!/bin/bash
# Mainline: temperature sensors (sprd_thermal + our read-only fuse copy). Undo: rm drivers/nvmem/gta8-efuse.c, Makefile line,
# git checkout drivers/thermal/sprd_thermal.c
set -e
T=/path/to/gta8-mainline/mainline/thermal
cd ~/code/mainline
tr -d '\r' < $T/gta8-efuse.c > drivers/nvmem/gta8-efuse.c
grep -q gta8-efuse drivers/nvmem/Makefile || echo 'obj-y += gta8-efuse.o' >> drivers/nvmem/Makefile
# sprd_thm_cal_read copies only the cell's bytes: the sign variable must start at 0
grep -q 'u32 val = 0;' drivers/thermal/sprd_thermal.c || python3 - <<'PY'
p='drivers/thermal/sprd_thermal.c'; t=open(p).read()
i=t.index('static int sprd_thm_probe('); j=t.index('	u32 val;\n',i)
t=t[:j]+'	u32 val = 0;\n'+t[j+len('	u32 val;\n'):]
open(p,'w').write(t)
PY
# upstream bug: sprd_thm_para_config writes the register offsets instead of the _DATA values (vendor 0x800 / 0x10)
sed -i 's/SPRD_THM_DET_PERIOD_MASK, SPRD_THM_DET_PERIOD);/SPRD_THM_DET_PERIOD_MASK, SPRD_THM_DET_PERIOD_DATA);/; s/SPRD_THM_MON_PERIOD_MASK, SPRD_THM_MON_PERIOD);/SPRD_THM_MON_PERIOD_MASK, SPRD_THM_MON_PERIOD_DATA);/' drivers/thermal/sprd_thermal.c
[ $(grep -cE 'PERIOD_MASK, SPRD_THM_(DET|MON)_PERIOD_DATA' drivers/thermal/sprd_thermal.c) = 2 ] || { echo THERMAL_PATCH_FAILED; exit 1; }
echo THERMAL_ADDED
