#!/bin/bash
# kexec fix 5: the Wi-Fi/BT chip (marlin3, WCN) keeps running its old firmware across kexec (CHIP_EN and
# power rails stay on), so the new kernel's SDIO scan/boot fails (CP2 assert, CMD52 errors - test 15) and
# drivers that assume it is up crash (tests 16/17). In a kexec boot, marlin_probe now holds RESET + pulls
# CHIP_EN low for 200 ms = cold chip, then the normal power-on sequence runs as on a real boot.
# Kexec detection: global gta8_kexec_booted, set by the sharkl5pro clock driver (GTA8_KEXEC_DISP code).
# Undo: cd ~/code/kernel-gta8 && git checkout drivers/misc/sprdwcn/platform/wcn_boot.c drivers/clk/sprd/sharkl5pro-clk.c
#       (then re-run the fix-clk-* scripts)
set -e
cd ~/code/kernel-gta8
C=drivers/clk/sprd/sharkl5pro-clk.c
W=drivers/misc/sprdwcn/platform/wcn_boot.c
grep -q GTA8_KEXEC_WCN $W && { echo already; exit 0; }
python3 - "$C" "$W" <<'PY'
import sys
c,w=sys.argv[1],sys.argv[2]
s=open(c).read()
old='static bool gta8_kexec_boot(void)\n{'
assert s.count(old)==1
s=s.replace(old,'bool gta8_kexec_booted; /* GTA8_KEXEC_WCN: read by other drivers */\nEXPORT_SYMBOL(gta8_kexec_booted);\n\n'+old,1)
old2='\tif (cached)\n\t\tpr_info("gta8-kexec: kexec boot detected'
assert s.count(old2)==1
s=s.replace(old2,'\tgta8_kexec_booted = cached;\n'+old2,1)
open(c,'w').write(s)
t=open(w).read()
old3='''	if (gpio_is_valid(marlin_dev->reset))
		gpio_direction_output(marlin_dev->reset, 0);
	init_completion(&ge2_completion);'''
assert t.count(old3)==1
new3='''	if (gpio_is_valid(marlin_dev->reset))
		gpio_direction_output(marlin_dev->reset, 0);
	/* GTA8_KEXEC_WCN: cold-reset the chip after kexec (old firmware still running) */
	{
		extern bool gta8_kexec_booted;
		if (gta8_kexec_booted) {
			pr_info("gta8-kexec: WCN cold reset (chip_en low 200 ms)\\n");
			marlin_chip_en(false, false);
			msleep(200);
		}
	}
	init_completion(&ge2_completion);'''
t=t.replace(old3,new3,1)
open(w,'w').write(t)
PY
grep -n "gta8_kexec_booted" $C $W
