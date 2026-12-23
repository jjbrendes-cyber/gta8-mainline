// SPDX-License-Identifier: GPL-2.0
/*
 * Galaxy Tab A8 (SM-X200, UMS512 / T618): CPU frequency scaling through the chip's own DVFS hardware.
 *
 * Linux only writes a "work index". The hardware looks the index up in a map table (clock source, divider, PLL
 * setting, voltage grade, matching bus clocks), changes the voltage by itself (cpu0-5: PMIC DCDC_CPU over ADI,
 * cpu6-7: external FAN53555-type buck at 0x60 over the hardware I2C block 0x32060000) and then the clock.
 *
 * Self-contained: no DT node needed, works built in or as gta8-cpufreq.ko.
 *   gta8_cpufreq.stage=0  (default) read and log everything, change nothing
 *   gta8_cpufreq.stage=1  cpufreq up to the bootloader's speeds (1536 / 1228.8 MHz)
 *   gta8_cpufreq.stage=2  full range (2002 MHz)
 * Stage 0 ends with one line STAGE1_OK or STAGE1_NO: reasons. Stage 1 and 2 refuse to start on the same reasons.
 * echo 1 > /sys/module/gta8_cpufreq/parameters/dump = log all registers again at any time.
 *
 * Sources: vendor drivers/cpufreq/sprd-hwdvfs-{normal,archdata}.c, drivers/i2c/busses/i2c-sprd-hw.c and the
 * tablet's own 4.14 device tree (display/live.dts). NOTES.md says where we differ and what is unproven.
 */
#include <linux/bitfield.h>
#include <linux/bitops.h>
#include <linux/cpufreq.h>
#include <linux/cpumask.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_qos.h>
#include <linux/reboot.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <linux/smp.h>
#include <linux/spi/spi.h>
#include <linux/spinlock.h>
#include <linux/thermal.h>
#include <linux/workqueue.h>

static int stage;
module_param(stage, int, 0444);
MODULE_PARM_DESC(stage, "0 = read only (default), 1 = up to the boot speeds, 2 = full range");
static bool big = true;
module_param(big, bool, 0444);
MODULE_PARM_DESC(big, "0 = leave cpu6-7 and their voltage chip alone");
static uint lit_max, big_max;
module_param(lit_max, uint, 0444);
MODULE_PARM_DESC(lit_max, "stage 2: highest cpu0-5 speed in kHz, not below the boot speed (0 = no limit)");
module_param(big_max, uint, 0444);
MODULE_PARM_DESC(big_max, "stage 2: highest cpu6-7 speed in kHz, not below the boot speed (0 = no limit)");
static int throttle_c = 80;
module_param(throttle_c, int, 0644);
MODULE_PARM_DESC(throttle_c, "hottest CPU sensor in C from which the CPUs step down, at most to the boot speeds");

/* ---- registers ---- */
#define AON_APB			0x327d0000	/* +0x1000 = set alias */
#define AON_EB1			0x04
#define AON_EB1_DVFS		BIT(7)		/* DT module-enable-cfg <4 7> */
#define AON_EB2			0x08
#define AON_EB2_I2C		BIT(7)
#define PMU_APB			0x327e0000
#define PMU_DVFS_BLOCK_SD	0x4fc		/* bit 0 cpu0, bit 1 cpu1 */
#define SET_ALIAS		0x1000
#define AON_CLK			0x32080000
#define CLK_AON_I2C		0x27c		/* [2:0] 1 = 26 MHz crystal */
#define CLK_TOP_DVFS		0x2d8		/* [1:0] 3 = 128 MHz */
#define ANLG_G2			0x323b0000	/* MPLL1 */
#define ANLG_G3			0x323c0000	/* MPLL0, MPLL2 */

#define TOP_DVFS		0x322a0000
#define TOP_CPU0_SW		0x68		/* bit 20 software tuning, [3:1] judge voltage */
#define TOP_CPU0_STATE		0x70
#define TOP_CPU1_SW		0x94		/* bit 0 software tuning */
#define TOP_CPU1_STATE		0x9c
#define TOP_CPU0_VOLT(g)	(0xf4 + (g) / 3 * 4)	/* 9 bits, 3 per word */
#define TOP_CPU1_TYPE		0x120		/* bit 0 = external I2C buck */
#define TOP_CPU1_VOLT(g)	(0x12c + (g) / 4 * 4)	/* 7 bits, 4 per word */
#define TOP_CPU1_SW_I2C		0x138		/* [17:15] judge voltage */
#define TOP_SUBSYS_EN		0x150		/* bit 6 cpu0, bit 7 cpu1: 1 = software; other bits: not ours */
#define TOP_IDLE_VOLT		0x16c		/* [5:3] cpu0, [2:0] cpu1; other bits: not ours */

#define APCPU_DVFS		0x322a8000
#define AP_AUTO_TUNE		0x18		/* bit 0 periph, 1 scu, 2 gic */
#define AP_IDLE_DISABLE		0x1c
#define AP_IDLE_DISABLE_ALL	0xfdf		/* every device of the DT; bit 5 (atb) is not in it */
#define AP_CPU0_SW		0x20
#define AP_CPU1_SW		0x24
#define AP_VOLT_DBG		0x30
#define AP_CGM_DBG0		0x38
#define AP_CGM_DBG1		0x3c
#define AP_CGM_DBG2		0x40
#define AP_CPU0_STATE		0x44
#define AP_CPU1_STATE		0x4c
#define AP_MAP_LIT		0x60
#define AP_MAP_BIG		0xa0
#define AP_MAP_SCU		0x180
#define AP_MAP_PERIPH		0x1f4
#define AP_MAP_GIC		0x280
#define AP_IDX_LIT		0x214
#define AP_IDX_BIG		0x224
#define AP_IDX_SCU		0x22c
#define AP_MPLL_IDX_READ	0x2d0

/* hardware I2C block, vendor i2c-sprd-hw.c */
#define I2C_HW			0x32060000
#define I2C_CTL			0x00
#define I2C_STATUS		0x14
#define I2C_RX_ACK		BIT(1)		/* set = no acknowledge */
#define I2C_DVD0		0x20
#define I2C_DVD1		0x24
#define I2C_STA0_DVD		0x28
#define I2C_RST			0x2c
#define I2C_HW_CTL		0x30
#define I2C_CHNL_PRIL		0x34
#define I2C_ARM_RD_CMD		0x13c
#define I2C_ARM_RD_DATA		0x140
#define I2C_RD_BUSY		BIT(31)
#define BUCK_ADDR		0x60
#define BUCK_VSEL0		0x00
#define BUCK_ID1		0x03

#define PMIC_DCDC_CPU_VOL	0x1844		/* 9 bits, 3125 uV per step */

#define FUSE_COPY		0x800		/* bootloader's fuse copy, words from +4 (thermal/gta8-efuse.c) */

/* ---- tables ---- */
#define NLIT	11
#define NBIG	7
#define GRADES	7

