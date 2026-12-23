#!/bin/bash
# Mainline: SGM41542 charger (drivers/power/supply/sgm41542_charger.c) made READ-ONLY by default for the Tab A8.
# Why: the stock driver's probe (hw_init) rewrites charge current/voltage, input limits, OVP (-> 14 V) and
# disables JEITA. We keep whatever the bootloader/Android left in the chip (see charger/NOTES.md).
# Bootarg sgm41542_charger.gta8_rw=1 restores the stock behaviour (all writes).
# Bootarg sgm41542_charger.gta8_otg=1 allows ONLY the OTG boost writes (step 6 below; USB host).
# Undo: cd ~/code/mainline && git checkout drivers/power/supply/sgm41542_charger.c
set -e
cd ~/code/mainline
git checkout -q drivers/power/supply/sgm41542_charger.c
python3 - <<'PY'
p='drivers/power/supply/sgm41542_charger.c'; s=open(p).read()
def rep(a,b):
    global s
    assert s.count(a)==1, a
    s=s.replace(a,b)
# 1. module parameter
rep('struct sgm4154x_init_data {\n','''/* gta8: read-only by default - keep the charger setup the bootloader/Android left */
static bool gta8_rw;
module_param(gta8_rw, bool, 0444);
MODULE_PARM_DESC(gta8_rw, "gta8: allow register writes (probe init, sysfs, vbus irq, suspend); default off");

struct sgm4154x_init_data {
''')
# 2. probe init: read back instead of writing
rep('static int sgm4154x_hw_init(struct power_supply *psy)\n{\n','''static int sgm4154x_gta8_readback(struct sgm4154x_device *sgm)
{
	unsigned int r[SGM4154X_CHRG_CTRL_F + 1];
	unsigned int i, os;
	int ret;

	for (i = 0; i <= SGM4154X_CHRG_CTRL_F; i++) {
		ret = regmap_read(sgm->regmap, i, &r[i]);
		if (ret)
			return ret;
	}
	dev_info(sgm->dev, "gta8 read-only: regs 00-07 %02x %02x %02x %02x %02x %02x %02x %02x\\n",
		 r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7]);
	dev_info(sgm->dev, "gta8 read-only: regs 08-0f %02x %02x %02x %02x %02x %02x %02x %02x\\n",
		 r[8], r[9], r[10], r[11], r[12], r[13], r[14], r[15]);
	sgm->init_data.ilim = sgm4154x_get_input_curr_lim(sgm);
	sgm->init_data.max_ichg = sgm4154x_get_ichrg_curr(sgm);
	sgm->init_data.max_vreg = sgm4154x_get_chrg_volt(sgm);
	sgm->init_data.iterm = FIELD_GET(SGM4154X_TERMCHRG_CUR_MASK, r[3]) *
		SGM4154X_TERMCHRG_CURRENT_STEP_UA + SGM4154X_TERMCHRG_I_MIN_UA;
	sgm->init_data.iprechg = FIELD_GET(SGM4154X_PRECHRG_CUR_MASK, r[3]) *
		SGM4154X_PRECHRG_CURRENT_STEP_UA + SGM4154X_PRECHRG_I_MIN_UA;
	os = r[SGM4154X_CHRG_CTRL_F] & SGM4154X_VINDPM_OS_MASK;
	sgm->init_data.vlim = (os == VINDPM_OS_3900MV ? 3900000 : os == VINDPM_OS_5900MV ? 5900000 :
			       os == VINDPM_OS_7500MV ? 7500000 : 10500000) +
		(r[SGM4154X_CHRG_CTRL_6] & SGM4154X_VINDPM_V_MASK) * SGM4154X_VINDPM_STEP_UV;
	dev_info(sgm->dev, "gta8 read-only: vreg %d uV ichg %d uA iindpm %d uA vindpm %d uV iterm %d uA (nothing written)\\n",
		 sgm->init_data.max_vreg, sgm->init_data.max_ichg, sgm->init_data.ilim,
		 sgm->init_data.vlim, sgm->init_data.iterm);
	return 0;
}

static int sgm4154x_hw_init(struct power_supply *psy)
{
''')
rep('\tu32 val;\n\n\t/*\n\t * If unable to read devicetree info','''\tu32 val;

	if (!gta8_rw)
		return sgm4154x_gta8_readback(sgm);

	/*
	 * If unable to read devicetree info''')
