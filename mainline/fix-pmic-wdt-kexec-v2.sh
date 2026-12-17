#!/bin/bash
# v2 of GTA8_KEXEC_PWDT (needs fix-pmic-wdt-kexec.sh first). Test 21 A/B proved Linux writing the PMIC wdt
# load regs caused the ~93 s AP-watchdog lockups (tests 19-20). Now: NO PMIC writes. tablet-jump.sh sends
# "watchdog rstoff" to PM_SYS before the jump instead; this timer just reboots a kexec boot after
# gta8_kexec_wdt_secs (default 1200, 0 = never) so a test always ends back on the normal kernel.
# Undo: cd ~/code/kernel-gta8 && git checkout drivers/spi/spi-sprd-adi.c, then re-run fix-pmic-wdt-kexec.sh if wanted.
set -e
cd ~/code/kernel-gta8
F=drivers/spi/spi-sprd-adi.c
grep -q 'GTA8_KEXEC_PWDT v2' $F && { echo already applied; exit 0; }
python3 - "$F" <<'PY'
import sys,re
p=sys.argv[1]; s=open(p).read()
a=s.index('static void gta8_pwdt_fn(struct work_struct *w)\n{')
b=s.index('static void sprd_adi_set_wdt_rst_mode(struct sprd_adi *sadi)')
new='''static void gta8_pwdt_fn(struct work_struct *w)
{
	/* GTA8_KEXEC_PWDT v2: no PMIC writes; reboot a kexec boot after gta8_kexec_wdt_secs */
	if (!gta8_pwdt_sadi || !gta8_kexec_booted)
		return;
	if (!gta8_pwdt_start) {
		gta8_pwdt_start = jiffies;
		pr_info("gta8-kexec: safety reboot timer armed (%d s; 0 = off)\\n", gta8_kexec_wdt_secs);
	}
	if (gta8_kexec_wdt_secs > 0 &&
	    time_after(jiffies, gta8_pwdt_start + (unsigned long)gta8_kexec_wdt_secs * HZ)) {
		pr_emerg("gta8-kexec: safety time up, rebooting to the normal kernel\\n");
		emergency_restart();
		return;
	}
	schedule_delayed_work(&gta8_pwdt_work, 10 * HZ);
}

'''
s=s[:a]+new+s[b:]
if '#include <linux/reboot.h>' not in s:
    s=s.replace('#include <linux/module.h>','#include <linux/module.h>\n#include <linux/reboot.h>',1)
open(p,'w').write(s)
PY
grep -n 'GTA8_KEXEC_PWDT\|emergency_restart\|linux/reboot.h' $F
echo PATCHED