struct row { u8 sel, div, volt, scu, periph, gic, mpll; };
struct srow { u8 sel, div, volt, ace, mpll; };
struct prow { u8 sel, div, volt; };

/*
 * One fixed table per fuse bin instead of the vendor's cold/hot pair that gets rewritten while running: every grade
 * is the HIGHER of the vendor's normal and "-65" (hot) voltage of the frequencies using it, never above the vendor's
 * own top voltage, so nothing in the hardware changes when the chip crosses 65 C. The rows are the vendor's
 * (T618 = T618-2, and T618-1 = T618-1-65). The hot table of bin 2 has no 2002 MHz: that is a speed limit here.
 */
struct bin_tbl {
	const char *name;
	int lit_n;			/* grades used; the big cores always use 6 */
	u32 lit_uv[GRADES], big_uv[GRADES];
	u32 lit_hot_khz, big_hot_khz;	/* limit at 65 C and above */
	struct row lit[NLIT], big[NBIG];
	struct srow scu[10];
	struct prow periph[6], gic[6];
};

#define BIG_ROWS { \
	{ 0, 0, 0, 0, 0, 0, 0 }, { 1, 0, 0, 3, 1, 1, 0 }, { 3, 0, 1, 5, 4, 4, 0 }, { 2, 0, 2, 6, 4, 4, 0 }, \
	{ 3, 0, 3, 7, 4, 5, 1 }, { 3, 0, 4, 8, 4, 5, 3 }, { 3, 0, 5, 9, 5, 5, 4 } }

static const struct bin_tbl bin_t618_2 = {
	.name = "T618-2 (highest voltages)",
	.lit_n = 7,
	.lit_uv = { 762500, 793750, 884375, 906250, 971875, 1009375, 1050000 },
	.big_uv = { 750000, 850000, 880000, 960000, 1020000, 1050000 },
	.lit_hot_khz = 1820000, .big_hot_khz = 1872000,
	.lit = {
		{ 0, 0, 0, 0, 0, 0, 0 }, { 1, 1, 0, 1, 1, 1, 0 }, { 2, 1, 0, 2, 1, 1, 0 }, { 3, 0, 0, 2, 1, 1, 0 },
		{ 3, 0, 0, 3, 1, 1, 1 }, { 1, 0, 1, 4, 1, 1, 0 }, { 3, 0, 2, 5, 4, 4, 2 }, { 2, 0, 3, 6, 4, 4, 0 },
		{ 3, 0, 4, 7, 4, 5, 3 }, { 3, 0, 5, 8, 4, 5, 4 }, { 3, 0, 6, 9, 5, 5, 5 } },
	.big = BIG_ROWS,
	.scu = {
		{ 0, 0, 0, 0, 0 }, { 3, 0, 0, 1, 0 }, { 3, 0, 0, 1, 1 }, { 1, 0, 0, 1, 0 }, { 3, 0, 1, 1, 2 },
		{ 3, 0, 2, 1, 3 }, { 3, 0, 3, 1, 4 }, { 3, 0, 4, 1, 5 }, { 3, 0, 5, 1, 6 }, { 3, 0, 6, 1, 7 } },
	.periph = { { 0, 0, 0 }, { 1, 0, 0 }, { 2, 1, 2 }, { 3, 1, 2 }, { 2, 0, 2 }, { 3, 0, 6 } },
	.gic = { { 0, 0, 0 }, { 1, 0, 0 }, { 2, 1, 2 }, { 3, 1, 2 }, { 2, 0, 2 }, { 3, 0, 2 } },
};

static const struct bin_tbl bin_t618_1 = {
	.name = "T618-1",
	.lit_n = 6,
	.lit_uv = { 750000, 834375, 853125, 921875, 959375, 1021875 },
	.big_uv = { 750000, 800000, 820000, 910000, 970000, 1020000 },
	.lit_hot_khz = 2002000, .big_hot_khz = 2002000,
	.lit = {
		{ 0, 0, 0, 0, 0, 0, 0 }, { 1, 1, 0, 1, 1, 1, 0 }, { 2, 1, 0, 2, 1, 1, 0 }, { 3, 0, 0, 2, 1, 1, 0 },
		{ 3, 0, 0, 3, 1, 1, 1 }, { 1, 0, 0, 4, 1, 1, 0 }, { 3, 0, 1, 5, 4, 4, 2 }, { 2, 0, 2, 6, 4, 4, 0 },
		{ 3, 0, 3, 7, 4, 5, 3 }, { 3, 0, 4, 8, 4, 5, 4 }, { 3, 0, 5, 9, 5, 5, 5 } },
	.big = BIG_ROWS,
	.scu = {
		{ 0, 0, 0, 0, 0 }, { 3, 0, 0, 1, 0 }, { 3, 0, 0, 1, 1 }, { 1, 0, 0, 1, 0 }, { 3, 0, 0, 1, 2 },
		{ 3, 0, 1, 1, 3 }, { 3, 0, 2, 1, 4 }, { 3, 0, 3, 1, 5 }, { 3, 0, 4, 1, 6 }, { 3, 0, 5, 1, 7 } },
	.periph = { { 0, 0, 0 }, { 1, 0, 0 }, { 2, 1, 1 }, { 3, 1, 1 }, { 2, 0, 1 }, { 3, 0, 5 } },
	.gic = { { 0, 0, 0 }, { 1, 0, 0 }, { 2, 1, 1 }, { 3, 1, 1 }, { 2, 0, 1 }, { 3, 0, 1 } },
};

static const u32 lit_khz[NLIT] = { 26000, 614400, 768000, 962000, 1144000, 1228800, 1482000, 1536000, 1716000,
				   1820000, 2002000 };
static const u32 big_khz[NBIG] = { 26000, 1228800, 1482000, 1536000, 1742000, 1872000, 2002000 };

/* PLL settings: N[14:4], postdiv[3], icp[2:0]; f = 26 MHz * N. val 0 = the vendor kernel never writes this one,
 * hardware or bootloader must have the right value: checked against mhz before anything is changed. */
struct mpll_tbl {
	u32 ctrl;		/* APCPU_DVFS: bit 1 relock, bit 0 power down by hardware */
	bool g2;
	u16 sel_reg, sel_clr;	/* let the hardware index pick N, icp and postdiv */
	u16 idx0;		/* index 0 register */
	struct { u16 val, mhz; } e[8];
};

static const struct mpll_tbl mplls[3] = {
	{ 0x244, false, 0x98, BIT(4) | BIT(6) | BIT(7), 0x78,
	  { { 0, 962 }, { 0, 1144 }, { 0, 1482 }, { 0, 1716 }, { 0, 1820 }, { 0x4d5 }, { 0x4d5 }, { 0x4d5 } } },
	{ 0x258, true, 0x44, BIT(4) | BIT(6) | BIT(7), 0x24,
	  { { 0, 1482 }, { 0, 1742 }, { 0x464 }, { 0x484 }, { 0x4d5 }, { 0x4d5 }, { 0x4d5 }, { 0x4d5 } } },
	{ 0x26c, false, 0xdc, BIT(3) | BIT(5) | BIT(6), 0xbc,
	  { { 0, 546 }, { 0, 650 }, { 0, 962 }, { 0x270 }, { 0x2b0 }, { 0x2f1 }, { 0x331 }, { 0x362 } } },
};

