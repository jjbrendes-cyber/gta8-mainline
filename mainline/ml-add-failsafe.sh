#!/bin/bash
# Mainline tree: add gta8-failsafe = a reset the mainline kernel can't skip (test 25 hung for hours).
# Very early in boot it arms the AP watchdog (0x322f0000, same IP as the 4.14 "sprd,wdt-r2p0-fiq") with a
# fixed deadline and NEVER feeds it: whatever mainline does (hang, power-off, failed reboot), the chip
# resets ~gta8_failsafe= seconds after boot (default 150) and the bootloader starts the normal kernel.
# Clock gates (aon_apb 0x327d0000, set-register +0x1000): apcpu-wdg-eb = 0x8 bit30, ac-wdg-rtc-eb = 0x18 bit8
# (the 4.14 DT's watchdog clocks <aonapb 0x37>, <aonapb 0x41>). Live 4.14 values: LOAD 0x140000 (40 s),
# CTRL 0x0f, IRQ_LOAD 0xa0000, counts down at 32768/s.
# Undo: cd ~/code/mainline && git checkout drivers/misc/Makefile && rm drivers/misc/gta8-failsafe.c
set -e
cd ~/code/mainline
cat > drivers/misc/gta8-failsafe.c <<'C'
// SPDX-License-Identifier: GPL-2.0
/* Galaxy Tab A8: arm the AP watchdog with an unfeedable deadline (kexec test safety net). */
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/moduleparam.h>
#include <linux/printk.h>
#include <linux/reboot.h>
#include <linux/delay.h>

#define AON_APB		0x327d0000UL
#define WDT		0x322f0000UL
#define W_LOAD_LOW	0x00
#define W_LOAD_HIGH	0x04
#define W_CTRL		0x08
#define W_INT_CLR	0x0c
#define W_CNT_LOW	0x18
#define W_CNT_HIGH	0x1c
#define W_LOCK		0x20
#define W_IRQ_LOAD_LOW	0x2c
#define W_IRQ_LOAD_HIGH	0x30
#define W_KEY		0xe551

static unsigned int secs = 150;
static void __iomem *wdt;

/* Restart = AP watchdog with a ~2 ms deadline: the one reset path proven on this tablet (PSCI reset
 * and the generic reboot path hang after a kexec jump). Runs before PSCI (priority 255). */
static int gta8_wdt_restart(struct notifier_block *nb, unsigned long mode, void *cmd)
{
	pr_emerg("gta8-failsafe: restarting via AP watchdog\n");
	writel(W_KEY, wdt + W_LOCK);
	writel(0, wdt + W_IRQ_LOAD_HIGH);
	writel(0, wdt + W_IRQ_LOAD_LOW);
	writel(0, wdt + W_LOAD_HIGH);
	writel(64, wdt + W_LOAD_LOW);
	writel(BIT(1) | BIT(2) | BIT(3), wdt + W_CTRL);
	writel(~W_KEY & 0xffff, wdt + W_LOCK);
	mdelay(2000);
	return NOTIFY_DONE;
}
static struct notifier_block gta8_restart_nb = {
	.notifier_call = gta8_wdt_restart,
	.priority = 255,
};
static int __init gta8_failsafe_param(char *s)
{
	return kstrtouint(s, 0, &secs) ? -EINVAL : 0;
}
early_param("gta8_failsafe", gta8_failsafe_param);

static int __init gta8_failsafe_init(void)
{
	void __iomem *aon, *w;
	u32 ld;

	if (!secs) {
		pr_warn("gta8-failsafe: disabled by gta8_failsafe=0\n");
		return 0;
	}
	aon = ioremap(AON_APB, 0x2000);
	w = ioremap(WDT, 0x40);
	if (!aon || !w) {
		pr_err("gta8-failsafe: ioremap failed\n");
		return -ENOMEM;
	}
	writel(BIT(30), aon + 0x1000 + 0x8);	/* apcpu-wdg-eb on */
	writel(BIT(8), aon + 0x1000 + 0x18);	/* ac-wdg-rtc-eb on */
	pr_info("gta8-failsafe: before: ctrl 0x%x load 0x%x%04x cnt 0x%x%04x\n",
		readl(w + W_CTRL), readl(w + W_LOAD_HIGH), readl(w + W_LOAD_LOW),
		readl(w + W_CNT_HIGH), readl(w + W_CNT_LOW));
	ld = secs * 32768;
	writel(W_KEY, w + W_LOCK);
	writel(0, w + W_IRQ_LOAD_HIGH);
	writel(0, w + W_IRQ_LOAD_LOW);
	writel(ld >> 16, w + W_LOAD_HIGH);
	writel(ld & 0xffff, w + W_LOAD_LOW);
	writel(BIT(1) | BIT(2) | BIT(3), w + W_CTRL);	/* CNT_EN | NEW_VER | RST_EN, no pre-timeout irq */
	writel(~W_KEY & 0xffff, w + W_LOCK);
	wdt = w;
	register_restart_handler(&gta8_restart_nb);
	pr_info("gta8-failsafe: AP watchdog armed, hard reset in %u s (never fed). after: ctrl 0x%x load 0x%x%04x\n",
		secs, readl(w + W_CTRL), readl(w + W_LOAD_HIGH), readl(w + W_LOAD_LOW));
	return 0;
}
early_initcall(gta8_failsafe_init);
C
grep -q gta8-failsafe drivers/misc/Makefile || echo 'obj-y += gta8-failsafe.o' >> drivers/misc/Makefile
echo FAILSAFE_ADDED
