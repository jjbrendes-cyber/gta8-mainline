#!/bin/bash
# Mainline tree: add gta8-pmwdt = mainline does the PMIC (SC2730) watchdog handoff itself (Flash readiness 2, Dec 19).
# Stock (vendor 4.14 drivers/watchdog/sprd_pmic_wdt.c): 40 s after boot it sends the string "watchdog on\0" with
# sbuf_write(SIPC_ID_PM_SYS=6, channel 6 "sctl_pm", ring 0) to the CM4 (PM_SYS). The CM4 firmware (wd_ctrl_pm.c,
# wdg_feeder_timer; commands "watchdog on|off|rstoff") then feeds the PMIC wdt itself. Without it the PMIC wdt the
# bootloader armed resets the tablet (UT: ~279 s; Ubuntu Touch needed gta8-pmic-wdt.service because the pipe isn't up
# at 40 s). UT sends it once per boot, nothing periodic.
# Mainline (no vendor SIPC): direct MMIO like gta8-shub.c:
#   - sbuf header of sctl_pm in SIPC pool 0 (AON IRAM AP 0xdc00, CM4 view 0x2000bc00) at +0x1e70: ringnr 1,
#     tx 0x2000da94 size 0x20, rx 0x2000dab4 size 0x40 (seen by gta8-shub stage 0 in tests 110-112).
#   - write the bytes into the tx ring, bump tx wrptr, and if the ring was empty mail the CM4
#     smsg {ch 6, type EVENT(4), flag SBUF_WRPTR(1), value 0} via mailbox inbox core 1 (vendor sbuf_write rule).
#   - header missing (real cold boot, no old kernel) or gta8_pmwdt.handshake=1: write the header ourselves at the same
#     place and do the vendor open: OPEN(0xBEEE) ch6 -> CM4 CMD(SBUF_INIT) -> DONE(SBUF_INIT, 0x2000da70); DONE is
#     sent unasked after 2 s (test 111 showed the CM4 needs that on ch4 after a kexec).
#   - monitor (read-only): PMIC wdt (SC2730 base 0x40: LOAD 0x40/0x44, CTRL 0x48, INT_RAW 0x50, CNT 0x58/0x5c,
#     32768 counts/s) through the PMIC regmap (sprd-adi takes its hwspinlock), sampled every 1 s, one line every
#     mon_secs: seconds left min/max, number of CM4 reloads, ch6 ring pointers, AP outbox fill. A sample under 5 s left
#     logs a WARNING line at once. This is the root-cause log if a cold reset still happens.
# Never writes a PMIC register. Restart needs nothing: the stock PMIC soft reset (gta8-failsafe) resets the CM4 too;
# the monitor stops at the first reboot notifier so it never reads the ADI while the restart handler writes it.
# Bootargs: gta8_pmwdt.mode=0 off | 1 send + monitor (default) | 2 monitor only; gta8_pmwdt.delay_ms=10000;
# gta8_pmwdt.repeat=2 (sends, 20 s apart, like UT's service); gta8_pmwdt.handshake=0 auto | 1 force;
# gta8_pmwdt.mon_secs=10 (0 = no monitor). Runtime: echo 'watchdog rstoff' > /sys/module/gta8_pmwdt/parameters/send
# Not with gta8_shub.stage>=1 (both would use the mailbox): then mode 2 is forced.
# Undo: cd ~/code/mainline && rm drivers/misc/gta8-pmwdt.c && sed -i '/gta8-pmwdt/d' drivers/misc/Makefile
set -e
cd ~/code/mainline
cat > drivers/misc/gta8-pmwdt.c <<'C'
// SPDX-License-Identifier: GPL-2.0
/* Galaxy Tab A8: hand the SC2730 PMIC watchdog to the CM4 ("watchdog on" on sbuf ch6), like stock sprd_pmic_wdt. */
#define pr_fmt(fmt) "gta8-pmwdt: " fmt

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/kthread.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/reboot.h>
#include <linux/regmap.h>
#include <linux/sched.h>
#include <linux/spi/spi.h>
#include <linux/spinlock.h>
#include <linux/string.h>