static const u16 up_reg[2][4] = { { 0x58, 0x54, 0x50, 0x110 }, { 0x84, 0x80, 0x7c, 0x118 } };
static const u16 down_reg[2][4] = { { 0x64, 0x60, 0x5c, 0x114 }, { 0x90, 0x8c, 0x88, 0x11c } };

/* ---- state ---- */
struct cluster {
	const char *name;
	int id, first_cpu, ncpu;
	int nrow, park, boot;		/* rows; the vendor's init index; index of the bootloader's speed */
	u32 map, idx;
	const u32 *khz;
	const struct row *rows;
	const u32 *uv;
	int ngrade;
	u32 hot_khz;			/* limit at 65 C and above */
	bool ok, dead_row[NLIT];
	struct cpufreq_frequency_table table[NLIT + 1];
	int ntab, boot_lvl, lvl;	/* usable speeds, the boot one, the one the limiter allows now */
	struct freq_qos_request req;
	bool req_on;
};

static struct cluster cl[2] = {
	{ .name = "cpu0-5", .id = 0, .first_cpu = 0, .ncpu = 6, .nrow = NLIT, .park = 2, .boot = 7,
	  .map = AP_MAP_LIT, .idx = AP_IDX_LIT, .khz = lit_khz },
	{ .name = "cpu6-7", .id = 1, .first_cpu = 6, .ncpu = 2, .nrow = NBIG, .park = 1, .boot = 1,
	  .map = AP_MAP_BIG, .idx = AP_IDX_BIG, .khz = big_khz },
};

static void __iomem *aon, *pmu, *aonclk, *g2, *g3, *top, *ap, *i2c, *fuse;
static struct regmap *pmic;
static const struct bin_tbl *bt;
static DEFINE_RAW_SPINLOCK(idx_lock);
static bool shut, touched, registered;
static DEFINE_MUTEX(cap_lock);
static bool hot = true;		/* until a sensor says otherwise */
static unsigned long cool_since, step_time;

static void rmw(void __iomem *r, u32 mask, u32 val)
{
	writel((readl(r) & ~mask) | (val & mask), r);
}

static void __iomem *anlg(const struct mpll_tbl *m)
{
	return m->g2 ? g2 : g3;
}

static int mpll_mhz(u32 v)
{
	return 26 * FIELD_GET(GENMASK(14, 4), v) / (v & BIT(3) ? 2 : 1);
}

/* DVFS block registers may only be read while its clock is on */
static bool dvfs_on(void)
{
	return readl(aon + AON_EB1) & AON_EB1_DVFS;
}

static u32 lit_enc(u32 uv)
{
	u32 v = DIV_ROUND_UP(uv, 3125);

	return v >> 6 ? v : v | 0x40;		/* vendor rule */
}

static u32 big_enc(u32 uv)
{
	return DIV_ROUND_UP(uv - 600000, 10000) | 0x40;	/* 0x40 = Samsung: forced PWM */
}

static u32 enc(struct cluster *c, int grade)
{
	return c->id ? big_enc(c->uv[grade]) : lit_enc(c->uv[grade]);
}

/* ---- voltage read-back ---- */
static int buck_read(u8 reg)
{
	u32 v;
	int ret;

	if (readl(i2c + I2C_STATUS) & I2C_RX_ACK) {
		pr_warn("gta8-cpufreq: I2C: old no-ack state, clearing\n");
		writel(1, i2c + I2C_RST);
		rmw(i2c + I2C_STATUS, I2C_RX_ACK, 0);
	}
	writel(BUCK_ADDR << 10 | reg << 2, i2c + I2C_ARM_RD_CMD);
	ret = readl_poll_timeout(i2c + I2C_ARM_RD_DATA, v, !(v & I2C_RD_BUSY), 50, 5000);
	if (!ret && (readl(i2c + I2C_STATUS) & I2C_RX_ACK)) {
		writel(1, i2c + I2C_RST);
		rmw(i2c + I2C_STATUS, I2C_RX_ACK, 0);
		ret = -ENXIO;
	}
	return ret ? ret : v & 0xff;
}

static int volt_read(struct cluster *c)
{
	unsigned int v;
	int ret;

	if (c->id) {
		ret = buck_read(BUCK_VSEL0);
		return ret < 0 ? ret : ret & 0x7f;
	}
	if (!pmic)
		return -ENODEV;
	ret = regmap_read(pmic, PMIC_DCDC_CPU_VOL, &v);
	return ret ? ret : v & 0x1ff;
}

#define BUCK_EN			BIT(7)

/* the raw register, not the 7 bits the DVFS hardware knows: enabled and enough for 1228.8 MHz? */
static bool buck_ok(const char *when)
{
	int v = buck_read(BUCK_VSEL0);

	if (v >= 0 && v & BUCK_EN && 600000 + (v & 0x3f) * 10000 >= 750000)
		return true;
	pr_err("gta8-cpufreq: big buck %s: vsel0 raw %x: %s\n", when, v,
	       v < 0 ? "not readable" : v & BUCK_EN ? "below 750 mV" : "enable bit 7 is 0");
	return false;
}

static int volt_uv(struct cluster *c, int v)
{
	return c->id ? 600000 + (v & 0x3f) * 10000 : v * 3125;
}

/* ---- real clock: 65536 dependent adds = 65536 cycles on A55 and A75, timed with the 26 MHz system counter ---- */
static void measure_fn(void *p)
{
	unsigned long n, x = 0, flags;
	u64 t, best = U64_MAX;
	int i;

	local_irq_save(flags);
	for (i = 0; i < 4; i++) {
		n = 256;
		t = ktime_get_ns();
		asm volatile("1:\n"
			     ".rept 256\n\tadd %0, %0, #1\n.endr\n"
			     "\tsubs %1, %1, #1\n\tb.ne 1b\n"
			     : "+r" (x), "+r" (n) : : "cc");
		t = ktime_get_ns() - t;
		best = min(best, t);
	}
	local_irq_restore(flags);
	*(u32 *)p = div64_u64(65536ULL * 1000000, best);	/* kHz */
}

static int measure_khz(struct cluster *c)
{
	u32 khz = 0;
	int ret = smp_call_function_single(c->first_cpu, measure_fn, &khz, 1);

	return ret ? ret : khz;
}

static bool near_khz(int got, int want)
{
	return got > want - want / 50 && got < want + want / 50;	/* 1482 and 1536 MHz must not pass for each other */
}

