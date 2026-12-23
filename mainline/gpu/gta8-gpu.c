// SPDX-License-Identifier: GPL-2.0
/*
 * Galaxy Tab A8 (SM-X200, UMS512 "sharkl5Pro") Mali-G52 bring-up shim.
 *
 * Powers the GPU_TOP power domain, opens the GPU clocks and sets the NIC400 QoS
 * so that panfrost ("arm,mali-bifrost") can probe with a fixed-clock and no
 * power-domain/reset/clk-tree support. Values come from the vendor 4.14 tree:
 *   arch/arm64/boot/dts/sprd/sharkl5Pro.dtsi:543-650 (gpu node, syscons)
 *   include/dt-bindings/soc/sprd,sharkl5pro-{regs,mask}.h
 *   drivers/clk/sprd/sharkl5pro-clk.c:619-639 (gpu clks), :1436 (gpu_eb)
 *   drivers/regulator/sc2730-regulator.c (DCDC_GPU) as in mainline
 * See NOTES.md next to this file for the recipe and reasoning.
 *
 * Every access to 0x6000_0000/0x6010_0000/0x6011_0000 is gated on the PMU
 * saying GPU_TOP is ON: touching those while the domain is off is an SError.
 */
#include <linux/clk-provider.h>
#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kexec.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/printk.h>

/* SC2730 PMIC via ADI (same access scheme as gta8-power.c) */
#define ADI_BASE		0x32100000
#define ADI_ARM_FIFO_STS	0x30
#define ADI_FIFO_FULL		BIT(11)
#define ADI_FIFO_EMPTY		BIT(10)
#define ADI_SLAVE_OFFSET	0x20000
#define ADI_RD_CMD		0x28
#define ADI_RD_DATA		0x2c
#define SC2730_PWR_WR_PROT	0x1bd0
#define SC2730_UNLOCK		0x6e7f
#define SC2730_POWER_PD_SW	0x181c
#define SC2730_DCDC_GPU_PD	BIT(3)
#define SC2730_DCDC_GPU_VOL	0x1854		/* 9 bits, 3125 uV/step from 0 */
#define DCDC_GPU_750MV		240

/* PMU APB 0x327e0000 */
#define PMU_BASE		0x327e0000
#define PMU_PD_GPU_TOP_CFG0	0x030
#define  GPU_TOP_FORCE_SHUTDOWN	BIT(25)
#define  GPU_TOP_AUTO_SHUTDOWN	BIT(24)
#define PMU_PWR_STATUS3_DBG	0x10c
#define  GPU_TOP_STATE(v)	(((v) >> 8) & 0xff)	/* 0 == powered on */

/* AON APB 0x327d0000: EB0 at 0x0, set alias +0x1000, clear alias +0x2000 */
#define AON_BASE		0x327d0000
#define AON_EB0			0x0000
#define AON_EB0_SET		0x1000
#define AON_EB0_CLR		0x2000
#define  AON_GPU_EB		BIT(11)
#define AON_BOND_OPT0		0x083c		/* "mem_repaired_flag", read only */

/* GPU APB 0x60100000 (inside GPU_TOP) */
#define GPU_APB_BASE		0x60100000
#define GPU_APB_RST		0x00
#define  GPU_CORE_SOFT_RST	BIT(0)
#define  GPU_SYS_SOFT_RST_REQ	BIT(1)
#define GPU_CLK_CORE		0x04		/* EB bit0, SEL [6:4], DIV [10:8] */
#define GPU_CLK_MEM		0x08		/* EB bit0, SEL [6:4], DIV [10:8] */
#define GPU_CLK_SYS		0x0c		/* EB bit0, DIV [6:4] (of mem clk) */
#define  CGM_EB			BIT(0)
#define  CGM_SEL_MASK		GENMASK(6, 4)
#define  CGM_DIV_MASK		GENMASK(10, 8)
#define GPU_NIC400_QOS		0x10
#define  QOS_MASK		GENMASK(16, 0)
/* qos_sel | awqos_thr 0xf | arqos_thr 0xf | awqos 6 | arqos 6 (vendor qos@0) */
#define  QOS_VAL		(BIT(16) | (0xf << 12) | (0xf << 8) | (6 << 4) | 6)