static int mode = 1;
module_param(mode, int, 0444);
static int delay_ms = 10000;
module_param(delay_ms, int, 0444);
static int repeat = 2;
module_param(repeat, int, 0444);
static int handshake;
module_param(handshake, int, 0444);
static int mon_secs = 10;
module_param(mon_secs, int, 0444);

/* mailbox (AON, "sprd,mailbox" v3), as gta8-shub.c */
#define AON_APB		0x327d0000UL
#define AON_EB0		0x04
#define AON_SET		0x1000
#define MBOX_EB		BIT(2)
#define MB_IN		0x320a0000UL
#define MB_OUT		0x320a8000UL
#define MB_ID		0x00
#define MB_MSG_L	0x04
#define MB_MSG_H	0x08
#define MB_TRI		0x0c
#define MB_FIFO_STS	0x14
#define MB_IRQ_STS	0x18
#define MB_DEPTH	0x24
#define MB_FULL		BIT(2)
#define MB_RECV_BIT	24
#define CM4_CORE	1

/* smsg */
#define CH		6
#define T_OPEN		1
#define T_CLOSE		2
#define T_EVENT		4
#define T_CMD		5
#define T_DONE		6
#define OPEN_MAGIC	0xBEEE
#define SBUF_INIT_CMD	1
#define SBUF_INIT_DONE	2
#define EVT_WRPTR	1

/* sctl_pm sbuf in pool 0 */
#define POOL_AP		0xdc00UL
#define POOL_CM4	0x2000bc00U
#define POOL_SIZE	0x2000
#define HDR_OFF		0x1e70
#define HDR_CM4		(POOL_CM4 + HDR_OFF)		/* 0x2000da70 */
#define TX_CM4		(HDR_CM4 + 0x24)		/* 0x2000da94 */
#define TXSZ		0x20
#define RX_CM4		(TX_CM4 + TXSZ)			/* 0x2000dab4 */
#define RXSZ		0x40
#define R_TXA		0x04
#define R_TXS		0x08
#define R_TXR		0x0c
#define R_TXW		0x10
#define R_RXA		0x14
#define R_RXS		0x18
#define R_RXR		0x1c
#define R_RXW		0x20

/* SC2730 PMIC watchdog (sc27xx-wdt base 0x40) */
#define PW		0x40
#define PW_LOAD_LOW	(PW + 0x00)
#define PW_LOAD_HIGH	(PW + 0x04)
#define PW_CTRL		(PW + 0x08)
#define PW_INT_RAW	(PW + 0x10)
#define PW_CNT_LOW	(PW + 0x18)
#define PW_CNT_HIGH	(PW + 0x1c)
#define PW_LOCK		(PW + 0x20)
#define PW_KEY		0xe551
#define PW_FEED_SECS	300	/* same load as LK leaves */
#define PW_STEP		32768

/* AP watchdog (gta8-failsafe's), only read when its clocks are on */
#define AP_WDT		0x322f0000UL

static void __iomem *aon, *inbox, *outbox, *pool, *apwdt;
static struct regmap *pmic;
static DEFINE_SPINLOCK(mb_lock);
static DEFINE_MUTEX(tx_lock);
static bool stopping, chan_ok;

static bool mbox_clock_on(void)
{
	return readl(aon + AON_EB0) & MBOX_EB;
}

static int mb_send(u8 type, u16 flag, u32 value)
{
	u64 m = CH | (u64)type << 8 | (u64)flag << 16 | (u64)value << 32;
	unsigned long fl;
	u32 sts;
	int i;

	spin_lock_irqsave(&mb_lock, fl);
	sts = readl(inbox + MB_FIFO_STS);
	for (i = 0; i < 2000 && (sts & BIT(MB_RECV_BIT + CM4_CORE)) && !(sts & BIT(CM4_CORE)); i++) {
		udelay(1);
		sts = readl(inbox + MB_FIFO_STS);
	}
	if (sts & (BIT(CM4_CORE) | BIT(MB_RECV_BIT + CM4_CORE))) {
		spin_unlock_irqrestore(&mb_lock, fl);
		pr_err("mail type %u flag 0x%x NOT sent: inbox sts 0x%08x\n", type, flag, sts);
		return -EBUSY;
	}
	writel(lower_32_bits(m), inbox + MB_MSG_L);
	writel(upper_32_bits(m), inbox + MB_MSG_H);
	writel(CM4_CORE, inbox + MB_ID);
	writel(1, inbox + MB_TRI);
	spin_unlock_irqrestore(&mb_lock, fl);
	return 0;
}