/* ---- log ---- */
static void dump_range(const char *n, void __iomem *b, u32 from, u32 to)
{
	u32 r;

	for (r = from; r <= to; r += 16) {
		u32 v[4] = {};
		int i;

		for (i = 0; i < 4 && r + i * 4 <= to; i++)
			v[i] = readl(b + r + i * 4);
		pr_info("gta8-cpufreq: %s+%03x: %08x %08x %08x %08x\n", n, r, v[0], v[1], v[2], v[3]);
	}
}

static void dump_all(void)
{
	int i, k, v;

	pr_info("gta8-cpufreq: gates %08x %08x, top-dvfs clk %x (3 = 128M), i2c clk %x (1 = 26M), dcdc-sd %08x\n",
		readl(aon + AON_EB1), readl(aon + AON_EB2), readl(aonclk + CLK_TOP_DVFS), readl(aonclk + CLK_AON_I2C),
		readl(pmu + PMU_DVFS_BLOCK_SD));
	for (i = 0; i < 3; i++) {
		const struct mpll_tbl *m = &mplls[i];

		pr_info("gta8-cpufreq: mpll%d sel %08x, pmu gate %08x\n", i, readl(anlg(m) + m->sel_reg),
			readl(pmu + 0x190 + i * 4));
		for (k = 0; k < 8; k++) {
			u32 r = readl(anlg(m) + m->idx0 + k * 4);

			pr_info("gta8-cpufreq: mpll%d[%d] %04x = %d MHz (table %d)\n", i, k, r, mpll_mhz(r),
				m->e[k].val ? mpll_mhz(m->e[k].val) : m->e[k].mhz);
		}
	}
	if (dvfs_on()) {
		u32 a = readl(ap + AP_CGM_DBG0), b = readl(ap + AP_CGM_DBG2), d = readl(ap + AP_VOLT_DBG);

		dump_range("top", top, 0x48, 0x64);
		dump_range("top", top, 0x68, 0xb0);
		dump_range("top", top, 0xf4, 0x138);
		dump_range("top", top, 0x144, 0x170);
		dump_range("ap", ap, 0x00, 0x50);
		dump_range("ap", ap, AP_MAP_LIT, 0x88);
		dump_range("ap", ap, AP_MAP_BIG, 0xb8);
		dump_range("ap", ap, AP_MAP_SCU, 0x1a4);
		dump_range("ap", ap, AP_MAP_PERIPH, 0x208);
		dump_range("ap", ap, 0x214, 0x26c);
		dump_range("ap", ap, AP_MAP_GIC, 0x294);
		dump_range("ap", ap, 0x2a0, 0x2a4);
		dump_range("ap", ap, 0x2cc, 0x2e4);
		pr_info("gta8-cpufreq: index lit %d big %d scu %d | cpu0 sel %d div %d volt %d | cpu6 sel %d div %d | scu sel %d div %d volt %d\n",
			readl(ap + AP_IDX_LIT) & 0xf, readl(ap + AP_IDX_BIG) & 0xf, readl(ap + AP_IDX_SCU) & 0xf,
			a & 3, a >> 2 & 7, d & 7, b >> 10 & 3, b >> 12 & 7, a >> 20 & 3, a >> 22 & 7, d >> 12 & 7);
		pr_info("gta8-cpufreq: hardware dvfs: cpu0-5 %s, cpu6-7 %s\n",
			readl(top + TOP_CPU0_SW) & BIT(20) || readl(top + TOP_SUBSYS_EN) & BIT(6) ? "off" : "on",
			readl(top + TOP_CPU1_SW) & BIT(0) || readl(top + TOP_SUBSYS_EN) & BIT(7) ? "off" : "on");
	} else {
		pr_info("gta8-cpufreq: DVFS block clock is off, its registers were not read\n");
	}
	if (readl(aon + AON_EB2) & AON_EB2_I2C) {
		/* only the registers the vendor driver dumps: others are FIFOs */
		static const u16 regs[] = { 0x00, 0x14, 0x18, 0x20, 0x24, 0x28, 0x30, 0x34, 0x60, 0x64, 0x144, 0x148 };

		for (i = 0; i < ARRAY_SIZE(regs); i++)
			pr_info("gta8-cpufreq: i2c+%03x: %08x\n", regs[i], readl(i2c + regs[i]));
	} else {
		pr_info("gta8-cpufreq: hardware I2C clock is off, its registers were not read\n");
	}
	v = volt_read(&cl[0]);
	if (v < 0)
		pr_info("gta8-cpufreq: cpu0-5 voltage not readable (%d)\n", v);
	else
		pr_info("gta8-cpufreq: cpu0-5 voltage %d uV (raw %x)\n", volt_uv(&cl[0], v), v);
	for (i = 0; i < 2; i++)
		pr_info("gta8-cpufreq: %s measured %d kHz\n", cl[i].name, measure_khz(&cl[i]));
}

static int dump_set(const char *val, const struct kernel_param *kp)
{
	if (!registered)
		return -ENODEV;
	dump_all();
	return 0;
}
static const struct kernel_param_ops dump_ops = { .set = dump_set };
module_param_cb(dump, &dump_ops, NULL, 0200);

/* ---- index ---- */
static void set_index(struct cluster *c, int idx)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&idx_lock, flags);
	if (!shut)
		writel(idx, ap + c->idx);
	raw_spin_unlock_irqrestore(&idx_lock, flags);
}

/* back to the bootloader's speeds; any context, also from a dying kernel */
static void back_to_boot(void)
{
	unsigned long flags;
	bool locked = false;
	int i;

	local_irq_save(flags);
	for (i = 0; i < 1000 && !(locked = raw_spin_trylock(&idx_lock)); i++)
		udelay(1);
	if (touched && !shut)
		for (i = 0; i < 2; i++)
			if (cl[i].ok)
				writel(cl[i].boot, ap + cl[i].idx);
	shut = true;
	if (locked)
		raw_spin_unlock(&idx_lock);
	local_irq_restore(flags);
	if (touched)
		udelay(2000);		/* let the voltage transfer finish before a reset can cut it */
}

/* ---- set-up, in the vendor's order ---- */
static void i2c_setup(void)
{
	writel(AON_EB2_I2C, aon + SET_ALIAS + AON_EB2);
	rmw(aonclk + CLK_AON_I2C, 7, 1);
	udelay(10);
	if (readl(i2c + I2C_STATUS) & I2C_RX_ACK) {
		writel(1, i2c + I2C_RST);
		rmw(i2c + I2C_STATUS, I2C_RX_ACK, 0);
	}
	writel(BIT(8), i2c + I2C_CTL);
	writel(3 << 16 | 5, i2c + I2C_DVD0);	/* 1 MHz from 26 MHz: dvd 5, high 5*2*2/6, low 5*2*3/6 */
	writel(0, i2c + I2C_DVD1);
	writel(20, i2c + I2C_STA0_DVD);		/* 8 * 26000000 / 10000000 */
	rmw(i2c + I2C_CTL, BIT(2) | BIT(1), BIT(2) | BIT(1));
	writel(0x30, i2c + I2C_HW_CTL);
	writel(0x64, i2c + I2C_CHNL_PRIL);
}

