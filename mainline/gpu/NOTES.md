# Tab A8 Mali-G52 (UMS512 / sharkl5Pro) power-on recipe for mainline panfrost

Written Dec 17 2026 by a subagent. Nothing was run on the tablet.

## Sources and one big caveat
- The vendor Mali driver (r34p0 "gondul", sprd platform glue) is **NOT in ~/code/kernel-gta8**
  (no drivers/gpu/arm; it was an out-of-tree vendor module). No mali_kbase.ko found in ~/code either.
  So the recipe below is rebuilt from:
  - vendor DT: `kernel-gta8/arch/arm64/boot/dts/sprd/sharkl5Pro.dtsi:543-650` (gpu node: syscons + names, irqs, OPPs, dvfs-lists), clocks in `ums512.dtsi:1443`
  - live DT `display/live.dts:1203` (resolved values below)
  - register maps `kernel-gta8/include/dt-bindings/soc/sprd,sharkl5pro-regs.h` / `-mask.h`
  - vendor clock driver `kernel-gta8/drivers/clk/sprd/sharkl5pro-clk.c:619-639` (gpu clks), `:1436` (gpu_eb)
  - mainline `drivers/clk/sprd/ums512-clk.c:1149,1704-1731`, `drivers/regulator/sc2730-regulator.c`
  - the earlier kexec test 3/4 (GPU power-on + poll works, ~1 ms)
  - the usual Unisoc kbase glue order (power_on: clear force_shutdown, udelay(100); clock_on: clk_i/gpu_eb, core/mem/sys gates, udelay(200), then QoS). That order is from memory of the public sprd glue, not a file here. Treat as best effort.

## Resolved live DT (gpu@60000000)
| syscon name | phandle -> block | reg | mask |
|---|---|---|---|
| top_force_shutdown | 0x02 PMU APB 0x327e0000 | 0x030 PD_GPU_TOP_CFG0 | 0x02000000 (bit25) |
| mem_repaired_flag | 0x0b AON APB 0x327d0000 | 0x83c BOND_OPT0 | 0xffffffff (read only) |
| gpu_qos_sel | 0x17 GPU APB 0x60100000 | 0x010 NIC400_QOS | 0x10000 |
| gpu_qos | 0x17 GPU APB | 0x010 | 0xffff (aw_thr[15:12] ar_thr[11:8] awqos[7:4] arqos[3:0]) |
| dvfs_index_cfg | 0x18 GPU DVFS APB 0x60110000 | 0x08c | 0x7 |
| sw_dvfs_ctrl | 0x18 | 0x020 | 0x171 (ack bit8, voltage_sw[6:4], req_sw bit0) |
| freq_upd_cfg | 0x18 | 0x0a4 | 0x3 (hdsk_en bit0, delay_en bit1) |
| core_index0..7_map | 0x18 | 0x048..0x064 | 0x1c000 (vol index; same regs hold core sel[2:0] div[5:3]) |

- clocks: `<aon_gate 8 = CLK_GPU_EB>`, `<gpu_clk 0/2/4 = CORE_EB/MEM_EB/SYS_EB>`, `<pll2 2=TWPLL_384M, 8=TWPLL_512M, 0x16=LPLL_614M4, 1=TWPLL_768M, 0x1d=GPLL>`
- gpu-supply 0x16 = SC2730 DCDC_GPU "vddgpu" (always-on in vendor DT)
- sprd,qos 0x1a = qos@0: arqos 6, awqos 6, arqos-threshold 0xf, awqos-threshold 0xf
- irqs: GIC SPI 60 (0x3c) level-high x3, names "JOB","MMU","GPU"
- OPPs (kHz/uV): 384000/700000, 512000/750000, 614400/750000, 768000/800000, 850000/800000; dvfs-lists idx 4,5,6,7,8; default index 0 (= 384 MHz)
- system-coherency 31 = no coherency -> no `dma-coherent`

## Power-on recipe (what gta8-gpu.c does, in order)
| # | address | write / mask | delay | why | source |
|---|---|---|---|---|---|
| 0 | SC2730 via ADI 0x32100000: 0x181c POWER_PD_SW bit3 (DCDC_GPU PD), 0x1854 DCDC_GPU_VOL (9 bit, 3.125 mV/step) | only if bit3 set: unlock 0x1bd0=0x6e7f, VOL=240 (750 mV), clear bit3 | 2 ms | vddgpu might be off after the jump (normally always-on) | sc2730-regulator.c:53,89,125; gta8-power.c ADI pattern |
| 1 | PMU 0x327e0030 | clear bit25 FORCE_SHUTDOWN (RMW; leave bit24 AUTO_SHUTDOWN_EN as is) | - | GPU_TOP power domain on | sharkl5Pro.dtsi:549-550, mask.h:6927 |
| 2 | PMU 0x327e010c PWR_STATUS3_DBG | poll bits[15:8] == 0 | up to 20 ms (seen ~1 ms), then +100 us | domain state machine; vendor just udelay(100) | mask.h:7318, regs.h:1650 |
| 3 | AON 0x327d1000 (set alias of EB0 0x327d0000) | write BIT(11) gpu_eb | 200 us | bus/APB enable into the GPU subsystem | sharkl5pro-clk.c:1436 |
| 4a | GPU APB 0x60100004 CLK_GPU_CORE | gate off, SEL[6:4]=1 (384M), DIV[10:8]=0, then EB bit0=1 | 1 us | core clock 384 MHz (parents: 0 26M,1 384M,2 512M,3 614.4M,4 768M,5 GPLL) | sharkl5pro-clk.c:620-627, mask.h CGM_GPU_CORE_* |
| 4b | 0x60100008 CLK_GPU_MEM | same, 384 MHz, EB | - | memory/L2 clock | :629-633 |
| 4c | 0x6010000c CLK_GPU_SYS | EB bit0=1 (DIV[6:4] of mem clk left as is) | 200 us | sys clock | :635-639 |
| 5 | 0x60100000 APB_RST | clear bit0 GPU_CORE_SOFT_RST, bit1 SYS_SOFT_RST_REQ if set | 10 us | core out of reset (normally 0 after power-on) | mask.h:4730-4731 |
| 6 | 0x60100010 NIC400_QOS | bits[16:0] = 0x1ff66 (sel=1, thr 0xf/0xf, aw 6, ar 6) | - | vendor gpu_qos_sel + gpu_qos with qos@0 | dtsi:554-562, live qos@0 |
| 7 | (optional, param `gta8_gpu.dvfs_idx=N`) 0x6011008c DVFS_INDEX_CFG[2:0] | N (4=384M per dvfs-lists) | 100 us | vendor sets freq via HW DVFS index; OFF by default | dtsi:563-565 |
| 8 | 0x60000000 Mali GPU_ID | read | - | verify | - |