/* GPU DVFS APB 0x60110000 (inside GPU_TOP), logged only unless dvfs_idx >= 0 */
#define GPU_DVFS_BASE		0x60110000
#define DVFS_SW_CTRL		0x20
#define DVFS_FREQ_UPD_BYPASS	0x24
#define DVFS_CGM_CFG_DBG	0x34
#define DVFS_INDEX_MAP(n)	(0x48 + 4 * (n))
#define DVFS_INDEX_CFG		0x8c
#define DVFS_FREQ_UPD_TYPE	0xa4

/* Mali */
#define GPU_BASE		0x60000000
#define MALI_GPU_ID		0x000
#define MALI_GPU_IRQ_CLEAR	0x024
#define MALI_GPU_IRQ_MASK	0x028
#define MALI_JOB_IRQ_CLEAR	0x1004
#define MALI_JOB_IRQ_MASK	0x1008
#define MALI_MMU_IRQ_CLEAR	0x2004
#define MALI_MMU_IRQ_MASK	0x2008

/* gpu_parents[] order: 26M, 384M, 512M, 614.4M, 768M, GPLL. 1 = 384 MHz. */
static int core_sel = 1;
module_param(core_sel, int, 0444);
MODULE_PARM_DESC(core_sel, "GPU core/mem clk mux (1=384M 2=512M 3=614M4 4=768M), -1 = leave");
static int dvfs_idx = -1;
module_param(dvfs_idx, int, 0444);
MODULE_PARM_DESC(dvfs_idx, "write GPU_DVFS_INDEX_CFG (vendor idx 4=384M ... 7=768M), -1 = leave");

static void __iomem *adi;
static u32 gta8_vddgpu_step;	/* SC2730 DCDC_GPU, 3.125 mV steps, as found */

/* Kept mapped after a successful power-on so the restart path can undo it (no ioremap there). */
static void __iomem *s_pmu, *s_aon, *s_apb, *s_gpu;
static u32 s_cfg0, s_aon_eb0, s_ck[3], s_rst;
static bool s_saved;

/*
 * Dec 18, test 106: after a USB test the warm reset kept GPU_TOP on with our clock settings, and the normal
 * kernel's mali driver failed ("Reset interrupt didn't reach CPU", probe -22) -> no screen in Ubuntu Touch
 * until a button (PMIC) restart. Called from the gta8-failsafe restart handler on every restart path
 * (reboot -f, sysrq b): quiet the GPU, then restore clocks, gpu_eb and the power domain to what we found.
 */
void gta8_gpu_restore(void);
void gta8_gpu_restore(void)
{
	int i;

	if (!s_saved)
		return;
	s_saved = false;
	writel(0, s_gpu + MALI_GPU_IRQ_MASK);
	writel(0, s_gpu + MALI_JOB_IRQ_MASK);
	writel(0, s_gpu + MALI_MMU_IRQ_MASK);
	writel(~0u, s_gpu + MALI_GPU_IRQ_CLEAR);
	writel(~0u, s_gpu + MALI_JOB_IRQ_CLEAR);
	writel(~0u, s_gpu + MALI_MMU_IRQ_CLEAR);
	writel(s_rst, s_apb + GPU_APB_RST);
	for (i = 0; i < 3; i++) {
		void __iomem *r = s_apb + GPU_CLK_CORE + 4 * i;

		writel(readl(r) & ~CGM_EB, r);		/* gate closed before the mux goes back */
		writel(s_ck[i] & ~CGM_EB, r);
		writel(s_ck[i], r);
	}
	if (!(s_aon_eb0 & AON_GPU_EB))
		writel(AON_GPU_EB, s_aon + AON_EB0_CLR);
	writel(s_cfg0, s_pmu + PMU_PD_GPU_TOP_CFG0);
	pr_emerg("gta8-gpu: restored for restart: cfg0 0x%08x gpu_eb %u clk 0x%x/0x%x/0x%x\n",
		 s_cfg0, !!(s_aon_eb0 & AON_GPU_EB), s_ck[0], s_ck[1], s_ck[2]);
}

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