static void mpll_setup(void)
{
	int i, k;

	for (i = 0; i < 3; i++) {
		const struct mpll_tbl *m = &mplls[i];

		if (i == 1 && !big)
			continue;		/* MPLL1 serves cpu6-7 only */
		rmw(ap + m->ctrl, BIT(1), BIT(1));
		rmw(ap + m->ctrl, BIT(0), BIT(0));
		rmw(anlg(m) + m->sel_reg, m->sel_clr, 0);
		for (k = 0; k < 8; k++)
			if (m->e[k].val)
				rmw(anlg(m) + m->idx0 + k * 4, 0x7fff, m->e[k].val);
	}
}

static void volt_setup(struct cluster *c)
{
	const int slew = c->id ? 4000 : 9375, margin = c->id ? 20 : 40;	/* uV/us, us */
	int g, i, diff = 0;

	if (c->id)
		rmw(top + TOP_CPU1_TYPE, BIT(0), BIT(0));
	for (g = 0; g < c->ngrade; g++) {
		if (c->id)
			rmw(top + TOP_CPU1_VOLT(g), 0x7f << g % 4 * 7, enc(c, g) << g % 4 * 7);
		else
			rmw(top + TOP_CPU0_VOLT(g), 0x1ff << g % 3 * 9, enc(c, g) << g % 3 * 9);
	}
	/* tell the hardware which grade it starts from */
	if (c->id) {
		rmw(top + TOP_CPU1_SW_I2C, 7 << 15, 0);
		rmw(ap + AP_CPU1_SW, 7 << 4, 5 << 4);
	} else {
		rmw(top + TOP_CPU0_SW, 7 << 1, 0);
		rmw(ap + AP_CPU0_SW, 7 << 4, 6 << 4);
	}
	/* wait times for a jump of i+1 grades, in 128 MHz cycles (the last one repeats, as in the vendor code) */
	for (i = 0; i < c->ngrade; i++) {
		int sh = i % 2 * 16, d = 0;
		u32 cyc;

		for (g = 0; g + i + 1 < c->ngrade; g++)
			d = max(d, (int)(c->uv[g + i + 1] - c->uv[g]));
		if (d)
			diff = d;
		cyc = (diff / slew + margin) * 128;
		rmw(top + up_reg[c->id][i / 2], 0xffff << sh, cyc << sh);
		rmw(top + down_reg[c->id][i / 2], 0xffff << sh, cyc << sh);
	}
	writel(BIT(c->id), pmu + SET_ALIAS + PMU_DVFS_BLOCK_SD);
	if (c->id)
		rmw(top + TOP_IDLE_VOLT, 7, c->ngrade - 1);
	else
		rmw(top + TOP_IDLE_VOLT, 7 << 3, (c->ngrade - 1) << 3);
}

static u32 row_val(struct cluster *c, const struct row *r)
{
	return r->sel | r->div << 2 | r->scu << 5 | r->periph << 9 | r->mpll << 12 | r->volt << 15 |
	       r->gic << (c->id ? 21 : 18);
}

/* which of a cluster's two "software" bits are set: 3 = hardware DVFS off, as from the bootloader */
static u32 sw_bits(struct cluster *c)
{
	bool a = readl(top + (c->id ? TOP_CPU1_SW : TOP_CPU0_SW)) & (c->id ? BIT(0) : BIT(20));

	return a | !!(readl(top + TOP_SUBSYS_EN) & BIT(6 + c->id)) << 1;
}

/* the map rows and voltages in the hardware are exactly the ones this driver writes */
static bool our_table(struct cluster *c)
{
	int k, g;

	for (k = 0; k < c->nrow; k++)
		if (readl(ap + c->map + k * 4) != row_val(c, &c->rows[k]))
			return false;
	for (g = 0; g < c->ngrade; g++) {
		u32 v = c->id ? readl(top + TOP_CPU1_VOLT(g)) >> g % 4 * 7 & 0x7f :
				readl(top + TOP_CPU0_VOLT(g)) >> g % 3 * 9 & 0x1ff;

		if (v != enc(c, g))
			return false;
	}
	return true;
}

static void map_setup(void)
{
	int i, k;

	/*
	 * The cpu6-7 rows are written with big=0 too: SCU, periph and GIC follow the votes of both clusters, so they
	 * must not see the bootloader's rows. Row 1 is the clock cpu6-7 already run on (checked before), and with the
	 * software bits set the DVFS hardware sends nothing to the buck.
	 */
	for (i = 0; i < 2; i++)
		for (k = 0; k < cl[i].nrow; k++)
			writel(row_val(&cl[i], &cl[i].rows[k]), ap + cl[i].map + k * 4);
	for (k = 0; k < 10; k++)
		writel(bt->scu[k].sel | bt->scu[k].div << 2 | bt->scu[k].ace << 5 | bt->scu[k].mpll << 8 |
		       bt->scu[k].volt << 11, ap + AP_MAP_SCU + k * 4);
	for (k = 0; k < 6; k++) {
		writel(bt->periph[k].sel | bt->periph[k].div << 2 | bt->periph[k].volt << 5, ap + AP_MAP_PERIPH + k * 4);
		writel(bt->gic[k].sel | bt->gic[k].div << 2 | bt->gic[k].volt << 5, ap + AP_MAP_GIC + k * 4);
	}
}

static void hw_enable(struct cluster *c)
{
	if (c->id)
		rmw(top + TOP_CPU1_SW, BIT(0), 0);
	else
		rmw(top + TOP_CPU0_SW, BIT(20), 0);
	rmw(top + TOP_SUBSYS_EN, BIT(6 + c->id), 0);
}

/* cpu6-7 only: lowest-voltage row, then take the buck away from the DVFS hardware. Not a vendor step. */
static void big_off(void)
{
	set_index(&cl[1], cl[1].park);
	udelay(200);			/* longest voltage wait is 95 us; then the clock switch */
	rmw(top + TOP_CPU1_SW, BIT(0), BIT(0));
	rmw(top + TOP_SUBSYS_EN, BIT(7), BIT(7));
	pr_err("gta8-cpufreq: cpu6-7: hardware dvfs switched off again\n");
}

/* highest speed (up to the boot one) the voltage that is really there can carry */
static void retreat(struct cluster *c)
{
	int v, i, k, last = c->nrow - 1;

	if (c->id)
		big_off();
	/* leave the last row before giving it its real, fast clock back */
	set_index(c, c->park);
	usleep_range(2000, 2500);
	writel(row_val(c, &c->rows[last]), ap + c->map + last * 4);
	v = volt_read(c);
	i = c->park;
	for (k = c->park + 1; v >= 0 && k <= c->boot; k++)
		if (!c->dead_row[k] && v >= enc(c, c->rows[k].volt))
			i = k;
	set_index(c, i);
	pr_err("gta8-cpufreq: %s stays at %u kHz, not registered\n", c->name, c->khz[i]);
}