static u32 depth;

static u32 outbox_count(u32 sts)
{
	u32 wr = (sts >> 16) & 0xff, rd = (sts >> 24) & 0xff;

	if (wr == rd)
		return (sts & MB_FULL) ? depth : 0;
	return wr > rd ? wr - rd : depth - rd + wr;
}

static u32 hdr(u32 r)
{
	return readl(pool + HDR_OFF + r);
}

static bool header_valid(void)
{
	u32 txd = hdr(R_TXW) - hdr(R_TXR), rxd = hdr(R_RXW) - hdr(R_RXR);

	return readl(pool + HDR_OFF) == 1 && hdr(R_TXA) == TX_CM4 && hdr(R_TXS) == TXSZ &&
	       hdr(R_RXA) == RX_CM4 && hdr(R_RXS) == RXSZ && txd <= TXSZ && rxd <= RXSZ;
}

static void header_write(void)
{
	writel(1, pool + HDR_OFF);
	writel(TX_CM4, pool + HDR_OFF + R_TXA);
	writel(TXSZ, pool + HDR_OFF + R_TXS);
	writel(0, pool + HDR_OFF + R_TXR);
	writel(0, pool + HDR_OFF + R_TXW);
	writel(RX_CM4, pool + HDR_OFF + R_RXA);
	writel(RXSZ, pool + HDR_OFF + R_RXS);
	writel(0, pool + HDR_OFF + R_RXR);
	writel(0, pool + HDR_OFF + R_RXW);
	wmb();
}

/* vendor smsg_ch_open + sbuf SBUF_INIT, polled; mails for other channels are logged and dropped */
static int do_handshake(void)
{
	void __iomem *b = outbox;	/* AP block 0 */
	unsigned long end;
	bool got_open = false, got_cmd = false;
	u32 sts, n, i, id;
	u64 m;

	header_write();
	pr_info("handshake: wrote sctl_pm header at CM4 0x%08x, sending OPEN ch6\n", HDR_CM4);
	if (mb_send(T_OPEN, OPEN_MAGIC, 0))
		return -EIO;
	end = jiffies + msecs_to_jiffies(2000);
	while (time_before(jiffies, end) && !got_cmd) {
		sts = readl(b + MB_FIFO_STS);
		n = outbox_count(sts);
		for (i = 0; i < n; i++) {
			m = readl(b + MB_MSG_L);
			m |= (u64)readl(b + MB_MSG_H) << 32;
			id = readl(b + MB_ID) & 7;
			writel(1, b + MB_TRI);
			if ((m & 0xff) != CH || id != CM4_CORE) {
				pr_info("handshake: other mail core %u ch %llu type %llu (dropped)\n",
					id, m & 0xff, (m >> 8) & 0xff);
				continue;
			}
			pr_info("handshake: CM4 -> ch6 type %llu flag 0x%llx value 0x%llx\n",
				(m >> 8) & 0xff, (m >> 16) & 0xffff, m >> 32);
			if (((m >> 8) & 0xff) == T_OPEN)
				got_open = true;
			if (((m >> 8) & 0xff) == T_CMD && ((m >> 16) & 0xffff) == SBUF_INIT_CMD)
				got_cmd = true;
		}
		if (n)
			writel((sts & 0xff00) | 1, b + MB_IRQ_STS);
		usleep_range(1000, 2000);
	}
	pr_info("handshake: OPEN reply %s, CMD(SBUF_INIT) %s -> sending DONE(SBUF_INIT, 0x%08x)%s\n",
		got_open ? "yes" : "no", got_cmd ? "yes" : "no", HDR_CM4, got_cmd ? "" : " unasked");
	return mb_send(T_DONE, SBUF_INIT_DONE, HDR_CM4);
}

