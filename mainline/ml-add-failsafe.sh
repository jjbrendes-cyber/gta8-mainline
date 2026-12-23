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
#include <linux/err.h>
#include <linux/reboot.h>
#include <linux/delay.h>
#include <linux/timer.h>
#include <linux/jiffies.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>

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
/* Dec 19: gta8_failsafe_feed=N (s, 0 = off = old behaviour): a kernel timer reloads the deadline every N s, so
 * mainline can run for hours but still resets ~gta8_failsafe s after the kernel stops running timers (hard hang). */
static unsigned int feed_secs;
static bool restarting;
static struct timer_list feed_timer;
static unsigned long nfeeds;

static void gta8_wdt_load(void __iomem *w, u32 ld)
{
	writel(W_KEY, w + W_LOCK);
	writel(ld >> 16, w + W_LOAD_HIGH);
	writel(ld & 0xffff, w + W_LOAD_LOW);
	writel(~W_KEY & 0xffff, w + W_LOCK);
}

/* Dec 19 (test 121): a kernel timer alone kept feeding while userspace/USB were dead at the restart.
 * Userspace must now prove it is alive: write anything to /sys/module/gta8_failsafe/parameters/beat at least
 * every BEAT_MAX s (Alpine boot.sh does every 20 s). Before the first beat the kernel feeds for BEAT_GRACE s.
 * Writing "stop" = stop feeding now (deadline 30 s) - boot.sh does that right before sync + reboot. */
#define BEAT_MAX 120
#define BEAT_GRACE 600
static unsigned long last_beat;		/* jiffies, 0 = no beat yet */
static bool feed_started;
/* Dec 19 review: a bare hardware deadline skips gta8_gpu_restore/CP2 cleanup (tests 106/112: UT without
 * screen). So after "stop" (or any reboot notifier) a kernel worker calls emergency_restart() after
 * RESCUE_SECS -> our restart handler (GPU restore + 2 ms reset). The 30 s hardware deadline stays as backstop. */
#define RESCUE_SECS 12
static void gta8_rescue_fn(struct work_struct *w)
{
	pr_emerg("gta8-failsafe: restart did not complete in %d s - emergency_restart (GPU restore + 2 ms reset)\n", RESCUE_SECS);
	emergency_restart();
}
static DECLARE_DELAYED_WORK(gta8_rescue_work, gta8_rescue_fn);
static void gta8_begin_stop(const char *why)
{
	if (xchg(&restarting, true))
		return;			/* already stopping */
	if (feed_started)
		timer_delete_sync(&feed_timer);	/* review: a feed racing on another CPU could reload 300 s after this */
	if (wdt)
		gta8_wdt_load(wdt, (secs < 30 ? secs : 30) * 32768);
	queue_delayed_work(system_unbound_wq, &gta8_rescue_work, RESCUE_SECS * HZ);
	pr_info("gta8-failsafe: %s - feeding stopped, emergency restart in %d s, hardware reset in <= 30 s\n", why, RESCUE_SECS);
}
static int gta8_beat_set(const char *val, const struct kernel_param *kp)
{
	if (!strncmp(val, "stop", 4)) {
		gta8_begin_stop("beat stop");
		return 0;
	}
	WRITE_ONCE(last_beat, jiffies | 1);
	return 0;
}
static int gta8_beat_get(char *buf, const struct kernel_param *kp)
{
	return sysfs_emit(buf, "%lu\n", last_beat ? (jiffies - last_beat) / HZ : 0UL);
}
static const struct kernel_param_ops gta8_beat_ops = { .set = gta8_beat_set, .get = gta8_beat_get };
module_param_cb(beat, &gta8_beat_ops, NULL, 0600);

static void gta8_feed(struct timer_list *t)
{
	unsigned long lb = READ_ONCE(last_beat);

	if (READ_ONCE(restarting))
		return;
	if (lb ? time_after(jiffies, lb + BEAT_MAX * HZ) : time_after(jiffies, INITIAL_JIFFIES + BEAT_GRACE * HZ)) {
		pr_warn_once("gta8-failsafe: no userspace beat for %d s - feeding stopped, reset in %u s\n",
			     lb ? BEAT_MAX : BEAT_GRACE, secs);
		return;		/* timer not re-armed: the AP watchdog resets after secs */
	}
	gta8_wdt_load(wdt, secs * 32768);
	if (++nfeeds == 1 || !(nfeeds % 120))
		pr_info("gta8-failsafe: fed #%lu (deadline %u s, every %u s)\n", nfeeds, secs, feed_secs);
	mod_timer(&feed_timer, jiffies + feed_secs * HZ);
}

static int __init gta8_feed_param(char *s)
{
	return kstrtouint(s, 0, &feed_secs) ? -EINVAL : 0;
}
early_param("gta8_failsafe_feed", gta8_feed_param);

/* Restart = AP watchdog with a ~2 ms deadline: the one reset path proven on this tablet (PSCI reset
 * and the generic reboot path hang after a kexec jump). Runs before PSCI (priority 255). */