static u32 stage_khz(struct cluster *c)
{
	u32 max = c == &cl[0] ? lit_max : big_max, top = c->khz[c->nrow - 1];

	if (stage < 2)
		return c->khz[c->boot];
	/* speeds above this are neither tested nor offered */
	return max ? clamp(max, c->khz[c->boot], top) : top;
}

/* ---- temperature: 65 C = the vendor's hot limit, throttle_c = step down to the boot speeds ---- */
static const char * const zones[] = {
	"big0-thermal", "big1-thermal", "big2-thermal", "lit0-thermal", "lit1-thermal", "lit2-thermal", "lit3-thermal",
	"lit4-thermal", "lit5-thermal", "cputop-thermal",
};

static int hottest(void)
{
	int i, t, max_t = INT_MIN;

	for (i = 0; i < ARRAY_SIZE(zones); i++) {
		struct thermal_zone_device *tz = thermal_zone_get_zone_by_name(zones[i]);

		if (IS_ERR(tz) || thermal_zone_get_temp(tz, &t) || t < -30000 || t > 150000)
			continue;
		max_t = max(max_t, t);
	}
	return max_t;
}

/*
 * Prove the path before cpufreq may use it. First the voltage alone: the last map row temporarily holds the parked
 * clock with each voltage grade in turn, and the chip that makes the voltage must report the value. Then every
 * speed: the measured clock must be right, else that speed is dropped.
 */
static bool prove(struct cluster *c)
{
	int last = c->nrow - 1, g, i, v, k, n = 0, t = hottest();
	struct row r = c->rows[c->park];
	u32 limit = stage_khz(c);

	if (t == INT_MIN || t >= (throttle_c - 5) * 1000)
		limit = min(limit, c->khz[c->boot]);
	else if (t >= 65000)
		limit = min(limit, c->hot_khz);

	/* grade 0 last: the hardware was told it is there already, so at first it would not send anything */
	for (i = 1; i <= c->ngrade; i++) {
		g = i % c->ngrade;
		r.volt = g;
		set_index(c, c->park);
		usleep_range(1500, 2000);
		writel(row_val(c, &r), ap + c->map + last * 4);
		set_index(c, last);
		usleep_range(1500, 2000);
		if (c->id && !buck_ok("after a grade")) {
			retreat(c);
			return false;
		}
		v = volt_read(c);
		pr_info("gta8-cpufreq: %s grade %d: want %x (%u uV), have %x\n", c->name, g, enc(c, g), c->uv[g], v);
		if (v != enc(c, g)) {
			pr_err("gta8-cpufreq: %s voltage does not follow\n", c->name);
			retreat(c);
			dump_all();
			return false;
		}
	}
	set_index(c, c->park);
	usleep_range(1500, 2000);
	writel(row_val(c, &c->rows[last]), ap + c->map + last * 4);

	for (i = 1; i < c->nrow; i++) {
		if (c->dead_row[i])
			continue;
		if (c->khz[i] > limit) {
			/* too hot (or no sensor) to try it now, so it is not offered at all */
			c->dead_row[i] = true;
			continue;
		}
		set_index(c, i);
		usleep_range(1500, 2000);
		if (c->id && !buck_ok("after a speed")) {
			retreat(c);
			return false;
		}
		k = measure_khz(c);
		v = volt_read(c);
		pr_info("gta8-cpufreq: %s index %d: want %u kHz, measured %d, voltage raw %x\n", c->name, i, c->khz[i], k, v);
		if (v < 0 || (c->id ? v != enc(c, c->rows[i].volt) : v < enc(c, c->rows[i].volt))) {
			pr_err("gta8-cpufreq: %s voltage wrong\n", c->name);
			retreat(c);
			return false;
		}
		if (!near_khz(k, c->khz[i])) {
			pr_err("gta8-cpufreq: %s %u kHz dropped\n", c->name, c->khz[i]);
			c->dead_row[i] = true;
			set_index(c, c->park);
			usleep_range(1500, 2000);
		}
	}
	if (c->dead_row[c->boot]) {
		retreat(c);
		return false;
	}
	set_index(c, c->boot);
	for (i = 1; i < c->nrow; i++) {
		if (c->khz[i] > stage_khz(c) || c->dead_row[i])
			continue;
		if (i == c->boot)
			c->boot_lvl = c->lvl = n;
		c->table[n].driver_data = i;
		c->table[n++].frequency = c->khz[i];
	}
	c->table[n].frequency = CPUFREQ_TABLE_END;
	c->ntab = n;
	c->ok = true;
	return true;
}

/* ---- the verdict: stage 0 prints it, stage 1 and 2 obey it. Reads only. ---- */
static char why[512];
static int why_n;

static __printf(1, 2) void no(const char *fmt, ...)
{
	va_list ap_;

	why_n += scnprintf(why + why_n, sizeof(why) - why_n, "%s", why_n ? "; " : "");
	va_start(ap_, fmt);
	why_n += vscnprintf(why + why_n, sizeof(why) - why_n, fmt, ap_);
	va_end(ap_);
}

static bool verdict(void)
{
	static const int want_khz[2] = { 1536000, 1228800 };
	int i, k, v;

	why_n = 0;
	why[0] = 0;
	/* PLL entries the vendor kernel never writes */
	for (i = 0; i < 3; i++)
		for (k = 0; k < 8 && !mplls[i].e[k].val; k++) {
			if (i == 1 && !big)
				continue;	/* MPLL1 serves cpu6-7 only */
			v = mpll_mhz(readl(anlg(&mplls[i]) + mplls[i].idx0 + k * 4));
			if (v != mplls[i].e[k].mhz)
				no("mpll%d[%d] %d MHz, not %d", i, k, v, mplls[i].e[k].mhz);
		}
	v = readl(aonclk + CLK_TOP_DVFS) & 3;
	if (v != 3)
		no("top-dvfs clk %d, not 3", v);
	if (dvfs_on()) {
		u32 a = readl(ap + AP_CGM_DBG0), b = readl(ap + AP_CGM_DBG2);

		for (i = 0; i < 2; i++) {
			v = sw_bits(&cl[i]);
			if (v == 3)
				continue;
			if (our_table(&cl[i]))
				pr_info("gta8-cpufreq: %s: hardware dvfs already on, with our table\n", cl[i].name);
			else
				no("%s hardware dvfs on with a foreign table (software bits %d)", cl[i].name, v);
		}
		if ((a & 3) != 2 || (a >> 2 & 7))
			no("cpu0 sel %d div %d, not 2/0", a & 3, a >> 2 & 7);
		if ((b >> 10 & 3) != 1 || (b >> 12 & 7))
			no("cpu6 sel %d div %d, not 1/0", b >> 10 & 3, b >> 12 & 7);
	} else {
		no("dvfs clock off, clock selection not readable (stage 1 turns it on and looks again)");
	}
	for (i = 0; i < 2; i++) {
		v = measure_khz(&cl[i]);
		if (!near_khz(v, want_khz[i]))
			no("%s measured %d kHz, not %d", cl[i].name, v, want_khz[i]);
	}
	v = volt_read(&cl[0]);
	if (v < 0x11d)
		no("pmic raw %d, below 285 (0x11d) or not readable", v);
	if (why_n)
		pr_info("gta8-cpufreq: STAGE1_NO: %s\n", why);
	else
		pr_info("gta8-cpufreq: STAGE1_OK\n");
	return !why_n;
}