/* vendor sbuf_write(PM_SYS, 6, 0, s, strlen+1): bytes into tx ring 0, EVENT WRPTR if it was empty */
static int pm_send(const char *s)
{
	u32 len = strlen(s) + 1, wr, rd, i;
	unsigned long end;
	int ret = 0;

	if (!chan_ok)
		return -ENODEV;
	if (len > TXSZ)
		return -EMSGSIZE;
	mutex_lock(&tx_lock);
	end = jiffies + msecs_to_jiffies(2000);
	for (;;) {
		wr = hdr(R_TXW);
		rd = hdr(R_TXR);
		if (wr - rd <= TXSZ - len)
			break;
		if (time_after(jiffies, end)) {
			pr_err("'%s': tx ring full (rd %u wr %u)\n", s, rd, wr);
			ret = -ETIME;
			goto out;
		}
		msleep(10);
	}
	for (i = 0; i < len; i++)
		writeb(s[i], pool + (TX_CM4 - POOL_CM4) + (wr + i) % TXSZ);
	wmb();
	writel(wr + len, pool + HDR_OFF + R_TXW);
	if (wr + len - hdr(R_TXR) == len)	/* vendor: ring was empty -> tell the peer */
		ret = mb_send(T_EVENT, EVT_WRPTR, 0);
	end = jiffies + msecs_to_jiffies(2000);
	while (hdr(R_TXR) != wr + len && time_before(jiffies, end))
		msleep(5);
	if (hdr(R_TXR) != wr + len) {	/* review: leftover bytes / lost event -> ring the CM4 once more */
		pr_info("'%s' not read in 2 s (tx rd %u wr %u): sending EVENT WRPTR again\n", s, hdr(R_TXR), wr + len);
		ret = mb_send(T_EVENT, EVT_WRPTR, 0);
		end = jiffies + msecs_to_jiffies(2000);
		while (hdr(R_TXR) != wr + len && time_before(jiffies, end))
			msleep(5);
	}
	pr_info("sent '%s' to PM_SYS (ch6 tx rd %u -> %u, wr %u -> %u): CM4 %s\n", s, rd, hdr(R_TXR), wr,
		wr + len, hdr(R_TXR) == wr + len ? "read it" : "has NOT read it in 2 s");
	if (!ret && hdr(R_TXR) != wr + len)
		ret = -ETIMEDOUT;
out:
	mutex_unlock(&tx_lock);
	return ret;
}

static int send_set(const char *val, const struct kernel_param *kp)
{
	char buf[TXSZ];

	strscpy(buf, val, sizeof(buf));
	strim(buf);
	if (!buf[0])
		return -EINVAL;
	return pm_send(buf);
}
static const struct kernel_param_ops send_ops = { .set = send_set };
module_param_cb(send, &send_ops, NULL, 0200);

static bool pmic_rd(u32 reg, u32 *v)
{
	if (READ_ONCE(stopping) || system_state != SYSTEM_RUNNING)
		return false;
	return !regmap_read(pmic, reg, v);
}

static int stop_fn(struct notifier_block *nb, unsigned long a, void *d)
{
	WRITE_ONCE(stopping, true);
	return NOTIFY_DONE;
}
static struct notifier_block stop_nb = { .notifier_call = stop_fn, .priority = 254 };

static struct regmap *find_pmic(void)
{
	struct device_node *np = of_find_compatible_node(NULL, NULL, "sprd,sc2730");
	struct device *dev;
	struct regmap *map = NULL;

	if (!np)
		return NULL;
	dev = bus_find_device_by_of_node(&spi_bus_type, np);
	of_node_put(np);
	if (dev) {
		map = dev_get_regmap(dev, NULL);	/* keep the device reference */
		if (!map)
			put_device(dev);
	}
	return map;
}

/*
 * Real cold boot (Dec 21): nobody loaded the CM4 firmware, so nobody feeds the PMIC watchdog LK armed (300 s).
 * Then the AP reloads it itself; if this kernel dies the reload stops and the PMIC resets the tablet.
 */
static bool self_feed;

static bool pmic_feed(void)
{
	u32 v = PW_FEED_SECS * PW_STEP, raw = 0;
	int i, ret;

	for (i = 0; i < 20 && pmic_rd(PW_INT_RAW, &raw) && (raw & BIT(4)); i++)
		usleep_range(500, 1000);	/* previous load still busy */
	if (raw & BIT(4))
		return false;
	ret = regmap_write(pmic, PW_LOCK, PW_KEY);
	if (!ret)
		ret = regmap_write(pmic, PW_LOAD_HIGH, v >> 16);
	if (!ret)
		ret = regmap_write(pmic, PW_LOAD_LOW, v & 0xffff);
	regmap_write(pmic, PW_LOCK, 0);
	return !ret;
}

