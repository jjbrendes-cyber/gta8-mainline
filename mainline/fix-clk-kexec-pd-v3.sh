#!/bin/bash
# v3: kexec test 3 showed the MM domain powers on (status MM field 0 after 1 ms) but MM register access
# still SErrors: MM's own bus clocks (mm_ahb/mm_mtx) live INSIDE mm_clk, which the bootloader sets up.
# So: if the MM domain is found FORCED OFF at probe (= we came in via kexec; the bootloader always
# leaves it on), skip the MM clock controllers (mm-clk, mm-gate) without touching them. Camera/JPEG
# won't work in a kexec'd vendor kernel - not needed for the mainline path. GPU keeps the v2 power-on+wait.
# Undo: cd ~/code/kernel-gta8 && git checkout drivers/clk/sprd/sharkl5pro-clk.c
set -e
cd ~/code/kernel-gta8
F=drivers/clk/sprd/sharkl5pro-clk.c
grep -q GTA8_KEXEC_PD_V3 $F && { echo already v3; exit 0; }
grep -q GTA8_KEXEC_PD_V2 $F || { echo "apply v1+v2 first"; exit 1; }
python3 - "$F" <<'PY'
import sys
p=sys.argv[1]; s=open(p).read()
old='''		st->orig = val;
		if (val & (args[1] | st->autobit)) {'''
new='''		st->orig = val;
		/* GTA8_KEXEC_PD_V3: MM forced off at probe = kexec boot; don't touch MM */
		if (args[0] == 0x24 && (val & args[1])) {
			dev_warn(dev, "gta8-kexec: MM domain forced off (0x%x) = kexec boot, skipping MM clocks\\n", val);
			st->rm = NULL;
			return -ENODEV;
		}
		if (val & (args[1] | st->autobit)) {'''
assert s.count(old)==1; s=s.replace(old,new,1)
open(p,'w').write(s)
PY
git diff --stat drivers/clk/sprd/sharkl5pro-clk.c