static void read_bins(void)
{
	u32 cal0 = readl(fuse + 4 + 14 * 4), cal1 = readl(fuse + 4 + 15 * 4);
	int lit = 0, bg = 0;

	if (cal0 && cal1 && cal0 != ~0u && cal1 != ~0u) {
		lit = readl(fuse + 4 + 0x14) >> 24 & 7;		/* byte 0x17 */
		bg = readl(fuse + 4 + 0x18) >> 24 & 7;		/* byte 0x1b */
	} else {
		pr_warn("gta8-cpufreq: no fuse copy, using the highest voltages\n");
	}
	bt = lit == 1 ? &bin_t618_1 : &bin_t618_2;
	cl[0].rows = bt->lit;
	cl[0].uv = bt->lit_uv;
	cl[0].ngrade = bt->lit_n;
	cl[0].hot_khz = bt->lit_hot_khz;
	/* the big rows are the same in both; voltages follow the big cores' own fuse. A mixed chip takes the high set. */
	if (bg != 1 || lit != 1)
		bg = 2;
	cl[1].rows = bt->big;
	cl[1].uv = bg == 1 ? bin_t618_1.big_uv : bin_t618_2.big_uv;
	cl[1].ngrade = 6;
	cl[1].hot_khz = bg == 1 ? bin_t618_1.big_hot_khz : bin_t618_2.big_hot_khz;
	pr_info("gta8-cpufreq: fuse bins cpu0-5 %d, cpu6-7 %d -> %s\n", lit, bg, bt->name);
}

static s32 cap_khz(struct cluster *c)
{
	s32 f = c->table[c->lvl].frequency;

	return hot ? min_t(s32, f, c->hot_khz) : f;
}

/*
 * Every 0.5 s. From throttle_c on: one speed down per round. Below throttle_c - 5: one up per 2 s. Between: hold.
 * 5 C above throttle_c, or no working sensor: boot speeds at once. Never below the boot speeds.
 */
static void temp_fn(struct work_struct *w);
static DECLARE_DELAYED_WORK(temp_work, temp_fn);
static void temp_fn(struct work_struct *w)
{
	static bool blind;
	int t = hottest(), i, lim = throttle_c * 1000;
	bool up = false;

	mutex_lock(&cap_lock);
	if (t == INT_MIN || t >= 65000) {
		hot = true;
		cool_since = jiffies;
	} else if (time_after(jiffies, cool_since + 2 * HZ)) {
		hot = false;
	}
	if (t == INT_MIN || t >= lim - 5000)
		step_time = jiffies;
	else if (time_after(jiffies, step_time + 2 * HZ)) {
		step_time = jiffies;
		up = true;
	}
	if (blind != (t == INT_MIN)) {
		blind = !blind;
		pr_warn("gta8-cpufreq: %s\n", blind ? "no temperature sensor works: boot speeds" : "sensors work again");
	}
	for (i = 0; i < 2; i++) {
		struct cluster *c = &cl[i];
		int old = c->lvl;

		if (!c->ok)
			continue;
		if (t == INT_MIN || t >= lim + 5000)
			c->lvl = c->boot_lvl;
		else if (t >= lim)
			c->lvl = max(c->lvl - 1, c->boot_lvl);
		else if (up)
			c->lvl = min(c->lvl + 1, c->ntab - 1);
		if (c->lvl < old && old == c->ntab - 1)
			pr_info_ratelimited("gta8-cpufreq: %s: %d mC, stepping down\n", c->name, t);
		if (c->req_on)
			freq_qos_update_request(&c->req, cap_khz(c));	/* does nothing when unchanged */
	}
	mutex_unlock(&cap_lock);
	queue_delayed_work(system_freezable_wq, &temp_work, HZ / 2);
}

/* ---- cpufreq ---- */
static struct cluster *cpu_cl(unsigned int cpu)
{
	return &cl[cpu >= 6];
}

static int gcf_init(struct cpufreq_policy *policy)
{
	struct cluster *c = cpu_cl(policy->cpu);
	int i, ret;

	if (!c->ok)
		return -ENODEV;
	for (i = 0; i < c->ncpu; i++)
		cpumask_set_cpu(c->first_cpu + i, policy->cpus);
	policy->driver_data = c;
	policy->freq_table = c->table;
	policy->cpuinfo.transition_latency = 50000;	/* DT clock-latency */
	policy->suspend_freq = c->khz[c->boot];
	mutex_lock(&cap_lock);
	ret = freq_qos_add_request(&policy->constraints, &c->req, FREQ_QOS_MAX, cap_khz(c));
	c->req_on = ret >= 0;
	mutex_unlock(&cap_lock);
	return ret < 0 ? ret : 0;
}

static void gcf_exit(struct cpufreq_policy *policy)
{
	struct cluster *c = policy->driver_data;

	mutex_lock(&cap_lock);
	if (c->req_on)
		freq_qos_remove_request(&c->req);
	c->req_on = false;
	mutex_unlock(&cap_lock);
}

static int gcf_target(struct cpufreq_policy *policy, unsigned int index)
{
	struct cluster *c = policy->driver_data;

	set_index(c, c->table[index].driver_data);
	return 0;
}

static unsigned int gcf_get(unsigned int cpu)
{
	struct cluster *c = cpu_cl(cpu);
	u32 i = readl(ap + c->idx) & 0xf;

	return i < c->nrow ? c->khz[i] : 0;
}

static int gcf_resume(struct cpufreq_policy *policy)
{
	rmw(ap + AP_IDLE_DISABLE, AP_IDLE_DISABLE_ALL, AP_IDLE_DISABLE_ALL);	/* the vendor does this too */
	return 0;
}

static struct cpufreq_driver gcf_driver = {
	.name = "gta8-cpufreq",
	.flags = CPUFREQ_NEED_INITIAL_FREQ_CHECK | CPUFREQ_HAVE_GOVERNOR_PER_POLICY | CPUFREQ_IS_COOLING_DEV,
	.init = gcf_init,
	.exit = gcf_exit,
	.verify = cpufreq_generic_frequency_table_verify,
	.target_index = gcf_target,
	.get = gcf_get,
	.suspend = cpufreq_generic_suspend,
	.resume = gcf_resume,
};