static void monitor(void)
{
	u32 lo, hi, ctrl, raw, ld, cnt, prev = 0, cmin = U32_MAX, cmax = 0, feeds = 0, sts, ob;
	unsigned long next = jiffies + secs_to_jiffies(mon_secs);
	bool warned = false;
	unsigned long feed_at = jiffies;
	u32 fed = 0;

	while (!READ_ONCE(stopping) && !kthread_should_stop()) {
		u32 hi2 = 0;

		if (self_feed && time_after_eq(jiffies, feed_at)) {
			bool ok = pmic_feed();

			if (!ok || !fed)
				pr_info("self-feed #%u: PMIC wdt reload %us %s\n", fed + 1, PW_FEED_SECS, ok ? "ok" : "FAILED");
			fed += ok;
			feed_at = jiffies + (ok ? 20 : 2) * HZ;
		}
		/* review: hi, lo, hi again - a borrow between the two halves would look like a reload */
		if (pmic_rd(PW_CNT_HIGH, &hi) && pmic_rd(PW_CNT_LOW, &lo) && pmic_rd(PW_CNT_HIGH, &hi2) &&
		    (hi == hi2 || (pmic_rd(PW_CNT_LOW, &lo) && (hi = hi2, true)))) {
			cnt = (hi & 0xffff) << 16 | (lo & 0xffff);
			if (prev && cnt > prev)	/* a down-counter only goes up when it is reloaded (CM4 fed it) */
				feeds++;
			prev = cnt;
			cmin = min(cmin, cnt);
			cmax = max(cmax, cnt);
			if (cnt < 5 * PW_STEP && !warned && pmic_rd(PW_CTRL, &ctrl) && (ctrl & BIT(1))) {
				warned = true;
				pr_warn("WARNING t=%llus: PMIC wdt NOT fed, %u ms left\n",
					ktime_get_boottime_seconds(), (u32)((u64)cnt * 1000 / PW_STEP));
			}
		}
		if (time_after_eq(jiffies, next)) {
			char ap[48] = "";

			ctrl = raw = ld = lo = hi = 0;
			pmic_rd(PW_CTRL, &ctrl);
			pmic_rd(PW_INT_RAW, &raw);
			if (pmic_rd(PW_LOAD_LOW, &lo) && pmic_rd(PW_LOAD_HIGH, &hi))
				ld = (hi & 0xffff) << 16 | (lo & 0xffff);
			ob = 0;
			if (mbox_clock_on() && !depth)
				depth = (readl(outbox + MB_DEPTH) & 0xff) + 1;
			if (mbox_clock_on()) {
				sts = readl(outbox + MB_FIFO_STS);
				ob = outbox_count(sts);
			}
			if ((readl(aon + 0x8) & BIT(30)) && (readl(aon + 0x18) & BIT(8)))
				snprintf(ap, sizeof(ap), " | ap wdt ctrl 0x%x cnt %us", readl(apwdt + 0x8),
					 (readl(apwdt + 0x1c) << 16 | (readl(apwdt + 0x18) & 0xffff)) / PW_STEP);
			pr_info("t=%llus pmic wdt ctrl 0x%x raw 0x%x load %us left min %ums max %ums, %u reloads | ch6 tx %u/%u rx %u/%u | ap outbox %u%s\n",
				ktime_get_boottime_seconds(), ctrl, raw, ld / PW_STEP,
				cmin == U32_MAX ? 0 : (u32)((u64)cmin * 1000 / PW_STEP),
				(u32)((u64)cmax * 1000 / PW_STEP), feeds,
				hdr(R_TXR), hdr(R_TXW), hdr(R_RXR), hdr(R_RXW), ob, ap);
			cmin = U32_MAX;
			cmax = 0;
			feeds = 0;
			warned = false;
			next = jiffies + secs_to_jiffies(ktime_get_boottime_seconds() < 600 ? max(mon_secs, 1) : 60);
		}
		msleep_interruptible(1000);
	}
	pr_info("monitor stopped (restart)\n");
}

