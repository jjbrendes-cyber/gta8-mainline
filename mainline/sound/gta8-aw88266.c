// SPDX-License-Identifier: GPL-2.0
/*
 * gta8-aw88266.c - minimal ASoC codec driver for the Awinic AW88266A smart amp (chip ID 0x2013)
 * on the Samsung Galaxy Tab A8 (SM-X200), four amps on AP I2C3 @0x34-0x37.
 *
 * DRAFT (Dec 18 2026, compile-only, NOT run on hardware). Route 3 of sound/NOTES.md (DSP-free).
 *
 * No ACF profile / firmware, no calibration, no Awinic DSP algorithm. Only the vendor's minimal power
 * sequence, with the register meanings from the vendor 4.14 driver
 * (~/code/kernel-gta8/sound/soc/codecs/aw882xx/, refs below are relative to that dir):
 *   start: aw_device.c:1406-1480 (aw_device_start): PWDN=0, wait 2 ms, PLL check (10 x 2 ms),
 *          AMPPD=0, wait 1 ms, SYSST check (10 x 2 ms), HMUTE=0 + fade-in, clear SYSINT.
 *   stop:  aw_device.c:1482-1519 (aw_device_stop): fade-out, HMUTE=1, wait 1 ms, AMPPD=1, PWDN=1.
 *   start is deferred to a work item from mute_stream(unmute), retried 5x like aw882xx.c:386-432
 *   (AW_START_RETRIES = 5, aw882xx.h:18), because the I2S clocks only run once the CPU DAI is triggered.
 *
 * SPEAKER SAFETY - what this driver deliberately does / does not do:
 *  - Volume is an ATTENUATION (SYSCTRL2 VOL, 0.125 dB units, aw_init.c:400-429). Default 30 dB down,
 *    never less than GTA8_AW_MIN_ATTEN_DB (12 dB) whatever the module param says. Fade in/out in 6 dB steps.
 *  - Analog gain (SYSCTRL SET_GAIN) and boost (BSTCTRL*) are left at the chip reset defaults (soft reset at
 *    probe). We never force boost (the vendor's aw_dev_boost_type_set, aw_device.c:1333-1351, is skipped).
 *  - SKIPPED protections (all of these live in the ACF profile / vendor monitor / DSP): Awinic speaker
 *    protection algorithm (Re/temperature model, runs on the AGDSP), per-device Re calibration
 *    (aw_cali.bin), the vbat/temperature monitor gain table (aw_monitor.c + *_monitor.bin), HAGC
 *    (SYSCTRL HAGCE stays at reset default 0), BOP (disabled by vendor too, aw_init.c:541),
 *    the profile's DAC/DSM/boost tuning.
 *  - Replacement: a 500 ms SYSST poll while running; any of OCDS/OTHS/UVLS/BSTOCS/NOCLKS or loss of PLL lock
 *    powers that amp down (mute, AMPPD, PWDN) and it stays down until the next stream start.
 *  - Amps are powered down at probe (after soft reset), on stream stop, remove and shutdown.
 *
 * Reset GPIO (ap_gpio 51, shared by all four) is owned by the gpio-hog in amp-dt-snippet.dtsi (held high);
 * this driver does not touch it.
 */
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/regmap.h>
#include <linux/workqueue.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>

/* Registers, aw_pid_2013_reg.h:8-80 */
#define AW_REG_ID		0x00	/* :8, also soft reset target */
#define AW_REG_SYSST		0x01	/* :9 */
#define AW_REG_SYSINT		0x02	/* :10, latched, read clears (aw_dev_clear_int_status) */
#define AW_REG_SYSINTM		0x03	/* :11 */
#define AW_REG_SYSCTRL		0x04	/* :12 */
#define AW_REG_SYSCTRL2		0x05	/* :13 */
#define AW_REG_I2SCTRL1		0x06	/* :14 */
#define AW_REG_I2SCTRL2		0x07	/* :15 */
#define AW_REG_BSTCTRL2		0x61	/* :50 */
#define AW_REG_MAX		0x7d	/* :80 AW_PID_2013_REG_MAX */

#define AW_CHIP_ID		0x2013	/* aw_pid_2013_reg.h:4 (PID), proven on mainline test 110 */
#define AW_SOFT_RESET_VAL	0x55aa	/* aw882xx.h:50-52 AW882XX_SOFT_RESET_REG/VALUE */

