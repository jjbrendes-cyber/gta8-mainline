#!/bin/bash
# Mainline tree: drivers/misc/gta8-power.c - turns PMIC (sc2730) supplies back on that the old kernel switched off
# at shutdown before the kexec jump. Now: vddemmccore 3.0 V (eMMC core). Direct ADI writes, like gta8_musb.c.
# Undo: cd ~/code/mainline && rm drivers/misc/gta8-power.c && git checkout drivers/misc/Makefile  (then re-run ml-add-seclog/failsafe)
set -e
cd ~/code/mainline
cat > drivers/misc/gta8-power.c <<'C'
// SPDX-License-Identifier: GPL-2.0
/* Galaxy Tab A8 (UMS512 + SC2730): power the eMMC back up after a kexec jump (the old kernel's mmc
 * shutdown cut vddemmccore). Registers from Samsung's sc2730-regulator.c. */
#include <linux/delay.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/printk.h>

#define ADI_BASE		0x32100000
#define ADI_ARM_FIFO_STS	0x30
#define ADI_FIFO_FULL		BIT(11)
#define ADI_FIFO_EMPTY		BIT(10)
#define ADI_SLAVE_OFFSET	0x20000
#define ADI_RD_CMD		0x28
#define ADI_RD_DATA		0x2c
#define SC2730_PWR_WR_PROT	0x1bd0
#define SC2730_UNLOCK		0x6e7f
#define SC2730_EMMCCORE_PD	0x19a0
#define SC2730_EMMCCORE_VOL	0x19a4
#define EMMCCORE_3V0		180	/* (3000000 - 1200000) / 10000 */

static void __iomem *adi;

static void adi_wr(u32 reg, u32 val)
{
	int t = 1000;

	while (!(readl(adi + ADI_ARM_FIFO_STS) & ADI_FIFO_EMPTY) && --t)
		cpu_relax();
	t = 1000;
	while ((readl(adi + ADI_ARM_FIFO_STS) & ADI_FIFO_FULL) && --t)
		cpu_relax();
	writel(val, adi + ADI_SLAVE_OFFSET + reg);
}

static u32 adi_rd(u32 reg)
{
	int t = 2000;
	u32 v;

	writel(reg, adi + ADI_RD_CMD);
	do {
		v = readl(adi + ADI_RD_DATA);
	} while ((v & BIT(31)) && --t);
	return v & 0xffff;
}

static int __init gta8_power_init(void)
{
	u32 pd0, vol0;

	adi = ioremap(ADI_BASE, 0x40000);
	if (!adi)
		return -ENOMEM;
	pd0 = adi_rd(SC2730_EMMCCORE_PD);
	vol0 = adi_rd(SC2730_EMMCCORE_VOL);
	adi_wr(SC2730_PWR_WR_PROT, SC2730_UNLOCK);
	adi_wr(SC2730_EMMCCORE_VOL, EMMCCORE_3V0);
	adi_wr(SC2730_EMMCCORE_PD, pd0 & ~1u);
	mdelay(20);
	pr_info("gta8-power: vddemmccore pd 0x%x vol 0x%x -> pd 0x%x vol 0x%x\n", pd0, vol0,
		adi_rd(SC2730_EMMCCORE_PD), adi_rd(SC2730_EMMCCORE_VOL));

	/* The old kernel can be mid-ADC/efuse access at the kexec jump, leaving hwspinlock 4 (ADC) or 12 (efuse)
	 * taken forever (test 49: 4388 "lock failed, id 1"). Release them: splk-eb on (aon 0x327d0004 bit10), then
	 * write NOTTAKEN to the token. Only these two; other locks may belong to live co-processors. */
	{
		void __iomem *aon = ioremap(0x327d0000, 0x2000), *hl = ioremap(0x327f0000, 0x1000);
		static const int ids[] = { 4, 12 };
		int i;

		if (aon && hl) {
			writel(BIT(10), aon + 0x1000 + 0x4);
			for (i = 0; i < ARRAY_SIZE(ids); i++) {
				pr_info("gta8-power: hwspinlock %d owner 0x%x -> released\n", ids[i],
					readl(hl + 0x80 + 4 * ids[i]));
				writel(0x55aa10c5, hl + 0x800 + 4 * ids[i]);
			}
		}
		if (aon)
			iounmap(aon);
		if (hl)
			iounmap(hl);
	}
	return 0;
}
arch_initcall(gta8_power_init);
C
grep -q gta8-power drivers/misc/Makefile || echo 'obj-y += gta8-power.o' >> drivers/misc/Makefile
echo POWER_ADDED
