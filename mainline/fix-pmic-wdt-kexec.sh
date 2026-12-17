#!/bin/bash
# kexec fix (GTA8_KEXEC_PWDT): after a kexec jump nobody feeds the PMIC (sc2730) watchdog
# (the PM_SYS CM4 sbuf link is "not ready"), so it resets the tablet (test 15: 160 s, test 18: 480 s,
# with Wi-Fi up). On kexec boots only, Linux feeds it itself every 20 s with a 60 s load.
# Safety net kept: if the kernel hangs, feeding stops -> reset in <=60 s. And after
# gta8_kexec_wdt_secs (default 1200 s; 0 = forever) feeding stops on purpose -> reset -> normal kernel.
# Tune live: /sys/module/spi_sprd_adi/parameters/gta8_kexec_wdt_secs
# Undo: cd ~/code/kernel-gta8 && git checkout drivers/spi/spi-sprd-adi.c
set -e
cd ~/code/kernel-gta8
F=drivers/spi/spi-sprd-adi.c
grep -q GTA8_KEXEC_PWDT $F && { echo already applied; exit 0; }
grep -n 'static int sprd_adi_write(' $F
python3 - "$F" <<'PY'
import sys
p=sys.argv[1]; s=open(p).read()
helper = r'''
/* GTA8_KEXEC_PWDT: feed the PMIC watchdog ourselves after a kexec jump */
extern bool gta8_kexec_booted;
static struct sprd_adi *gta8_pwdt_sadi;
static unsigned long gta8_pwdt_start;
static int gta8_kexec_wdt_secs = 1200;
module_param(gta8_kexec_wdt_secs, int, 0644);
static void gta8_pwdt_fn(struct work_struct *w);
static DECLARE_DELAYED_WORK(gta8_pwdt_work, gta8_pwdt_fn);
static void gta8_pwdt_fn(struct work_struct *w)
{
	struct sprd_adi *s = gta8_pwdt_sadi;
	unsigned long b;
	u32 ld = 60 * 32768;

	if (!s || !gta8_kexec_booted)
		return;
	if (!gta8_pwdt_start) {
		gta8_pwdt_start = jiffies;
		pr_info("gta8-kexec: feeding PMIC watchdog from Linux (safety stop after %d s)\n",
			gta8_kexec_wdt_secs);
	}
	if (gta8_kexec_wdt_secs > 0 &&
	    time_after(jiffies, gta8_pwdt_start + (unsigned long)gta8_kexec_wdt_secs * HZ)) {
		pr_emerg("gta8-kexec: safety time up, stop feeding PMIC watchdog -> reset within 60 s\n");
		return;
	}
	b = s->slave_pbase + s->data->wdt_base;
	sprd_adi_write(s, b + 0x20, 0xe551);		/* unlock */
	sprd_adi_write(s, b + 0x4, ld >> 16);		/* LOAD_HIGH */
	sprd_adi_write(s, b + 0x0, ld & 0xffff);	/* LOAD_LOW */
	sprd_adi_write(s, b + 0x20, (~0xe551) & 0xffff);	/* lock */
	schedule_delayed_work(&gta8_pwdt_work, 20 * HZ);
}
'''
anchor='static void sprd_adi_set_wdt_rst_mode(struct sprd_adi *sadi)'
assert s.count(anchor)==1
s=s.replace(anchor, helper+'\n'+anchor)
old='''			dev_err(&pdev->dev, "can not register restart handler\\n");
			goto put_ctlr;
		}
	}

	return 0;'''
assert s.count(old)==1, 'probe anchor'
new=old[:-len('return 0;')]+'''if (data->pmic_wdt_support) {
		gta8_pwdt_sadi = sadi;
		schedule_delayed_work(&gta8_pwdt_work, 2 * HZ);
	}

	return 0;'''
s=s.replace(old,new)
open(p,'w').write(s)
PY
grep -n 'GTA8_KEXEC_PWDT\|gta8_pwdt_work, 2' $F
echo PATCHED