/* SYSST bits, aw_pid_2013_reg.h:175-403 */
#define SYSST_UVLS		BIT(14)	/* :193 under-voltage */
#define SYSST_BSTOCS		BIT(11)	/* :229 boost over-current */
#define SYSST_BSTS		BIT(9)	/* :265 boost finished */
#define SYSST_SWS		BIT(8)	/* :283 amp switching */
#define SYSST_NOCLKS		BIT(5)	/* :301 no clock */
#define SYSST_CLKS		BIT(4)	/* :319 clock stable */
#define SYSST_OCDS		BIT(3)	/* :337 over-current */
#define SYSST_OTHS		BIT(1)	/* :373 over-temperature */
#define SYSST_PLLS		BIT(0)	/* :391 PLL locked */
/* aw_pid_2013_reg.h:427-430 AW_PID_2013_IIS_CHECK (vendor accepts EITHER bit; we require both) */
#define SYSST_IIS_OK		(SYSST_CLKS | SYSST_PLLS)
/* aw_pid_2013_reg.h:422-425 AW_PID_2013_SYSST_CHECK */
#define SYSST_RUN_OK		(SYSST_BSTS | SYSST_SWS | SYSST_CLKS | SYSST_PLLS)
/* our own fault set (subset of the vendor SYSST_CHECK_MASK, aw_pid_2013_reg.h:410-419) */
#define SYSST_FAULTS		(SYSST_UVLS | SYSST_BSTOCS | SYSST_NOCLKS | SYSST_OCDS | SYSST_OTHS)

/* SYSCTRL 0x04 fields, aw_pid_2013_reg.h:736-985, reset default 0xD303 (:987) */
#define SYSCTRL_HMUTE		BIT(8)	/* :842, 1 = muted */
#define SYSCTRL_I2SEN		BIT(6)	/* :878, reset 0 - the ACF normally sets it */
#define SYSCTRL_WSINV		BIT(5)	/* :896 */
#define SYSCTRL_BCKINV		BIT(4)	/* :914 */
#define SYSCTRL_IPLL		BIT(3)	/* :932, 0 = PLL ref from BCK */
#define SYSCTRL_AMPPD		BIT(1)	/* :950, 1 = amp stage powered down */
#define SYSCTRL_PWDN		BIT(0)	/* :968, 1 = chip powered down */

/* SYSCTRL2 0x05 VOL bits 9:0, aw_pid_2013_reg.h:1098-1112 (reset 0x6000 = VOL 0 = 0 dB = loudest!) */
#define SYSCTRL2_VOL_MASK	0x03ff
#define AW_VOL_STEP		(6 * 8)	/* :1103 AW_PID_2013_VOL_STEP_DB, 6 dB in 1/8 dB */
#define AW_MUTE_VOL		(90 * 8)/* :1102 AW_PID_2013_MUTE_VOL */

/* I2SCTRL1 0x06, aw_pid_2013_reg.h:1115-1336, reset 0x84E8 (:1336) */
#define I2SCTRL1_TXEN		BIT(14)			/* :1133 feedback data out */
#define I2SCTRL1_CHSEL_MASK	GENMASK(11, 10)		/* :1177 */
#define I2SCTRL1_CHSEL_LEFT	(1 << 10)
#define I2SCTRL1_CHSEL_RIGHT	(2 << 10)
#define I2SCTRL1_I2SMD_MASK	GENMASK(9, 8)		/* :1203 0 Philips, 1 MSB-justified */
#define I2SCTRL1_I2SFS_MASK	GENMASK(7, 6)		/* :1229 0 16b, 1 20b, 2 24b, 3 32b */
#define I2SCTRL1_I2SBCK_MASK	GENMASK(5, 4)		/* :1255 0 32fs, 1 48fs, 2 64fs */
#define I2SCTRL1_I2SSR_MASK	GENMASK(3, 0)		/* :1281 8 = 48 kHz */

#define GTA8_AW_MIN_ATTEN_DB	12	/* hard floor, see header */
#define AW_CHECK_MAX		10	/* aw_device.c:32 AW_DEV_SYSST_CHECK_MAX */
#define AW_START_RETRIES	5	/* aw882xx.h:18 */

static unsigned int atten_db = 30;
module_param(atten_db, uint, 0644);
MODULE_PARM_DESC(atten_db, "Speaker attenuation in dB, applied at next stream start (default 30, floor 12, max 90)");