/* Dec 18 (test 106): put the GPU back the way the normal kernel left it before the jump; a warm reset keeps
 * our GPU power/clock settings and Ubuntu Touch's mali driver then fails ("Reset interrupt didn't reach CPU"). */
void gta8_gpu_restore(void);
void __weak gta8_gpu_restore(void) { }

/* Dec 19 (test 123, ROOT CAUSE of the black screen after restarts): the 4.14 kernel marks PMIC reg 0x1bac
 * (SC2730_RST_STATUS) "watchdog" (0xf0) at boot and writes "normal" (0x40) only in its own restart handler.
 * We restarted without that, so LK saw rst_mode 0xa/0xc (watchdog/crash), entered RDX ramdump mode, parsed the
 * old kernel's sec_debug data (overwritten by mainline) and crashed itself ('panic (caller 0x0): die') in a loop
 * ('Boot failure triggered by reboot', 6x in tests 108/118/120/123) - only a PMIC cold reset ended it (the PMIC
 * wdt when kept on, else Jake's buttons). Fix = do what stock does: low byte of 0x1bac = 0x40 before resetting.
 * gta8_failsafe.pmicrst=1 additionally uses stock's PMIC soft reset (SWRST_CTRL0 0x1bf8 bit4, SOFT_RST_HW 0x1824
 * bit0) = whole-chip reset like a normal UT reboot - DEFAULT since Dec 19 ~11:00 (see below), AP watchdog after. */
#define ADI_BASE		0x32100000
#define ADI_ARM_FIFO_STS	0x30
#define ADI_FIFO_FULL		BIT(11)
#define ADI_FIFO_EMPTY		BIT(10)
#define ADI_SLAVE_OFFSET	0x20000
#define ADI_RD_CMD		0x28
#define ADI_RD_DATA		0x2c
#define SC2730_RST_STATUS	0x1bac
#define SC2730_SWRST_CTRL0	0x1bf8
#define SC2730_SOFT_RST_HW	0x1824
#define SC2730_PWR_PD_HW	0x1820	/* bit 0 = power off (vendor sc27xx-poweroff.c) */
#define SC2730_SLP_CTRL		0x1a48
#define SC2730_LDO_XTL_EN	BIT(2)
#define HWRST_STATUS_NORMAL	0x40
/* Dec 19 (tests 103-124 re-read): with RSTOFF (119/123/124) our 2 ms AP-watchdog restart never reset the chip;
 * LK's first boot was Jake's 7 s Power+VolDown (is_7s_reset, 'manual_dump 0x0c', raw 0x2f1). With the PMIC wdt
 * on (104-120) LK saw 'ap_watchdog_timeout 0x0a', raw 0x2f1. Every time the sysdump flag 0x200 (set by 4.14's
 * sysdump.c at every boot) sent LK into RDX ramdump mode -> crash loop ('abnormal mode 0x1b', raw 0x200) until a
 * boot with raw 0x40 + sysdump_flag 0 went 'normal (0x02)'. So: (1) clear 0x200 at init, so even a backstop reset cannot send
 * LK into ramdump mode (no RAM dumps are wanted from mainline: LK's dump parser crashes on our RAM);
 * (2) restart via the stock PMIC soft reset by default; AP watchdog only if that does not happen in 1 s.
 * gta8_failsafe.pmicrst=0 = old AP-watchdog-only restart. */
#define HWRST_STATUS_SYSDUMP	0x200
static void __iomem *adi;
static bool pmicrst = true;
module_param(pmicrst, bool, 0644);
static void gta8_adi_wr(u32 reg, u32 val)
{
	int t = 100000;

	while ((readl(adi + ADI_ARM_FIFO_STS) & ADI_FIFO_FULL) && --t)
		cpu_relax();
	writel(val, adi + ADI_SLAVE_OFFSET + reg);
	t = 100000;
	while (!(readl(adi + ADI_ARM_FIFO_STS) & ADI_FIFO_EMPTY) && --t)
		cpu_relax();
}
/* Review Dec 19: check the reply like stock (timeout, bits 30:16 = register address >> 2); a failed read
 * returns false so no read-modify-write puts garbage into a PMIC register. */