static void gta8_gpu_vdd(void)
{
	u32 pd, vol;

	adi = ioremap(ADI_BASE, 0x40000);
	if (!adi)
		return;
	pd = adi_rd(SC2730_POWER_PD_SW);
	vol = adi_rd(SC2730_DCDC_GPU_VOL);
	gta8_vddgpu_step = (pd & SC2730_DCDC_GPU_PD) ? DCDC_GPU_750MV : (vol & 0x1ff);
	if (pd & SC2730_DCDC_GPU_PD) {
		adi_wr(SC2730_PWR_WR_PROT, SC2730_UNLOCK);
		adi_wr(SC2730_DCDC_GPU_VOL, DCDC_GPU_750MV);
		adi_wr(SC2730_POWER_PD_SW, pd & ~SC2730_DCDC_GPU_PD);
		mdelay(2);
	}
	pr_info("gta8-gpu: vddgpu pd_sw 0x%x vol 0x%x -> pd_sw 0x%x vol 0x%x\n", pd, vol,
		adi_rd(SC2730_POWER_PD_SW), adi_rd(SC2730_DCDC_GPU_VOL));
	iounmap(adi);
	adi = NULL;
}

static void cgm_set(void __iomem *reg, int sel)
{
	u32 v = readl(reg);

	if (sel >= 0 && sel <= 5) {
		/* change mux/div with the gate closed, then open it */
		writel(v & ~CGM_EB, reg);
		v = (v & ~(CGM_EB | CGM_SEL_MASK | CGM_DIV_MASK)) |
		    FIELD_PREP(CGM_SEL_MASK, sel);
		writel(v, reg);
		udelay(1);
	}
	writel(v | CGM_EB, reg);
}

