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
open(p,'w').write(s)
PY
grep -c "module_en\|clk_en" drivers/power/supply/sc27xx_fuel_gauge.c
echo FGU_ADDED
