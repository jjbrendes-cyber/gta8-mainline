#!/bin/bash
# v2 of fix-clk-kexec-pd.sh: after clearing FORCE/AUTO shutdown, WAIT for the PMU to report the
# domain on (PWR_STATUS3_DBG 0x10c: MM state 0xff0000, GPU state 0xff00; 0 = on). If it never
# comes on, skip registering those clocks (-ENODEV) instead of reading dead registers (SError).
# kexec test 2 showed: MM power reg 0x24 was 0x2010201 (forced off) and 10 ms without polling wasn't enough.
# Undo: cd ~/code/kernel-gta8 && git checkout drivers/clk/sprd/sharkl5pro-clk.c
set -e
cd ~/code/kernel-gta8
F=drivers/clk/sprd/sharkl5pro-clk.c
grep -q GTA8_KEXEC_PD_V2 $F && { echo already v2; exit 0; }
grep -q GTA8_KEXEC_PD $F || { echo "apply v1 first"; exit 1; }
python3 - "$F" <<'PY'
import sys
p=sys.argv[1]; s=open(p).read()
old='''static void gta8_pd_power_on(struct device *dev, struct device_node *pn,
			     struct gta8_pd_state *st)
{'''
new='''/* GTA8_KEXEC_PD_V2: PMU PWR_STATUS3_DBG holds MM (0xff0000) and GPU (0xff00) state, 0 = on */
static int gta8_pd_wait_on(struct device *dev, struct regmap *pmu, u32 pd_reg)
{
	u32 mask = pd_reg == 0x24 ? 0xff0000 : pd_reg == 0x30 ? 0xff00 : 0;
	u32 v = 0;
	int i;

	if (!mask)
		return 0;
	for (i = 0; i < 100; i++) {
		regmap_read(pmu, 0x10c, &v);
		if (!(v & mask)) {
			dev_info(dev, "gta8-kexec: domain on after %d ms (status 0x%x)\\n", i, v);
			return 0;
		}
		usleep_range(1000, 1200);
	}
	dev_err(dev, "gta8-kexec: domain did NOT power on in 100 ms (status 0x%x)\\n", v);
	return -ETIMEDOUT;
}

static int gta8_pd_power_on(struct device *dev, struct device_node *pn,
			     struct gta8_pd_state *st)
{'''
assert s.count(old)==1; s=s.replace(old,new,1)
old2='''			dev_info(dev, "gta8-kexec: %s power reg 0x%x was 0x%x, powering on before clock registration\\n",
				 pn->name, args[0], val);
			msleep(10);
		}
	}'''
new2='''			dev_info(dev, "gta8-kexec: %s power reg 0x%x was 0x%x, powering on before clock registration\\n",
				 pn->name, args[0], val);
		}
		if (gta8_pd_wait_on(dev, rm, args[0]))
			return -ETIMEDOUT;
	}'''
assert s.count(old2)==1; s=s.replace(old2,new2,1)
old3='''		regmap_update_bits(rm, args[0], args[1], args[1]);
}'''
new3='''		regmap_update_bits(rm, args[0], args[1], args[1]);
	return 0;
}'''
assert s.count(old3)==1; s=s.replace(old3,new3,1)
old4='''		gta8_pd_power_on(&pdev->dev, pn, &st);

		ret = sprd_clk_regmap_init(pdev, desc);'''
new4='''		ret = gta8_pd_power_on(&pdev->dev, pn, &st);
		if (ret) {
			dev_err(&pdev->dev, "gta8-kexec: skipping these clocks, domain is off\\n");
			if (put)
				of_node_put(pn);
			return -ENODEV;
		}

		ret = sprd_clk_regmap_init(pdev, desc);'''
assert s.count(old4)==1; s=s.replace(old4,new4,1)
open(p,'w').write(s)
PY
git diff --stat drivers/clk/sprd/sharkl5pro-clk.c

# (v2 follow-up) the early "if (!pn) return;" must return 0 now:
sed -i "/^static int gta8_pd_power_on/,/^}/ s/^\t\treturn;$/\t\treturn 0;/" $F