static bool allow_start = true;
module_param(allow_start, bool, 0644);
MODULE_PARM_DESC(allow_start, "0 = never power the amps (stage B: I2S/DMA test with amps off)");

static bool stage_a;
module_param(stage_a, bool, 0444);
MODULE_PARM_DESC(stage_a, "Probe-time test: clear PWDN only (AMPPD+HMUTE stay set), log SYSST, power down again");

static bool swap_lr;
module_param(swap_lr, bool, 0644);
MODULE_PARM_DESC(swap_lr, "Swap the sound-channel -> CHSEL mapping (0 = left, 1 = right by default)");

static unsigned int start_delay_ms = 30;
module_param(start_delay_ms, uint, 0644);
MODULE_PARM_DESC(start_delay_ms, "Delay from unmute to the first power-up attempt (I2S clocks must run)");

static unsigned int monitor_ms = 500;
module_param(monitor_ms, uint, 0644);
MODULE_PARM_DESC(monitor_ms, "SYSST fault poll period while running (0 = off, not recommended)");

struct gta8_aw {
	struct device *dev;
	struct regmap *rm;
	struct mutex lock;		/* power state */
	struct delayed_work start_work;
	struct delayed_work mon_work;
	unsigned int chan;		/* DT sound-channel: 0 left, 1 right */
	unsigned int rate, width, slot;	/* from hw_params */
	unsigned int i2smd;		/* 0 Philips I2S, 1 left-justified */
	int tries;
	bool want;			/* stream wants sound */
	bool running;			/* amp stage up */
};

static const struct regmap_config gta8_aw_regmap = {
	.reg_bits = 8,
	.val_bits = 16,			/* big-endian on the wire, as mainline aw88261 */
	.max_register = AW_REG_MAX,
	.cache_type = REGCACHE_NONE,
};

static unsigned int gta8_aw_db8_to_reg(unsigned int db8)
{
	/* aw_init.c:406-410 aw_pid_2013_db_val_to_reg: [9:6] 6 dB steps, [5:0] 0.125 dB */
	if (db8 > AW_MUTE_VOL)
		db8 = AW_MUTE_VOL;
	return ((db8 / AW_VOL_STEP) << 6) + (db8 % AW_VOL_STEP);
}

static int gta8_aw_set_db8(struct gta8_aw *aw, unsigned int db8)
{
	return regmap_update_bits(aw->rm, AW_REG_SYSCTRL2, SYSCTRL2_VOL_MASK, gta8_aw_db8_to_reg(db8));
}

static unsigned int gta8_aw_target_db8(void)
{
	unsigned int db = clamp_t(unsigned int, atten_db, GTA8_AW_MIN_ATTEN_DB, 90);

	return db * 8;
}

static int gta8_aw_sysst(struct gta8_aw *aw, unsigned int *st)
{
	return regmap_read(aw->rm, AW_REG_SYSST, st);
}

/* Safe state: muted, amp stage down, chip down. Order as aw_device_stop. Called with lock held. */
static void gta8_aw_power_down(struct gta8_aw *aw, bool fade)
{
	unsigned int db8, v = 0;

	if (fade && aw->running) {
		/* aw_device.c:725-747 fade-out in vol_step steps; we go from the target down */
		for (db8 = gta8_aw_target_db8(); db8 < AW_MUTE_VOL; db8 += AW_VOL_STEP) {
			gta8_aw_set_db8(aw, db8);
			usleep_range(1000, 1100);
		}
	}
	gta8_aw_set_db8(aw, AW_MUTE_VOL);
	regmap_update_bits(aw->rm, AW_REG_SYSCTRL, SYSCTRL_HMUTE, SYSCTRL_HMUTE);
	usleep_range(1000, 1100);
	regmap_update_bits(aw->rm, AW_REG_SYSCTRL, SYSCTRL_AMPPD, SYSCTRL_AMPPD);
	regmap_update_bits(aw->rm, AW_REG_SYSCTRL, SYSCTRL_PWDN, SYSCTRL_PWDN);
	regmap_read(aw->rm, AW_REG_SYSINT, &v);	/* clear latched status */
	aw->running = false;
}