# 3. sysfs writes refused
rep('\tint ret = -EINVAL;\n\n\tguard(mutex)(&sgm->lock);\n','\tint ret = -EINVAL;\n\n\tif (!gta8_rw)\n\t\treturn -EPERM;\n\n\tguard(mutex)(&sgm->lock);\n')
# 4. vbus-good irq: no input-limit write
rep('\tif (state.vbus_gd && !oldstate.vbus_gd) {','\tif (gta8_rw && state.vbus_gd && !oldstate.vbus_gd) {')
# 5. suspend/resume: no watchdog writes
rep('\tbool watchdog = sgm->watchdog_enable;\n\tint ret;\n\n','\tbool watchdog = sgm->watchdog_enable;\n\tint ret;\n\n\tif (!gta8_rw)\n\t\treturn 0;\n')
rep('\tint ret;\n\n\tif (sgm->watchdog_enable) {\n\t\tret = sgm4154x_set_watchdog_timer(sgm, SGM4154X_WDT_TIMER_40S);','\tint ret;\n\n\tif (!gta8_rw)\n\t\treturn 0;\n\n\tif (sgm->watchdog_enable) {\n\t\tret = sgm4154x_set_watchdog_timer(sgm, SGM4154X_WDT_TIMER_40S);')
# 6. OTG boost (USB host), only with bootarg sgm41542_charger.gta8_otg=1 (charger/USB-HOST-STATUS.md).
#    In read-only mode the regulator ops write NOTHING unless gta8_otg=1; then exactly two writes are allowed:
#      REG05 bits 5:4 WATCHDOG = 01 (40 s, the chip default) if it was 00 (off), and REG01 bit 6 WD_RST to feed it
#        Dec 18 evening (test 105 boot loop): we used to turn the chip watchdog OFF here. A test that ends by
#        sysrq b / AP failsafe / PMIC watchdog skips the reboot notifier, so OTG_CONFIG stayed 1 forever and the
#        bootloader + normal kernel kept booting into our own 5 V on the port. Now the chip timer stays ON and we
#        feed it every second while boosting: however mainline ends, the chip resets OTG_CONFIG to 0 within 40 s.
#      REG01 bit 5 OTG_CONFIG = 1 on enable / 0 on disable and at reboot
#        (vendor sgm4154x_charger.c:1982-1983 sgm4154x_charger_enable_otg, :2019-2020 disable_otg)
#    Enable is refused (-EBUSY) while REG0A bit 7 VBUS_GD says an external 5 V source (PC/charger) is plugged in.
rep('#include <linux/property.h>\n','#include <linux/property.h>\n#include <linux/reboot.h>\n')
rep('static bool gta8_rw;\nmodule_param(gta8_rw, bool, 0444);\n','''static bool gta8_rw;
module_param(gta8_rw, bool, 0444);
static bool gta8_otg;
module_param(gta8_otg, bool, 0444);
MODULE_PARM_DESC(gta8_otg, "gta8: allow ONLY the OTG boost writes (REG05 WDT off, REG01 OTG_CONFIG); default off");
''')
rep('static const u32 sgm4154x_chg_otg_cur_ua[] = {\n','''/* gta8: gated OTG boost (see ml-add-charger.sh step 6) */
static struct sgm4154x_device *gta8_sgm;
static bool gta8_otg_on;
static bool gta8_otg_stopped;	/* restart/power off has begun: no new boost */
static bool gta8_wdt_was_off;	/* we switched the chip watchdog on for the boost */

/* Boost off. Feeding ends even if the write fails: the chip then drops the boost itself within 40 s. The chip
 * watchdog goes back to how we found it only once the boost is really off (else the charge settings reset). */
static int gta8_otg_off(struct sgm4154x_device *sgm)
{
	int ret = regmap_update_bits(sgm->regmap, SGM4154X_CHRG_CTRL_1, SGM4154X_OTG_EN, 0);

	gta8_otg_on = false;
	/* on a restart the chip watchdog stays on: it is the 40 s safety net if this write did not take (test 105) */
	if (!ret && gta8_wdt_was_off && !gta8_otg_stopped &&
	    !regmap_update_bits(sgm->regmap, SGM4154X_CHRG_CTRL_5, SGM4154X_WDT_TIMER_MASK, 0))
		gta8_wdt_was_off = false;
	return ret;
}

static void gta8_otg_check_fn(struct work_struct *w)
{
	unsigned int r[0x0b];
	int i;

	if (!gta8_sgm)
		return;
	for (i = 0; i < 0x0b; i++)
		if (regmap_read(gta8_sgm->regmap, i, &r[i]))
			return;
	static unsigned int calls;

	if (calls++ % 60 == 0)
	dev_info(gta8_sgm->dev, "gta8 otg check: REG01 %02x REG05 %02x REG08 %02x (VBUS_STAT %lu, 7 = OTG) REG09 %02x (boost fault %u) REG0A %02x -> %s\\n",
		 r[1], r[5], r[8], FIELD_GET(SGM4154X_VBUS_STAT_MASK, r[8]), r[9], (r[9] >> 6) & 1, r[0x0a],
		 (r[8] & SGM4154X_VBUS_STAT_MASK) == SGM4154X_OTG_MODE ? "BOOST RUNNING" : "boost NOT running");
	/* Dec 18 guard: tests 93/95 (PC power pushed into the hub while boosting) left the chip in a state the
	 * normal kernel boot-looped on. While the boost is on, check every second: if the chip left OTG mode or
	 * reports a boost fault (overload / VBUS OVP, REG09 bit 6), switch OTG_CONFIG off at once. */
	if (gta8_otg_on) {
		if ((r[8] & SGM4154X_VBUS_STAT_MASK) != SGM4154X_OTG_MODE || (r[9] & 0x40)) {
			gta8_otg_off(gta8_sgm);
			dev_warn(gta8_sgm->dev, "gta8 GUARD: boost switched OFF (REG08 %02x REG09 %02x) - outside power or fault\\n",
				 r[8], r[9]);
			return;
		}
		regmap_update_bits(gta8_sgm->regmap, SGM4154X_CHRG_CTRL_1, SGM4154X_WDT_RST, SGM4154X_WDT_RST);
		schedule_delayed_work(to_delayed_work(w), HZ);
	}
}
static DECLARE_DELAYED_WORK(gta8_otg_check, gta8_otg_check_fn);

static int sgm4154x_gta8_otg_enable(struct regulator_dev *rdev)
{
	struct sgm4154x_device *sgm = rdev_get_drvdata(rdev);
	unsigned int r01, r05, r0a;
	int ret;

	if (gta8_rw)
		return regulator_enable_regmap(rdev);
	if (!gta8_otg) {
		dev_warn(sgm->dev, "gta8: OTG boost refused (read-only; bootarg sgm41542_charger.gta8_otg=1 allows it)\\n");
		return -EPERM;
	}
	if (gta8_otg_stopped)
		return -ESHUTDOWN;
	ret = regmap_read(sgm->regmap, SGM4154X_CHRG_CTRL_A, &r0a);
	ret = ret ?: regmap_read(sgm->regmap, SGM4154X_CHRG_CTRL_5, &r05);
	ret = ret ?: regmap_read(sgm->regmap, SGM4154X_CHRG_CTRL_1, &r01);
	if (ret)
		return ret;
	if (r0a & SGM4154X_VBUS_GOOD)
		return -EBUSY;	/* external 5 V present: never boost against it */
	gta8_sgm = sgm;
	if (!(r05 & SGM4154X_WDT_TIMER_MASK)) {
		ret = regmap_update_bits(sgm->regmap, SGM4154X_CHRG_CTRL_5, SGM4154X_WDT_TIMER_MASK, 0x10);
		if (ret)
			return ret;
		gta8_wdt_was_off = true;
	}
	ret = regmap_update_bits(sgm->regmap, SGM4154X_CHRG_CTRL_1, SGM4154X_WDT_RST | SGM4154X_OTG_EN,
				 SGM4154X_WDT_RST | SGM4154X_OTG_EN);
	if (ret) {
		gta8_otg_off(sgm);
		return ret;
	}
	gta8_otg_on = true;
	if (gta8_otg_stopped) {		/* a restart began while we were switching on */
		gta8_otg_off(sgm);
		return -ESHUTDOWN;
	}
	dev_info(sgm->dev, "gta8: OTG boost ON: REG05 %02x%s, REG01 %02x -> OTG_CONFIG=1, chip watchdog fed every 1 s\\n",
		 r05, (r05 & SGM4154X_WDT_TIMER_MASK) ? " (chip watchdog on)" : " -> chip watchdog 40 s", r01);
	schedule_delayed_work(&gta8_otg_check, msecs_to_jiffies(600));
	return 0;
}

static int sgm4154x_gta8_otg_disable(struct regulator_dev *rdev)
{
	struct sgm4154x_device *sgm = rdev_get_drvdata(rdev);
	int ret;

	if (gta8_rw)
		return regulator_disable_regmap(rdev);
	if (!gta8_otg)
		return -EPERM;
	gta8_otg_on = false;
	cancel_delayed_work_sync(&gta8_otg_check);
	ret = gta8_otg_off(sgm);
	dev_info(sgm->dev, "gta8: OTG boost OFF (%d)\\n", ret);
	return ret;
}

static int sgm4154x_gta8_set_voltage_sel(struct regulator_dev *rdev, unsigned int sel)
{
	return gta8_rw ? regulator_set_voltage_sel_regmap(rdev, sel) : -EPERM;
}

static int sgm4154x_gta8_set_current_limit(struct regulator_dev *rdev, int min_ua, int max_ua)
{
	return gta8_rw ? regulator_set_current_limit_regmap(rdev, min_ua, max_ua) : -EPERM;
}

/* boost off before a restart, so the bootloader/normal kernel never start with our 5 V on the port */
static int gta8_otg_reboot(struct notifier_block *nb, unsigned long action, void *data)
{
	gta8_otg_stopped = true;
	if (gta8_otg_on && gta8_sgm) {
		gta8_otg_off(gta8_sgm);
		pr_info("gta8: OTG boost off for restart\\n");
	}
	return NOTIFY_DONE;
}
static struct notifier_block gta8_otg_nb = { .notifier_call = gta8_otg_reboot };

/* echo 1 > /sys/module/sgm41542_charger/parameters/gta8_otg_stop : boost off now (mlinit does this before restarting) */
static int gta8_otg_stop_set(const char *val, const struct kernel_param *kp)
{
	gta8_otg_stopped = true;
	if (gta8_otg_on && gta8_sgm) {
		gta8_otg_on = false;
		cancel_delayed_work_sync(&gta8_otg_check);
		gta8_otg_off(gta8_sgm);
		pr_info("gta8: OTG boost off (stop request before restart)\\n");
	} else {
		pr_info("gta8: stop request: boost already off\\n");
	}
	return 0;
}
static const struct kernel_param_ops gta8_otg_stop_ops = { .set = gta8_otg_stop_set };
module_param_cb(gta8_otg_stop, &gta8_otg_stop_ops, NULL, 0200);

static const u32 sgm4154x_chg_otg_cur_ua[] = {
''')
rep('''	.enable = regulator_enable_regmap,
	.disable = regulator_disable_regmap,
	.is_enabled = regulator_is_enabled_regmap,
	.set_voltage_sel = regulator_set_voltage_sel_regmap,
	.get_voltage_sel = regulator_get_voltage_sel_regmap,
	.set_current_limit = regulator_set_current_limit_regmap,
''','''	.enable = sgm4154x_gta8_otg_enable,
	.disable = sgm4154x_gta8_otg_disable,
	.is_enabled = regulator_is_enabled_regmap,
	.set_voltage_sel = sgm4154x_gta8_set_voltage_sel,
	.get_voltage_sel = regulator_get_voltage_sel_regmap,
	.set_current_limit = sgm4154x_gta8_set_current_limit,
''')
rep('''						&config);

	return PTR_ERR_OR_ZERO(sgm->otg_rdev);''','''						&config);
	if (!IS_ERR(sgm->otg_rdev) && gta8_otg && !gta8_rw)
		devm_register_reboot_notifier(sgm->dev, &gta8_otg_nb);

	return PTR_ERR_OR_ZERO(sgm->otg_rdev);''')
open(p,'w').write(s)
PY
grep -c gta8_rw drivers/power/supply/sgm41542_charger.c
echo CHARGER_ADDED