/* normal restart, power off and kexec */
static int gcf_reboot(struct notifier_block *nb, unsigned long a, void *p)
{
	back_to_boot();
	return NOTIFY_DONE;
}
static struct notifier_block gcf_reboot_nb = { .notifier_call = gcf_reboot };
/* emergency restart skips the one above: run just before gta8-failsafe's handler (255) */
static struct notifier_block gcf_restart_nb = { .notifier_call = gcf_reboot, .priority = 256 };

static void find_pmic(void)
{
	struct device_node *np = of_find_compatible_node(NULL, NULL, "sprd,sc2730");
	struct device *dev = np ? bus_find_device_by_of_node(&spi_bus_type, np) : NULL;

	of_node_put(np);
	if (dev) {
		pmic = dev_get_regmap(dev, NULL);
		put_device(dev);
	}
}

static int gcf_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	int ret, i;

	aon = devm_ioremap(dev, AON_APB, 0x3000);
	pmu = devm_ioremap(dev, PMU_APB, 0x3000);
	aonclk = devm_ioremap(dev, AON_CLK, 0x1000);
	g2 = devm_ioremap(dev, ANLG_G2, 0x1000);
	g3 = devm_ioremap(dev, ANLG_G3, 0x1000);
	top = devm_ioremap(dev, TOP_DVFS, 0x1000);
	ap = devm_ioremap(dev, APCPU_DVFS, 0x1000);
	i2c = devm_ioremap(dev, I2C_HW, 0x1000);
	fuse = devm_ioremap(dev, FUSE_COPY, 0x100);
	if (!aon || !pmu || !aonclk || !g2 || !g3 || !top || !ap || !i2c || !fuse)
		return -ENOMEM;
	find_pmic();
	read_bins();
	pr_info("gta8-cpufreq: stage %d%s\n", stage, stage <= 0 ? " (read only)" : "");
	dump_all();
	registered = true;
	if (stage <= 0) {
		verdict();
		return 0;
	}

	if (!dvfs_on()) {
		pr_info("gta8-cpufreq: turning the DVFS clock on\n");
		writel(AON_EB1_DVFS, aon + SET_ALIAS + AON_EB1);
		udelay(10);
	}
	ret = -EINVAL;
	if (!verdict()) {
		pr_err("gta8-cpufreq: not started, speeds and voltages were not touched\n");
		goto err;
	}

	/* the vendor's order from here on */
	if (big) {
		i2c_setup();
		i = buck_read(BUCK_VSEL0);
		ret = buck_read(BUCK_ID1);
		pr_info("gta8-cpufreq: big buck: vsel0 raw %x, id %x\n", i, ret);
		if (ret < 0 || !buck_ok("before the start")) {
			pr_err("gta8-cpufreq: cpu6-7 stay as they are\n");
			big = false;
			if (sw_bits(&cl[1]) != 3)
				big_off();	/* only after a reload */
		}
	}
	touched = true;
	/* reloaded, or started by kexec from a kernel with this driver: the hardware is live, so first go to the
	 * lowest-voltage row, which is what the set-up below tells it to start from */
	for (i = 0; i < 2; i++)
		if (sw_bits(&cl[i]) != 3)
			set_index(&cl[i], cl[i].park);
	usleep_range(2000, 2500);
	mpll_setup();
	volt_setup(&cl[0]);
	if (big)
		volt_setup(&cl[1]);
	rmw(ap + AP_IDLE_DISABLE, AP_IDLE_DISABLE_ALL, AP_IDLE_DISABLE_ALL);
	map_setup();
	set_index(&cl[0], cl[0].park);
	set_index(&cl[1], cl[1].park);		/* also with big=0, see map_setup() */
	writel(3, ap + AP_IDX_SCU);
	rmw(ap + AP_AUTO_TUNE, BIT(1), BIT(1));
	rmw(ap + AP_AUTO_TUNE, BIT(0), BIT(0));
	rmw(ap + AP_AUTO_TUNE, BIT(2), BIT(2));
	hw_enable(&cl[0]);
	usleep_range(1500, 2000);
	ret = -EIO;
	if (!prove(&cl[0]))
		goto err;
	if (big) {
		hw_enable(&cl[1]);
		usleep_range(1500, 2000);
		if (buck_ok("after hardware dvfs on"))
			prove(&cl[1]);
		else
			retreat(&cl[1]);
	}

	register_reboot_notifier(&gcf_reboot_nb);
	register_restart_handler(&gcf_restart_nb);
	cool_since = step_time = jiffies;
	ret = cpufreq_register_driver(&gcf_driver);
	if (ret) {
		pr_err("gta8-cpufreq: cpufreq refused the driver (%d)\n", ret);
		unregister_restart_handler(&gcf_restart_nb);
		unregister_reboot_notifier(&gcf_reboot_nb);
		back_to_boot();
		goto err;
	}
	platform_set_drvdata(pdev, &gcf_driver);
	queue_delayed_work(system_freezable_wq, &temp_work, 0);
	pr_info("gta8-cpufreq: running, cpu0-5 up to %u kHz, cpu6-7 %s\n", stage_khz(&cl[0]),
		cl[1].ok ? "scaling too" : "fixed");
	return 0;
err:
	registered = false;
	return ret;
}

static void gcf_remove(struct platform_device *pdev)
{
	registered = false;
	if (!platform_get_drvdata(pdev))
		return;
	cancel_delayed_work_sync(&temp_work);
	cpufreq_unregister_driver(&gcf_driver);
	unregister_restart_handler(&gcf_restart_nb);
	unregister_reboot_notifier(&gcf_reboot_nb);
	back_to_boot();
	pr_info("gta8-cpufreq: unloaded, %s %d kHz, %s %d kHz\n", cl[0].name, measure_khz(&cl[0]), cl[1].name,
		measure_khz(&cl[1]));
}

static struct platform_driver gcf_platform = {
	.probe = gcf_probe,
	.remove = gcf_remove,
	.driver = { .name = "gta8-cpufreq", .suppress_bind_attrs = true },
};
static struct platform_device *gcf_pdev;

static int __init gcf_module_init(void)
{
	int ret;

	if (!of_machine_is_compatible("samsung,gta8"))
		return -ENODEV;
	ret = platform_driver_register(&gcf_platform);
	if (ret)
		return ret;
	gcf_pdev = platform_device_register_simple("gta8-cpufreq", PLATFORM_DEVID_NONE, NULL, 0);
	if (IS_ERR(gcf_pdev)) {
		platform_driver_unregister(&gcf_platform);
		return PTR_ERR(gcf_pdev);
	}
	return 0;
}
late_initcall(gcf_module_init);		/* built in: after the PMIC driver */

static void __exit gcf_module_exit(void)
{
	platform_device_unregister(gcf_pdev);
	platform_driver_unregister(&gcf_platform);
}
module_exit(gcf_module_exit);

MODULE_DESCRIPTION("Galaxy Tab A8 (UMS512) CPU frequency scaling");
MODULE_LICENSE("GPL");
