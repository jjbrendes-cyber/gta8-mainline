#!/bin/bash
# kexec fix 2 (needs fix-clk-kexec-pd v1-v3): kexec test 5 crashed in GSP/DPU probe: they read display
# registers relying on the bootloader having left the display bus gates on (it draws the logo). The old
# kernel turned them off when the screen went dark at shutdown. In a kexec boot (detected: MM domain
# still forced off - the bootloader always leaves it on), enable dispc-eb + dsi-eb right after the
# apahb-gate clocks register = the bootloader's state. Normal boots: untouched.
# Undo: cd ~/code/kernel-gta8 && git checkout drivers/clk/sprd/sharkl5pro-clk.c
set -e
cd ~/code/kernel-gta8
F=drivers/clk/sprd/sharkl5pro-clk.c
grep -q GTA8_KEXEC_DISP $F && { echo already applied; exit 0; }
grep -q GTA8_KEXEC_PD_V3 $F || { echo "apply pd v1-v3 first"; exit 1; }
python3 - "$F" <<'PY'
import sys
p=sys.argv[1]; s=open(p).read()
s=s.replace('#include <linux/clk-provider.h>\n','#include <linux/clk-provider.h>\n#include <linux/clk.h>\n',1)
anchor='static int sharkl5pro_clk_probe(struct platform_device *pdev)\n{'
assert s.count(anchor)==1
helper='''/* GTA8_KEXEC_DISP: kexec boot = MM domain still forced off (bootloader always leaves it on) */
static bool gta8_kexec_boot(void)
{
	static int cached = -1;
	struct device_node *np;
	struct regmap *rm;
	u32 args[2], val = 0;

	if (cached >= 0)
		return cached;
	cached = 0;
	np = of_find_compatible_node(NULL, NULL, "sprd,sharkl5pro-mm-gate-clk");
	if (!np)
		return false;
	rm = syscon_regmap_lookup_by_name(np, "power");
	if (!IS_ERR_OR_NULL(rm) &&
	    syscon_get_args_by_name(np, "power", 2, args) == 2 &&
	    !regmap_read(rm, args[0], &val))
		cached = !!(val & args[1]);
	of_node_put(np);
	if (cached)
		pr_info("gta8-kexec: kexec boot detected (MM power reg 0x%x)\\n", val);
	return cached;
}

static void gta8_kexec_restore_disp_gates(void)
{
	static const char * const names[] = { "dispc-eb", "dsi-eb" };
	int i;

	for (i = 0; i < ARRAY_SIZE(names); i++) {
		struct clk *c = __clk_lookup(names[i]);

		if (c && !clk_prepare_enable(c))
			pr_info("gta8-kexec: enabled %s (bootloader state)\\n", names[i]);
		else
			pr_err("gta8-kexec: could not enable %s\\n", names[i]);
	}
}

'''
s=s.replace(anchor, helper+anchor,1)
old='''		ret = sprd_clk_regmap_init(pdev, desc);
		if (!ret)
			ret = sprd_clk_probe(&pdev->dev, desc->hw_clks);
'''
new='''		ret = sprd_clk_regmap_init(pdev, desc);
		if (!ret)
			ret = sprd_clk_probe(&pdev->dev, desc->hw_clks);
		if (!ret && of_device_is_compatible(pdev->dev.of_node,
				"sprd,sharkl5pro-apahb-gate") && gta8_kexec_boot())
			gta8_kexec_restore_disp_gates();
'''
assert s.count(old)==1; s=s.replace(old,new,1)
open(p,'w').write(s)
PY
git diff --stat drivers/clk/sprd/sharkl5pro-clk.c