Verify: GPU_ID should read `0x7?02????` (G52: product major 2, arch 7; Amlogic G52 reads 0x7402xxxx, panfrost model table has g52 = 0x7002 matched with mask). 0x00000000 or 0xffffffff = clocks/domain not right. The shim also logs the DVFS registers and all 8 index maps so we can see what freq the HW DVFS really selects (CGM_CFG_DBG 0x60110034 shows the live core sel/div).

Kernel params: `gta8_gpu.core_sel=` (-1 leave, 1..4), `gta8_gpu.dvfs_idx=` (-1 default leave).

## Power-off (later, e.g. for suspend)
1. panfrost powers down shader/tiler/L2 itself (GPU regs) - let it finish.
2. Close gates: 0x6010000c, 0x60100008, 0x60100004 bit0 = 0.
3. gpu_eb off: write BIT(11) to AON clear alias 0x327d2000.
4. PMU 0x327e0030 set bit25 FORCE_SHUTDOWN; poll 0x327e010c[15:8] != 0 (off value not documented; just wait ~1 ms).
5. After step 4 NOTHING may touch 0x60000000-0x6011ffff (SError). vddgpu stays on (always-on).

## Things that might SError / go wrong
- Any read of 0x6000_0000 / 0x6010_0000 / 0x6011_0000 while GPU_TOP is off. The shim only touches them after 0x10c says ON. Keep `&gpu_clk` disabled (its probe reads 0x60100000).
- Unsure whether gpu_eb must be on BEFORE the GPU APB is readable. Vendor order is power first, then gpu_eb; the shim does gpu_eb before any GPU APB access, so this is covered.
- HW DVFS may override the CLK_GPU_CORE mux (index maps hold sel/div). If the core clk register write has no effect, the GPU just runs at whatever index the old kernel left - still fine for a first probe. Writing DVFS_INDEX_CFG might trigger a voltage handshake (sw_dvfs_ctrl ack) and could stall: that is why it is opt-in.
- If the old kernel left DVFS at 768/850 MHz and vddgpu at 700 mV... unlikely (old kernel idles at 384). Check the logs.
- mem_repaired_flag (AON 0x83c) is about BISR memory repair; vendor reads it (probably to decide on repair/bypass). We only log it. If GPU_ID reads fine but jobs fault, look at BISR (PMU masks GPU_TOP_BISR_* in mask.h:7357+).
- GPU core domains C0/C1 (PMU PD_GPU_CORE_CFG0 0x898, GPU APB PDC_CONTROL_STACK0/1 0x2c/0x30) are left on hardware/PDC control; panfrost's SHADER_PWRON drives them. If shader power-up times out in panfrost, look there (FORCE_POWER_ON bit0 in 0x6010002c/0x30).
- Old kernel may leave the GPU mid-job / IRQ pending: panfrost does a soft reset at probe, and SPI 60 is only requested after that.

## Config needed
`CONFIG_DRM_PANFROST=y` (selects DRM_SCHED, IOMMU_IO_PGTABLE_LPAE, DRM_GEM_SHMEM_HELPER, PM_DEVFREQ, DEVFREQ_GOV_SIMPLE_ONDEMAND). Already on in .config: DRM, PM, PM_OPP, PM_DEVFREQ, IOMMU_SUPPORT, COMMON_CLK (fixed-clock is always built). Also `CONFIG_REGULATOR=y` (dummy regulator) - check; and the shim as `obj-y += gta8-gpu.o` in drivers/misc via an ml-add-gpu.sh like the others. Mesa (panfrost Gallium) in userspace for actual rendering; first test is just dmesg "panfrost 60000000.gpu: mali-g52 id 0x7402 ..." and /dev/dri/renderD128.
- Bootargs already carry `clk_ignore_unused pd_ignore_unused` - keep them.

## Files
- gta8-gpu.c - the shim (compile-checked against ~/code/mainline 7.3.9 with W=1: clean, no warnings)
- dt-snippet.dtsi - shim node + fixed clock + panfrost node (dtc-checked appended to ums512-gta8-test.dts in /tmp)
- compile-check.sh - copies the shim in, builds the .o, restores Makefile and checks git status is identical