static int gta8_aw_i2s_config(struct gta8_aw *aw)
{
	unsigned int sr, fs, bck, chsel, right;

	switch (aw->rate) {	/* aw_pid_2013_reg.h:1281-1335 I2SSR */
	case 8000:  sr = 0; break;
	case 16000: sr = 3; break;
	case 32000: sr = 6; break;
	case 44100: sr = 7; break;
	case 48000: sr = 8; break;
	case 96000: sr = 9; break;
	default: return -EINVAL;
	}
	switch (aw->width) {	/* I2SFS */
	case 16: fs = 0; break;
	case 24: fs = 2; break;
	case 32: fs = 3; break;
	default: return -EINVAL;
	}
	switch (aw->slot * 2) {	/* I2SBCK = bit clocks per frame */
	case 32: bck = 0; break;
	case 48: bck = 1; break;
	case 64: bck = 2; break;
	default: return -EINVAL;
	}
	right = (aw->chan == 1) ^ swap_lr;
	chsel = right ? I2SCTRL1_CHSEL_RIGHT : I2SCTRL1_CHSEL_LEFT;

	/* TXEN off: no feedback data driven onto the shared data line (vendor: aw_dev_i2s_enable, aw_device.c:1379) */
	regmap_update_bits(aw->rm, AW_REG_I2SCTRL1,
			   I2SCTRL1_TXEN | I2SCTRL1_CHSEL_MASK | I2SCTRL1_I2SMD_MASK |
			   I2SCTRL1_I2SFS_MASK | I2SCTRL1_I2SBCK_MASK | I2SCTRL1_I2SSR_MASK,
			   chsel | (aw->i2smd << 8) | (fs << 6) | (bck << 4) | sr);
	/* I2S on, PLL from BCK, no inversion (SYSCTRL bits 6:3) */
	regmap_update_bits(aw->rm, AW_REG_SYSCTRL,
			   SYSCTRL_I2SEN | SYSCTRL_WSINV | SYSCTRL_BCKINV | SYSCTRL_IPLL, SYSCTRL_I2SEN);
	dev_info(aw->dev, "i2s %u Hz %u/%u bit %s, CHSEL %s\n", aw->rate, aw->width, aw->slot,
		 aw->i2smd ? "left-j" : "i2s", right ? "right" : "left");
	return 0;
}

/* aw_device_start minus profile, boost forcing, calibration and monitor. Lock held. */
static int gta8_aw_power_up(struct gta8_aw *aw)
{
	unsigned int st = 0, i, db8, target;
	int ret;

	ret = gta8_aw_i2s_config(aw);
	if (ret)
		return ret;
	gta8_aw_set_db8(aw, AW_MUTE_VOL);	/* aw_device.c:701 "keep min volume" */

	regmap_update_bits(aw->rm, AW_REG_SYSCTRL, SYSCTRL_PWDN, 0);
	usleep_range(2000, 2100);
	for (i = 0; i < AW_CHECK_MAX; i++) {	/* aw_dev_mode1_pll_check, aw_device.c:968-992 */
		gta8_aw_sysst(aw, &st);
		if ((st & SYSST_IIS_OK) == SYSST_IIS_OK)
			break;
		usleep_range(2000, 2100);
	}
	if ((st & SYSST_IIS_OK) != SYSST_IIS_OK) {
		dev_warn(aw->dev, "no I2S clock / PLL lock, SYSST 0x%04x - stays down\n", st);
		gta8_aw_power_down(aw, false);
		return -EAGAIN;
	}

	regmap_update_bits(aw->rm, AW_REG_SYSCTRL, SYSCTRL_AMPPD, 0);
	usleep_range(1000, 1050);
	for (i = 0; i < AW_CHECK_MAX; i++) {	/* aw_dev_sysst_check, aw_device.c:1041-1065 */
		gta8_aw_sysst(aw, &st);
		if ((st & SYSST_RUN_OK) == SYSST_RUN_OK && !(st & SYSST_FAULTS))
			break;
		usleep_range(2000, 2100);
	}
	if ((st & SYSST_RUN_OK) != SYSST_RUN_OK || (st & SYSST_FAULTS)) {
		dev_warn(aw->dev, "SYSST check failed 0x%04x - powering down\n", st);
		gta8_aw_power_down(aw, false);
		return -EAGAIN;
	}

	regmap_update_bits(aw->rm, AW_REG_SYSCTRL, SYSCTRL_HMUTE, 0);
	target = gta8_aw_target_db8();
	for (db8 = AW_MUTE_VOL; db8 > target; db8 -= min_t(unsigned int, AW_VOL_STEP, db8 - target)) {
		gta8_aw_set_db8(aw, db8);	/* aw_device.c:706-723 fade-in */
		usleep_range(1000, 1100);
	}
	gta8_aw_set_db8(aw, target);
	regmap_read(aw->rm, AW_REG_SYSINT, &i);	/* clear */
	aw->running = true;
	dev_info(aw->dev, "amp up: SYSST 0x%04x, -%u.%u dB\n", st, target / 8, (target % 8) * 125);
	return 0;
}