static int gta8_gpu_power_on(struct device *dev)
{
	void __iomem *pmu, *aon, *apb, *dvfs, *gpu;
	u32 cfg0, st, st_aon_eb0, rst, ck[3], i;
	int t, ret = 0;

	gta8_gpu_vdd();

	pmu = ioremap(PMU_BASE, 0x1000);
	aon = ioremap(AON_BASE, 0x3000);	/* EB0 + set (0x1000) + clear (0x2000) aliases */
	apb = ioremap(GPU_APB_BASE, 0x1000);
	dvfs = ioremap(GPU_DVFS_BASE, 0x1000);
	gpu = ioremap(GPU_BASE, 0x4000);
	if (!pmu || !aon || !apb || !dvfs || !gpu) {
		ret = -ENOMEM;
		goto out;
	}

	/* 1. GPU_TOP power domain on: clear force_shutdown (vendor: regmap_update_bits(mask, ~mask)) */
	cfg0 = readl(pmu + PMU_PD_GPU_TOP_CFG0);
	st_aon_eb0 = readl(aon + AON_EB0);
	st = readl(pmu + PMU_PWR_STATUS3_DBG);
	dev_info(dev, "before: pd_gpu_top_cfg0 0x%08x pwr_status3 0x%08x (gpu state %u) aon_eb0 0x%08x bond0 0x%08x\n",
		 cfg0, st, GPU_TOP_STATE(st), readl(aon + AON_EB0), readl(aon + AON_BOND_OPT0));
	writel(cfg0 & ~GPU_TOP_FORCE_SHUTDOWN, pmu + PMU_PD_GPU_TOP_CFG0);

	/* 2. wait for the PMU state machine (vendor udelay(100); measured ~1 ms after kexec) */
	for (t = 0; t < 2000; t++) {
		st = readl(pmu + PMU_PWR_STATUS3_DBG);
		if (!GPU_TOP_STATE(st))
			break;
		udelay(10);
	}
	if (GPU_TOP_STATE(st)) {
		dev_err(dev, "GPU_TOP not on after 20 ms: pwr_status3 0x%08x cfg0 0x%08x, NOT touching GPU regs\n",
			st, readl(pmu + PMU_PD_GPU_TOP_CFG0));
		ret = -ETIMEDOUT;
		goto out;
	}
	dev_info(dev, "GPU_TOP on after ~%d us\n", t * 10);
	udelay(100);

	/* 3. AON gpu_eb (APB/AXI enable into the GPU subsystem), set alias */
	writel(AON_GPU_EB, aon + AON_EB0_SET);
	udelay(200);

	/* 4. GPU CGM: core/mem mux + gates, sys gate (vendor clk_prepare_enable core/mem/sys_eb) */
	rst = readl(apb + GPU_APB_RST);
	for (i = 0; i < 3; i++)
		ck[i] = readl(apb + GPU_CLK_CORE + 4 * i);
	cgm_set(apb + GPU_CLK_CORE, core_sel);
	cgm_set(apb + GPU_CLK_MEM, core_sel);
	cgm_set(apb + GPU_CLK_SYS, -1);
	udelay(200);

	/* 5. make sure the core is out of soft reset */
	if (rst & (GPU_CORE_SOFT_RST | GPU_SYS_SOFT_RST_REQ)) {
		writel(rst & ~(GPU_CORE_SOFT_RST | GPU_SYS_SOFT_RST_REQ), apb + GPU_APB_RST);
		udelay(10);
	}

	/* 6. NIC400 QoS (vendor gpu_qos_sel + gpu_qos with sprd,qos = qos@0) */
	writel((readl(apb + GPU_NIC400_QOS) & ~QOS_MASK) | QOS_VAL, apb + GPU_NIC400_QOS);

	/* 7. optional DVFS index (vendor sprd,dvfs-lists idx column) */
	if (dvfs_idx >= 0 && dvfs_idx <= 7) {
		writel((readl(dvfs + DVFS_INDEX_CFG) & ~0x7) | dvfs_idx, dvfs + DVFS_INDEX_CFG);
		udelay(100);
	}

	dev_info(dev, "apb rst 0x%x->0x%x core 0x%x->0x%x mem 0x%x->0x%x sys 0x%x->0x%x qos 0x%x\n",
		 rst, readl(apb + GPU_APB_RST), ck[0], readl(apb + GPU_CLK_CORE),
		 ck[1], readl(apb + GPU_CLK_MEM), ck[2], readl(apb + GPU_CLK_SYS),
		 readl(apb + GPU_NIC400_QOS));
	dev_info(dev, "dvfs: idx_cfg 0x%x sw_ctrl 0x%x upd_bypass 0x%x cgm_dbg 0x%x upd_type 0x%x\n",
		 readl(dvfs + DVFS_INDEX_CFG), readl(dvfs + DVFS_SW_CTRL),
		 readl(dvfs + DVFS_FREQ_UPD_BYPASS), readl(dvfs + DVFS_CGM_CFG_DBG),
		 readl(dvfs + DVFS_FREQ_UPD_TYPE));
	for (i = 0; i < 8; i++)
		dev_info(dev, "dvfs: index%u_map 0x%08x\n", i, readl(dvfs + DVFS_INDEX_MAP(i)));

	/* 8. verify: Mali GPU_ID, expect 0x7xx2xxxx (G52: product 0x7002/0x7402) */
	dev_info(dev, "Mali GPU_ID 0x%08x\n", readl(gpu + MALI_GPU_ID));

	/* keep what the restart path needs; the rest is unmapped below */
	s_cfg0 = cfg0;
	s_aon_eb0 = st_aon_eb0;
	s_rst = rst;
	for (i = 0; i < 3; i++)
		s_ck[i] = ck[i];
	s_pmu = pmu; s_aon = aon; s_apb = apb; s_gpu = gpu;
	pmu = aon = apb = gpu = NULL;
	s_saved = true;

out:
	if (gpu)
		iounmap(gpu);
	if (dvfs)
		iounmap(dvfs);
	if (apb)
		iounmap(apb);
	if (aon)
		iounmap(aon);
	if (pmu)
		iounmap(pmu);
	return ret;
}

/*
 * Dec 22: GPU clock for panfrost + devfreq. Core and mem mux move together, like the vendor clk_set_parent (plain mux
 * write, no gating). All three rates are TWPLL outputs (always running). vddgpu stays at the 800 mV the bootloader sets
 * (read at boot), the vendor value for 768 MHz and above, so no voltage change is needed. If it is lower, or the
 * power-on failed: 384 MHz only.
 */
static const struct { unsigned long rate; u32 sel; } gpu_rates[] = {
	{ 384000000, 1 }, { 512000000, 2 }, { 768000000, 4 },
};
static unsigned int gta8_gpu_max_mhz = 768;
module_param_named(max_mhz, gta8_gpu_max_mhz, uint, 0644);
MODULE_PARM_DESC(max_mhz, "highest GPU clock (384, 512, 768)");