static bool gta8_adi_rd_ok(u32 reg, u32 *out)
{
	int t = 100000;
	u32 v;

	writel(reg, adi + ADI_RD_CMD);
	do {
		v = readl(adi + ADI_RD_DATA);
	} while ((v & BIT(31)) && --t);
	if (!t || ((v >> 16) & 0x7fff) != ((reg & 0x1ffff) >> 2)) {
		pr_emerg("gta8-failsafe: PMIC read 0x%x failed (raw 0x%x) - not writing it\n", reg, v);
		return false;
	}
	*out = v & 0xffff;
	return true;
}
static u32 gta8_adi_rd(u32 reg)
{
	u32 v = 0;

	gta8_adi_rd_ok(reg, &v);
	return v;
}
static void gta8_mark_normal_reboot(void)
{
	u32 before, after;

	if (!adi)
		return;
	if (!gta8_adi_rd_ok(SC2730_RST_STATUS, &before))
		return;
	gta8_adi_wr(SC2730_RST_STATUS, (before & ~(0xffu | HWRST_STATUS_SYSDUMP)) | HWRST_STATUS_NORMAL);
	after = gta8_adi_rd(SC2730_RST_STATUS);
	pr_emerg("gta8-failsafe: PMIC reboot reason 0x%x -> 0x%x (normal, sysdump flag off)\n", before, after);
}
/* At boot: keep the low byte (4.14's 0xf0 = "watchdog" stays as the crash marker for hard hangs), drop only 0x200. */
static void gta8_sysdump_off(void)
{
	u32 before;

	if (!gta8_adi_rd_ok(SC2730_RST_STATUS, &before))
		return;
	if (before & HWRST_STATUS_SYSDUMP)
		gta8_adi_wr(SC2730_RST_STATUS, before & ~HWRST_STATUS_SYSDUMP);
	pr_info("gta8-failsafe: PMIC reboot reason 0x%x -> 0x%x (sysdump flag 0x200 off: no LK ramdump loop)\n",
		before, gta8_adi_rd(SC2730_RST_STATUS));
}

static int gta8_wdt_restart(struct notifier_block *nb, unsigned long mode, void *cmd)
{
	WRITE_ONCE(restarting, true);
	gta8_gpu_restore();
	gta8_mark_normal_reboot();
	if (pmicrst && adi) {
		u32 c0, hw;

		if (gta8_adi_rd_ok(SC2730_SWRST_CTRL0, &c0) && gta8_adi_rd_ok(SC2730_SOFT_RST_HW, &hw)) {
			pr_emerg("gta8-failsafe: restarting via PMIC soft reset (stock path)\n");
			gta8_adi_wr(SC2730_SWRST_CTRL0, c0 | BIT(4));
			gta8_adi_wr(SC2730_SOFT_RST_HW, hw | BIT(0));
			mdelay(1000);
		}
		pr_emerg("gta8-failsafe: PMIC soft reset did not happen - AP watchdog\n");
	}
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
/* Dec 21: power off = the vendor's two PMIC writes (sc27xx_poweroff_do_poweroff, sc2730_data). Runs with irqs off on
 * one CPU, like the restart path. If the PMIC ignores it, the AP watchdog (feeding stopped) restarts the tablet. */
static int gta8_power_off(struct sys_off_data *data)
{
	if (!adi)
		return NOTIFY_DONE;
	gta8_mark_normal_reboot();
	pr_emerg("gta8-failsafe: power off via PMIC\n");
	gta8_adi_wr(SC2730_SLP_CTRL, SC2730_LDO_XTL_EN);
	gta8_adi_wr(SC2730_PWR_PD_HW, BIT(0));
	mdelay(2000);
	pr_emerg("gta8-failsafe: still on - the PMIC did not power off\n");
	return NOTIFY_DONE;
}
/* Dec 19 (test 119 hung in reboot): stop feeding as soon as any restart/poweroff starts, so a hang in the
 * device-shutdown path still ends in a watchdog reset within gta8_failsafe s. */
static int gta8_stop_feed(struct notifier_block *nb, unsigned long mode, void *cmd)
{
	gta8_begin_stop("reboot notifier");
	return NOTIFY_DONE;
}
static struct notifier_block gta8_reboot_nb = {
	.notifier_call = gta8_stop_feed,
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
	adi = ioremap(ADI_BASE, 0x40000);
	if (adi)
		gta8_sysdump_off();
	pr_info("gta8-failsafe: restart path = %s\n", pmicrst ? "PMIC soft reset (stock), AP watchdog fallback" : "AP watchdog");
	register_restart_handler(&gta8_restart_nb);
	register_reboot_notifier(&gta8_reboot_nb);
	if (IS_ERR(register_sys_off_handler(SYS_OFF_MODE_POWER_OFF, SYS_OFF_PRIO_FIRMWARE + 1, gta8_power_off, NULL)))
		pr_err("gta8-failsafe: no power off handler\n");
	pr_info("gta8-failsafe: AP watchdog armed, hard reset in %u s (never fed). after: ctrl 0x%x load 0x%x%04x\n",
		secs, readl(w + W_CTRL), readl(w + W_LOAD_HIGH), readl(w + W_LOAD_LOW));
	return 0;
}
early_initcall(gta8_failsafe_init);

static int __init gta8_feed_start(void)
{
	if (!wdt || !feed_secs)
		return 0;
	if (feed_secs * 2 > secs)
		feed_secs = secs / 3 ? secs / 3 : 1;
	timer_setup(&feed_timer, gta8_feed, 0);
	feed_started = true;
	mod_timer(&feed_timer, jiffies + HZ);
	pr_info("gta8-failsafe: FEED MODE every %u s, deadline %u s (resets only if the kernel stops)\n", feed_secs, secs);
	return 0;
}
late_initcall(gta8_feed_start);
C
grep -q gta8-failsafe drivers/misc/Makefile || echo 'obj-y += gta8-failsafe.o' >> drivers/misc/Makefile
echo FAILSAFE_ADDED