static void gta8_aw_start_work(struct work_struct *w)
{
	struct gta8_aw *aw = container_of(w, struct gta8_aw, start_work.work);
	int ret;

	mutex_lock(&aw->lock);
	if (!aw->want || aw->running) {
		mutex_unlock(&aw->lock);
		return;
	}
	if (!allow_start) {
		dev_info(aw->dev, "allow_start=0: amp kept powered down\n");
		mutex_unlock(&aw->lock);
		return;
	}
	ret = gta8_aw_power_up(aw);
	if (ret == -EAGAIN && ++aw->tries < AW_START_RETRIES)
		schedule_delayed_work(&aw->start_work, msecs_to_jiffies(20));
	else if (ret)
		dev_err(aw->dev, "start failed (%d) after %d tries\n", ret, aw->tries);
	else if (monitor_ms)
		schedule_delayed_work(&aw->mon_work, msecs_to_jiffies(monitor_ms));
	mutex_unlock(&aw->lock);
}

static void gta8_aw_mon_work(struct work_struct *w)
{
	struct gta8_aw *aw = container_of(w, struct gta8_aw, mon_work.work);
	unsigned int st = 0, irq = 0;

	mutex_lock(&aw->lock);
	if (!aw->running) {
		mutex_unlock(&aw->lock);
		return;
	}
	if (gta8_aw_sysst(aw, &st) || (st & SYSST_FAULTS) || (st & SYSST_IIS_OK) != SYSST_IIS_OK) {
		regmap_read(aw->rm, AW_REG_SYSINT, &irq);
		dev_err(aw->dev, "FAULT SYSST 0x%04x SYSINT 0x%04x (OC %d OT %d UV %d BSTOC %d NOCLK %d) - amp off\n",
			st, irq, !!(st & SYSST_OCDS), !!(st & SYSST_OTHS), !!(st & SYSST_UVLS),
			!!(st & SYSST_BSTOCS), !!(st & SYSST_NOCLKS));
		gta8_aw_power_down(aw, false);
		aw->want = false;	/* no restart until the next stream */
	} else if (monitor_ms) {
		schedule_delayed_work(&aw->mon_work, msecs_to_jiffies(monitor_ms));
	}
	mutex_unlock(&aw->lock);
}

static void gta8_aw_stop(struct gta8_aw *aw)
{
	mutex_lock(&aw->lock);
	aw->want = false;
	mutex_unlock(&aw->lock);
	cancel_delayed_work_sync(&aw->start_work);
	cancel_delayed_work_sync(&aw->mon_work);
	mutex_lock(&aw->lock);
	gta8_aw_power_down(aw, true);
	mutex_unlock(&aw->lock);
}

static int gta8_aw_hw_params(struct snd_pcm_substream *ss, struct snd_pcm_hw_params *p,
			     struct snd_soc_dai *dai)
{
	struct gta8_aw *aw = snd_soc_component_get_drvdata(dai->component);

	if (ss->stream != SNDRV_PCM_STREAM_PLAYBACK)
		return 0;
	mutex_lock(&aw->lock);
	aw->rate = params_rate(p);
	aw->width = params_width(p);
	aw->slot = params_physical_width(p);
	mutex_unlock(&aw->lock);
	return 0;
}

static int gta8_aw_set_fmt(struct snd_soc_dai *dai, unsigned int fmt)
{
	struct gta8_aw *aw = snd_soc_component_get_drvdata(dai->component);

	if ((fmt & SND_SOC_DAIFMT_CLOCK_PROVIDER_MASK) != SND_SOC_DAIFMT_BC_FC)
		return -EINVAL;		/* the amp is always I2S clock consumer */
	if ((fmt & SND_SOC_DAIFMT_INV_MASK) != SND_SOC_DAIFMT_NB_NF)
		return -EINVAL;
	switch (fmt & SND_SOC_DAIFMT_FORMAT_MASK) {
	case SND_SOC_DAIFMT_I2S:    aw->i2smd = 0; break;
	case SND_SOC_DAIFMT_LEFT_J: aw->i2smd = 1; break;
	default: return -EINVAL;
	}
	return 0;
}

