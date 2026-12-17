#!/bin/bash
# kexec fix (for kernels we kexec INTO; harmless on a normal boot):
# sprd clock probe reads MM/GPU clock registers at registration. The bootloader leaves those power
# domains ON; a running kernel forces them OFF (end of sprd_clk_probe). After kexec they're still
# OFF -> reading 0x62100000 (mm-clk) raised an SError at 0.857 s (kexec test 1).
# Fix: before registering, power the domain on the way Unisoc's camsys driver does (clear
# FORCE_SHUTDOWN + AUTO_SHUTDOWN_EN, wait, set the bus enable bit). mm-clk has no syscons of its
# own, so it borrows mm-gate's (same MM domain). The existing code still forces it off afterwards.
# Undo: cd ~/code/kernel-gta8 && git checkout drivers/clk/sprd/sharkl5pro-clk.c
set -e
cd ~/code/kernel-gta8
F=drivers/clk/sprd/sharkl5pro-clk.c
grep -q GTA8_KEXEC_PD $F && { echo already patched; git diff --stat; exit 0; }
python3 - "$F" <<'PY'
import sys
p = sys.argv[1]; s = open(p).read()
s = s.replace('#include <linux/clk-provider.h>\n',
              '#include <linux/clk-provider.h>\n#include <linux/delay.h>\n#include <linux/mfd/syscon.h>\n#include <linux/regmap.h>\n', 1)
helper = r'''
/* GTA8_KEXEC_PD: see scripts\mainline\fix-clk-kexec-pd.sh (gta8-port) */
struct gta8_pd_state {
	struct regmap *rm;
	u32 reg, autobit, orig;
};

static void gta8_pd_power_on(struct device *dev, struct device_node *pn,
			     struct gta8_pd_state *st)
{
	struct regmap *rm;
	u32 args[2], val = 0;

	st->rm = NULL;
	if (!pn)
		return;
	rm = syscon_regmap_lookup_by_name(pn, "power");
	if (!IS_ERR_OR_NULL(rm) &&
	    syscon_get_args_by_name(pn, "power", 2, args) == 2) {
		st->autobit = (args[1] == 0x2000000) ? 0x1000000 : 0;
		regmap_read(rm, args[0], &val);
		st->rm = rm;
		st->reg = args[0];
		st->orig = val;
		if (val & (args[1] | st->autobit)) {
			regmap_update_bits(rm, args[0], args[1] | st->autobit, 0);
			dev_info(dev, "gta8-kexec: %s power reg 0x%x was 0x%x, powering on before clock registration\n",
				 pn->name, args[0], val);
			msleep(10);
		}
	}
	rm = syscon_regmap_lookup_by_name(pn, "enable");
	if (!IS_ERR_OR_NULL(rm) &&
	    syscon_get_args_by_name(pn, "enable", 2, args) == 2)
		regmap_update_bits(rm, args[0], args[1], args[1]);
}

static int sharkl5pro_clk_probe(struct platform_device *pdev)
{'''
old_head = '\nstatic int sharkl5pro_clk_probe(struct platform_device *pdev)\n{'
assert s.count(old_head) == 1
s = s.replace(old_head, helper, 1)
old_tail = '''	desc = match->data;
	ret = sprd_clk_regmap_init(pdev, desc);
	if (ret)
		return ret;

	return sprd_clk_probe(&pdev->dev, desc->hw_clks);
}'''
new_tail = '''	desc = match->data;

	{
		struct device_node *pn = pdev->dev.of_node;
		struct gta8_pd_state st;
		bool put = false;

		if (of_device_is_compatible(pn, "sprd,sharkl5pro-mm-clk")) {
			pn = of_find_compatible_node(NULL, NULL,
					"sprd,sharkl5pro-mm-gate-clk");
			put = true;
		}
		gta8_pd_power_on(&pdev->dev, pn, &st);

		ret = sprd_clk_regmap_init(pdev, desc);
		if (!ret)
			ret = sprd_clk_probe(&pdev->dev, desc->hw_clks);

		if (st.rm && st.autobit)
			regmap_update_bits(st.rm, st.reg, st.autobit,
					   st.orig & st.autobit);
		if (put)
			of_node_put(pn);
		return ret;
	}
}'''
assert s.count(old_tail) == 1
s = s.replace(old_tail, new_tail, 1)
open(p, 'w').write(s)
PY
git diff --stat