static int worker(void *unused)
{
	int i, n = 0;
	bool tried_hs = handshake;

	msleep(clamp(delay_ms, 0, 120000));
	for (i = 0; i < 30 && !pmic; i++) {
		pmic = find_pmic();
		if (!pmic)
			msleep(1000);
	}
	pr_info("start: mode %d, mailbox clock %s, PMIC regmap %s\n", mode,
		mbox_clock_on() ? "on" : "OFF", pmic ? "found" : "NOT found (no monitor)");
	if (mode == 1 && !mbox_clock_on()) {
		writel(MBOX_EB, aon + AON_SET + AON_EB0);
		pr_info("mailbox clock enabled\n");
	}
	if (mbox_clock_on())
		depth = (readl(outbox + MB_DEPTH) & 0xff) + 1;
	if (mode == 1) {
		pr_info("sctl_pm header @CM4 0x%08x: ringnr %u tx 0x%08x/0x%x rd %u wr %u rx 0x%08x/0x%x rd %u wr %u -> %s\n",
			HDR_CM4, readl(pool + HDR_OFF), hdr(R_TXA), hdr(R_TXS), hdr(R_TXR), hdr(R_TXW),
			hdr(R_RXA), hdr(R_RXS), hdr(R_RXR), hdr(R_RXW),
			header_valid() ? "valid (old kernel's channel)" : "not valid");
		chan_ok = header_valid() && !handshake;
		if (!chan_ok && !do_handshake())
			chan_ok = true;
		for (i = 0; chan_ok && i < repeat && !READ_ONCE(stopping); i++) {
			if (!pm_send("watchdog on")) {
				n++;
			} else if (!n && !tried_hs) {	/* review: old channel dead (closed?) -> vendor open once */
				tried_hs = true;
				pr_info("CM4 did not read it: trying the vendor open handshake once\n");
				chan_ok = !do_handshake();
				if (chan_ok && !pm_send("watchdog on"))
					n++;
			}
			if (i + 1 < repeat)
				msleep(20000);
		}
		pr_info("handoff %s: 'watchdog on' read by the CM4 %d of %d times\n",
			n ? "DONE" : "FAILED", n, repeat);
		if (!n && pmic && !READ_ONCE(stopping)) {
			self_feed = true;
			pr_info("no CM4: feeding the PMIC watchdog from the AP every 20 s\n");
		}
	}
	if (pmic && (mon_secs > 0 || self_feed))
		monitor();
	return 0;
}

static int __init gta8_pmwdt_init(void)
{
	if (!mode) {
		pr_info("off (gta8_pmwdt.mode=0)\n");
		return 0;
	}
	const char *p, *last = NULL;

	for (p = saved_command_line; (p = strstr(p, "gta8_shub.stage=")); p++)
		last = p;	/* later bootargs win */
	if (last && simple_strtol(last + strlen("gta8_shub.stage="), NULL, 0) >= 1) {
		pr_info("gta8_shub stage >= 1 owns the mailbox: monitor only\n");
		mode = 2;
	}
	aon = ioremap(AON_APB, 0x2000);
	inbox = ioremap(MB_IN, 0x1000);
	outbox = ioremap(MB_OUT, 0x1000);
	pool = ioremap(POOL_AP, POOL_SIZE);
	apwdt = ioremap(AP_WDT, 0x40);
	if (!aon || !inbox || !outbox || !pool || !apwdt) {
		pr_err("ioremap failed\n");
		return -ENOMEM;
	}
	register_reboot_notifier(&stop_nb);
	if (IS_ERR(kthread_run(worker, NULL, "gta8-pmwdt")))
		return -ENOMEM;
	pr_info("armed: %s in %d ms\n", mode == 1 ? "'watchdog on' to PM_SYS" : "monitor", delay_ms);
	return 0;
}
late_initcall(gta8_pmwdt_init);
C
grep -q gta8-pmwdt drivers/misc/Makefile || echo 'obj-y += gta8-pmwdt.o' >> drivers/misc/Makefile
echo PMWDT_ADDED