static int gta8_aw_mute_stream(struct snd_soc_dai *dai, int mute, int stream)
{
	struct gta8_aw *aw = snd_soc_component_get_drvdata(dai->component);

	if (stream != SNDRV_PCM_STREAM_PLAYBACK)
		return 0;
	if (mute) {
		gta8_aw_stop(aw);
	} else {
		mutex_lock(&aw->lock);
		aw->want = true;
		aw->tries = 0;
		mutex_unlock(&aw->lock);
		schedule_delayed_work(&aw->start_work, msecs_to_jiffies(start_delay_ms));
	}
	return 0;
}

static void gta8_aw_dai_shutdown(struct snd_pcm_substream *ss, struct snd_soc_dai *dai)
{
	if (ss->stream == SNDRV_PCM_STREAM_PLAYBACK)
		gta8_aw_stop(snd_soc_component_get_drvdata(dai->component));
}

static const struct snd_soc_dai_ops gta8_aw_dai_ops = {
	.hw_params	= gta8_aw_hw_params,
	.set_fmt	= gta8_aw_set_fmt,
	.mute_stream	= gta8_aw_mute_stream,
	.shutdown	= gta8_aw_dai_shutdown,
	.no_capture_mute = 1,
};

static struct snd_soc_dai_driver gta8_aw_dai = {
	.name = "gta8-aw88266-aif",
	.playback = {
		.stream_name	= "Speaker Playback",
		.channels_min	= 1,
		.channels_max	= 2,
		.rates		= SNDRV_PCM_RATE_48000,
		.formats	= SNDRV_PCM_FMTBIT_S16_LE,
	},
	.ops = &gta8_aw_dai_ops,
};

