#!/bin/bash
# Mainline: teach sc27xx_fuel_gauge.c the SC2730 (Tab A8 PMIC). Only difference vs SC2731 (from Samsung's driver):
# MODULE_EN0 0x1808 / CLK_EN0 0x1810 instead of 0xc08/0xc18. Calibration field (0x1ff) is the same.
# Undo: cd ~/code/mainline && git checkout drivers/power/supply/sc27xx_fuel_gauge.c
set -e
cd ~/code/mainline
git checkout -q drivers/power/supply/sc27xx_fuel_gauge.c
python3 - <<'PY'
p='drivers/power/supply/sc27xx_fuel_gauge.c'; s=open(p).read()
def rep(a,b,n=1):
    global s
    assert s.count(a)>=1, a
    s=s.replace(a,b) if n==0 else s.replace(a,b,n)
rep('struct sc27xx_fgu_data {\n','struct sc27xx_fgu_data {\n\tu32 module_en, clk_en;\t/* gta8: per-PMIC enable registers */\n')
rep('data->regmap, SC27XX_MODULE_EN0','data->regmap, data->module_en',0)
rep('data->regmap, SC27XX_CLK_EN0','data->regmap, data->clk_en',0)
rep('\tdata->regmap = dev_get_regmap(dev->parent, NULL);\n','''\tdata->regmap = dev_get_regmap(dev->parent, NULL);
\tdata->module_en = SC27XX_MODULE_EN0;
\tdata->clk_en = SC27XX_CLK_EN0;
\tif (of_device_is_compatible(dev->of_node, "sprd,sc2730-fgu")) {
\t\tdata->module_en = 0x1808;
\t\tdata->clk_en = 0x1810;
\t}
''')
# Samsung stores the last capacity as integer % in bits 7:0 + tenths in bits 11:8 (mainline reads 11:0 as %)
rep('*cap = value & SC27XX_FGU_CAP_AREA_MASK;','*cap = value & GENMASK(7, 0);\t/* gta8: Samsung layout */')
# current_now: Samsung reads SC27XX_FGU_CURRENT (0x2c); mainline reads CURRENT_BUF (0xf0), which gives garbage on sc2730 (test 66: -1.09e9 uA)
rep('ret = regmap_read(data->regmap, data->base + SC27XX_FGU_CURRENT_BUF,\n\t\t\t  &cur);','ret = regmap_read(data->regmap, data->base + SC27XX_FGU_CURRENT,\t/* gta8: as Samsung */\n\t\t\t  &cur);')
rep('{ .compatible = "sprd,sc2731-fgu", },','{ .compatible = "sprd,sc2731-fgu", },\n\t{ .compatible = "sprd,sc2730-fgu", },')
# gta8 Dec 22: our charger was not in the fixed name list -> no battery status, and the capacity correction gave up every 30 s
rep('\t"sc2723_charger",\n','\t"sc2723_charger",\n\t"sgm4154x-charger",\t/* gta8 */\n')
# gta8 Dec 22: every start began from an old saved % (showed 73 at a resting 3.773 V = about 27). Now: once per start, compare
# with the battery voltage (3 readings, 40 s after power-on) and correct if more than 15 off; save the % when it changes; 0..100 only.
rep('struct sc27xx_fgu_data {\n','struct sc27xx_fgu_data {\n\tint gta8_n, gta8_sum, gta8_saved;\n\ttime64_t gta8_last;\n\tbool gta8_checked;\n')
rep('static int sc27xx_fgu_get_capacity(struct sc27xx_fgu_data *data, int *cap)\n','static void gta8_fgu_check(struct sc27xx_fgu_data *data, int *cap);\n\nstatic int sc27xx_fgu_get_capacity(struct sc27xx_fgu_data *data, int *cap)\n')
rep('\tsc27xx_fgu_capacity_calibration(data, *cap, false);\n\n\treturn 0;\n','\tsc27xx_fgu_capacity_calibration(data, *cap, false);\n\tgta8_fgu_check(data, cap);\n\n\treturn 0;\n')
rep('static irqreturn_t sc27xx_fgu_interrupt(int irq, void *dev_id)\n','''static void gta8_fgu_check(struct sc27xx_fgu_data *data, int *cap)
{
	int ocv, est, cur;

	if (!data->gta8_checked && ktime_get_boottime_seconds() >= max_t(time64_t, 40, data->gta8_last + 5) &&
	    !sc27xx_fgu_get_current(data, &cur) && abs(cur) < 700 &&	/* mA: fast charging lifts the voltage */
	    !sc27xx_fgu_get_vbat_ocv(data, &ocv)) {
		data->gta8_last = ktime_get_boottime_seconds();	/* readings at least 5 s apart */
		est = power_supply_ocv2cap_simple(data->cap_table, data->table_len, ocv);
		if (abs(est - *cap) <= 15) {
			data->gta8_checked = true;
		} else {
			data->gta8_sum += est;
			if (++data->gta8_n >= 3) {
				est = data->gta8_sum / data->gta8_n;
				dev_info(data->dev, "gta8: capacity %d does not fit %d uV, now %d\\n", *cap, ocv, est);
				sc27xx_fgu_adjust_cap(data, est);
				*cap = est;
				data->gta8_checked = true;
			}
		}
	}
	*cap = clamp(*cap, 0, 100);
	if (data->gta8_checked && *cap != data->gta8_saved && !sc27xx_fgu_save_last_cap(data, *cap))
		data->gta8_saved = *cap;
}

static irqreturn_t sc27xx_fgu_interrupt(int irq, void *dev_id)
''')
open(p,'w').write(s)
PY
grep -c "module_en\|clk_en" drivers/power/supply/sc27xx_fuel_gauge.c
echo FGU_ADDED