static unsigned long gpu_clk_recalc(struct clk_hw *hw, unsigned long parent)
{
	u32 i, sel;

	if (!s_saved)
		return gpu_rates[0].rate;
	sel = FIELD_GET(CGM_SEL_MASK, readl(s_apb + GPU_CLK_CORE));
	for (i = 0; i < ARRAY_SIZE(gpu_rates); i++)
		if (gpu_rates[i].sel == sel)
			return gpu_rates[i].rate;
	return gpu_rates[0].rate;
}

static int gpu_clk_pick(unsigned long rate)
{
	int i, best = 0;

	if (!s_saved || gta8_vddgpu_step < 256)		/* 256 * 3.125 mV = 800 mV */
		return 0;
	for (i = 1; i < ARRAY_SIZE(gpu_rates); i++)
		if (gpu_rates[i].rate <= rate && gpu_rates[i].rate <= gta8_gpu_max_mhz * 1000000UL)
			best = i;
	return best;
}

static int gpu_clk_determine(struct clk_hw *hw, struct clk_rate_request *req)
{
	req->rate = gpu_rates[gpu_clk_pick(req->rate)].rate;
	return 0;
}

static int gpu_clk_set(struct clk_hw *hw, unsigned long rate, unsigned long parent)
{
	u32 sel = gpu_rates[gpu_clk_pick(rate)].sel;
	int i;

	if (!s_saved)
		return 0;
	for (i = 0; i < 2; i++) {
		void __iomem *r = s_apb + GPU_CLK_CORE + 4 * i;

		writel((readl(r) & ~CGM_SEL_MASK) | FIELD_PREP(CGM_SEL_MASK, sel), r);
	}
	readl(s_apb + GPU_CLK_MEM);
	return 0;
}

static const struct clk_ops gpu_clk_ops = {
	.recalc_rate = gpu_clk_recalc,
	.determine_rate = gpu_clk_determine,
	.set_rate = gpu_clk_set,
};

static int gta8_gpu_clk_register(struct device *dev)
{
	static const struct clk_init_data init = {
		.name = "gta8-gpu-core", .ops = &gpu_clk_ops, .flags = CLK_GET_RATE_NOCACHE,
	};
	struct clk_hw *hw = devm_kzalloc(dev, sizeof(*hw), GFP_KERNEL);
	int ret;

	if (!hw)
		return -ENOMEM;
	hw->init = &init;
	ret = devm_clk_hw_register(dev, hw);
	return ret ?: devm_of_clk_add_hw_provider(dev, of_clk_hw_simple_get, hw);
}

static int gta8_gpu_probe(struct platform_device *pdev)
{
	int ret = gta8_gpu_power_on(&pdev->dev);

	/* never fail hard: panfrost is the one that should refuse to bind */
	if (ret)
		dev_err(&pdev->dev, "GPU power-on failed: %d\n", ret);
	ret = gta8_gpu_clk_register(&pdev->dev);
	if (ret)
		dev_err(&pdev->dev, "GPU clock not registered: %d\n", ret);
	return 0;
}

/*
 * Dec 20 (cold-start audit): kexec runs device_shutdown but no restart handler, so the
 * failsafe's gta8_gpu_restore never ran on a mainline->mainline kexec. Kernel 2 would then
 * save kernel 1's GPU-ON state as "original" and put THAT back at its restart (test-106
 * symptom). Restore here, but only on kexec: normal restarts keep the proven path
 * (restore from the failsafe restart handler, after device_shutdown). Stop the GPU user
 * (sway) before kexec.
 */
static void gta8_gpu_shutdown(struct platform_device *pdev)
{
	if (kexec_in_progress)
		gta8_gpu_restore();
}

static const struct of_device_id gta8_gpu_of_match[] = {
	{ .compatible = "samsung,gta8-gpu-power" },
	{ }
};

static struct platform_driver gta8_gpu_driver = {
	.probe = gta8_gpu_probe,
	.shutdown = gta8_gpu_shutdown,
	.driver = {
		.name = "gta8-gpu-power",
		.of_match_table = gta8_gpu_of_match,
		.suppress_bind_attrs = true,
	},
};

/* registered at arch_initcall; the device appears at arch_initcall_sync
 * (of_platform_default_populate_init), long before panfrost (device_initcall). */
static int __init gta8_gpu_init(void)
{
	return platform_driver_register(&gta8_gpu_driver);
}
arch_initcall(gta8_gpu_init);