static const struct snd_soc_dapm_widget gta8_aw_widgets[] = {
	SND_SOC_DAPM_AIF_IN("AIF_RX", "Speaker Playback", 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_OUTPUT("SPK"),
};

static const struct snd_soc_dapm_route gta8_aw_routes[] = {
	{ "SPK", NULL, "AIF_RX" },
};

static const struct snd_soc_component_driver gta8_aw_component = {
	.dapm_widgets		= gta8_aw_widgets,
	.num_dapm_widgets	= ARRAY_SIZE(gta8_aw_widgets),
	.dapm_routes		= gta8_aw_routes,
	.num_dapm_routes	= ARRAY_SIZE(gta8_aw_routes),
	.endianness		= 1,
};

static void gta8_aw_dump(struct gta8_aw *aw, const char *when)
{
	unsigned int r[7] = { 0 };

	regmap_read(aw->rm, AW_REG_SYSST, &r[0]);
	regmap_read(aw->rm, AW_REG_SYSCTRL, &r[1]);
	regmap_read(aw->rm, AW_REG_SYSCTRL2, &r[2]);
	regmap_read(aw->rm, AW_REG_I2SCTRL1, &r[3]);
	regmap_read(aw->rm, AW_REG_I2SCTRL2, &r[4]);
	regmap_read(aw->rm, AW_REG_BSTCTRL2, &r[5]);
	regmap_read(aw->rm, AW_REG_SYSINTM, &r[6]);
	dev_info(aw->dev, "%s: SYSST %04x SYSCTRL %04x SYSCTRL2 %04x I2SCTRL1 %04x I2SCTRL2 %04x BSTCTRL2 %04x SYSINTM %04x\n",
		 when, r[0], r[1], r[2], r[3], r[4], r[5], r[6]);
}

/* Stage A: chip core on (PWDN=0) with AMPPD=1 and HMUTE=1 - the output stage never switches. */
static void gta8_aw_stage_a(struct gta8_aw *aw)
{
	unsigned int st[3] = { 0 }, i;

	mutex_lock(&aw->lock);
	regmap_update_bits(aw->rm, AW_REG_SYSCTRL, SYSCTRL_HMUTE | SYSCTRL_AMPPD,
			   SYSCTRL_HMUTE | SYSCTRL_AMPPD);
	regmap_update_bits(aw->rm, AW_REG_SYSCTRL, SYSCTRL_PWDN, 0);
	for (i = 0; i < 3; i++) {
		usleep_range(5000, 5100);
		gta8_aw_sysst(aw, &st[i]);
	}
	regmap_update_bits(aw->rm, AW_REG_SYSCTRL, SYSCTRL_PWDN, SYSCTRL_PWDN);
	mutex_unlock(&aw->lock);
	dev_info(aw->dev, "stage A: SYSST %04x %04x %04x (PLLS %d CLKS %d NOCLKS %d UVLS %d OTHS %d) - powered down again\n",
		 st[0], st[1], st[2], !!(st[2] & SYSST_PLLS), !!(st[2] & SYSST_CLKS),
		 !!(st[2] & SYSST_NOCLKS), !!(st[2] & SYSST_UVLS), !!(st[2] & SYSST_OTHS));
}

static int gta8_aw_probe(struct i2c_client *i2c)
{
	struct device *dev = &i2c->dev;
	struct gta8_aw *aw;
	unsigned int id = 0;
	int ret;

	aw = devm_kzalloc(dev, sizeof(*aw), GFP_KERNEL);
	if (!aw)
		return -ENOMEM;
	aw->dev = dev;
	mutex_init(&aw->lock);
	INIT_DELAYED_WORK(&aw->start_work, gta8_aw_start_work);
	INIT_DELAYED_WORK(&aw->mon_work, gta8_aw_mon_work);
	aw->rate = 48000;
	aw->width = 16;
	aw->slot = 16;
	i2c_set_clientdata(i2c, aw);

	aw->rm = devm_regmap_init_i2c(i2c, &gta8_aw_regmap);
	if (IS_ERR(aw->rm))
		return PTR_ERR(aw->rm);

	ret = regmap_read(aw->rm, AW_REG_ID, &id);
	if (ret || id != AW_CHIP_ID) {
		dev_err(dev, "id read %d: 0x%04x (want 0x%04x)\n", ret, id, AW_CHIP_ID);
		return ret ? ret : -ENODEV;
	}

	/* Soft reset = known register defaults (PWDN/AMPPD/HMUTE set), as aw_dev_soft_reset (aw_device.c:1210) */
	regmap_write(aw->rm, AW_REG_ID, AW_SOFT_RESET_VAL);
	usleep_range(2000, 2100);
	mutex_lock(&aw->lock);
	gta8_aw_power_down(aw, false);
	mutex_unlock(&aw->lock);

	if (of_property_read_u32(dev->of_node, "sound-channel", &aw->chan) || aw->chan > 1)
		aw->chan = 0;
	dev_info(dev, "AW88266A id 0x%04x, sound-channel %u, atten %u dB (floor %d)\n",
		 id, aw->chan, atten_db, GTA8_AW_MIN_ATTEN_DB);
	gta8_aw_dump(aw, "probe");

	if (stage_a)
		gta8_aw_stage_a(aw);

	return devm_snd_soc_register_component(dev, &gta8_aw_component, &gta8_aw_dai, 1);
}

static void gta8_aw_remove(struct i2c_client *i2c)
{
	gta8_aw_stop(i2c_get_clientdata(i2c));
}

static void gta8_aw_shutdown(struct i2c_client *i2c)
{
	struct gta8_aw *aw = i2c_get_clientdata(i2c);

	if (aw)
		gta8_aw_stop(aw);
}

static const struct of_device_id gta8_aw_of_match[] = {
	{ .compatible = "samsung,gta8-aw88266" },
	{ }
};
MODULE_DEVICE_TABLE(of, gta8_aw_of_match);

static const struct i2c_device_id gta8_aw_i2c_id[] = {
	{ "gta8-aw88266" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, gta8_aw_i2c_id);

static struct i2c_driver gta8_aw_driver = {
	.driver = {
		.name = "gta8-aw88266",
		.of_match_table = gta8_aw_of_match,
	},
	.probe = gta8_aw_probe,
	.remove = gta8_aw_remove,
	.shutdown = gta8_aw_shutdown,
	.id_table = gta8_aw_i2c_id,
};
module_i2c_driver(gta8_aw_driver);

MODULE_DESCRIPTION("Minimal AW88266A (0x2013) speaker amp codec for the Galaxy Tab A8 (no ACF profile)");
MODULE_LICENSE("GPL");
