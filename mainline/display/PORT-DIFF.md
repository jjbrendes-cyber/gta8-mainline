# Mainline sprd DRM (sharkl3 / dpu-r2p0) -> Tab A8 (UMS512 / sharkl5Pro / dpu-r4p0): register-level port diff

Sources compared (all paths in WSL `gta8-build`):
- Mainline 7.3.9: `~/code/mainline/drivers/gpu/drm/sprd/{sprd_dpu.c,sprd_dsi.c,megacores_pll.c}`, `drivers/iommu/sprd-iommu.c`, `drivers/clk/sprd/ums512-clk.c`
- Vendor 4.14: `~/code/kernel-gta8/drivers/gpu/drm/sprd/...` (abbrev. `V:`), `drivers/soc/sprd/iommu/...`, `drivers/clk/sprd/sharkl5pro-clk.c`
- Live DT: `scripts/mainline/display/live.dts`; live register dump: `scripts/mainline/display/display-live-regs.txt` (abbrev. `LIVE`)

Which vendor back-ends sharkl5Pro actually uses (from live.dts + ops registration):
- DPU: `sprd,ip = "dpu-r4p0"` (live.dts:1915) -> `V:dpu/dpu_r4p0.c` (`.ver = "dpu-r4p0"`, dpu_r4p0.c:2543)
- DSI ctrl: `sprd,ip = "sprd,dsi-ctrl", "r3p1"` (live.dts:1962) -> `V:dsi/core/dsi_ctrl_r1p0.c` + `dsi_ctrl_r1p0_ppi.c` (`.ver = "sprd,dsi-ctrl"`, :1241 / :389). The Synopsys `dwc_mipi_dsi_host.c` is built but NOT used. LIVE DSI reg 0x00 = 0x301 (r3p1).
- PHY PLL: `sprd,ip = "sprd,megacores-sharkl5"` (live.dts:2022) -> `V:dphy/pll/megacores_sharkl5.c` (:719)
- SoC glue: `sprd,soc = "sharkl5Pro"` -> `V:sharkl5Pro/global_{dpu,dsi,dphy}.c`
- LIVE DPU reg 0x00 = 0x00000400 (version r4p0).

Note on LIVE: the DSI/PHY values in the dump do not exactly match what the vendor kernel formulas produce (e.g. 0xA8/0xAC), and DPU_CFG2 reads 0 although `dpu_init` writes 0x14002. The vendor kernel skips its first encoder enable (V:sprd_dsi.c:171 `is_enabled` trick), so most of the dump is very likely U-Boot's programming. It is still a known-working state.

---

## 0. TL;DR - the changes that matter most

1. **DPU: remove the r2p0 "MMU" writes at 0x800..0x848** (mainline sprd_dpu.c:57-62, 404-415). On r4p0 that window is a separate IOMMU (VAU) with a different layout (0x80C = AUTH_CFG, etc.). Writing 0x1ffff to 0x80C and so on is wrong.
2. **DPU: set DPI_CTRL bit16 (HALT_EN)**. Mainline *clears* it (sprd_dpu.c:421); r4p0 vendor *sets* it (dpu_r4p0.c:1552); LIVE 0x1F0 = 0x00010000.
3. **DPU: program DPU_CFG1 = 0x0044AADC** (QoS + bits 18/22) and (vendor) DPU_CFG2 = 0x14002. Mainline never writes them.
4. **No clock/reset/syscon code exists in mainline sprd_dpu.c or sprd_dsi.c at all.** In addition, mainline ums512 `dsi-eb`/`dispc-eb` gates lack `CLK_IGNORE_UNUSED` (ums512-clk.c:405-408), so `clk_disable_unused` will gate the display AHB clocks at late_initcall. Once that happens, register access hangs or the display dies. You have to claim these clocks, or boot with `clk_ignore_unused` as a stopgap.
5. **DPI pixel clock comes from the D-PHY PLL /6** (`sprd,dpi-clk-div = 6`): dispc0-dpi mux = parent index 5 "dphy-273m" plus anlg_phy_g1 `dsi_div6clk_gate`. Mainline ums512 has neither the extra mux parents nor the g1 gate.
6. **PHY PLL: mainline megacores_pll.c is the sharkl3 VCO table (750-1500 MHz).** sharkl5 is 1250-2500 MHz, cp_s=2, lpf_sel=0, and it needs extra regs 0x02/0x07/0x0c/0x0d/0x25. Mainline also has a bug in reg 0x0b (kint low nibble lost). Concrete values for 997 MHz are in section 3.
7. **DSI host register map is identical**; only behavioural deltas (LP flags, lp_cmd_en, esc clock source, the first-enable skip).
8. **Mainline sprd_dsi starts with `ctx->enabled = true`** (sprd_dsi.c:924). On the first modeset it programs neither DSI nor PHY and never calls `sprd_dpu_run()`, so it relies entirely on the bootloader having left the pipe running.
9. **IOMMU: physical scanout works.** LIVE layer0 addr = 0x9E000000 (the logo buffer, a raw PA). Vendor IOMMU config sets VAOR-bypass (VAU_CFG bit4). So with the IOMMU either disabled or enabled+bypass, any DRAM PA (all of which are >= 0x80000000, outside the IOVA window 0x30000000-0x3FFFFFFF) passes through untranslated.

---

## 1. DPU (dpu-r4p0 vs mainline r2p0 driver)

### 1.1 Register map (r4p0 offsets computed from `struct dpu_reg` in dpu_r4p0.c:87-235 with gcc offsetof)

| Offset | r4p0 (vendor) | Mainline define | Same? |
|---|---|---|---|
| 0x000 | DPU_VERSION (LIVE 0x400) | - | n/a |
| 0x004 | DPU_CTRL b0 RUN, b1 STOP, b2 REG_UPDATE | REG_DPU_CTRL same bits | yes |
| 0x008 | DPU_CFG0 b0 = EDPI(1)/DPI(0) | REG_DPU_CFG0 | yes |
| 0x00C | DPU_CFG1 QoS: [3:0] arqos_low, [7:4] arqos_high, [11:8] awqos_low, [15:12] awqos_high, +BIT18 +BIT22 | not used | **NEW** |
| 0x010 | DPU_CFG2 (vendor writes 0x14002; meaning undocumented) | not used | **NEW** |
| 0x014 | DPU_SECURE | - | new (leave alone) |
| 0x020 / 0x024 | PANEL_SIZE / BLEND_SIZE (h<<16 \| w) | same | yes |
| 0x02C | BG_COLOR | same | yes |
| 0x030 + n*0x30 | Layer n (n=0..7): ADDR0..3 @+0x00..0x0C, CTRL +0x10, SIZE +0x14, PITCH +0x18, POS +0x1C, ALPHA +0x20, CK +0x24, PALLETE +0x28, CROP_START +0x2C | same, stride `DPU_LAY_REG_OFFSET 0x30` (sprd_dpu.h:24) | yes |
| 0x1B0..0x1BC | WB_BASE_ADDR, WB_CTRL, WB_CFG, WB_PITCH | - | new |
| 0x1E0/0x1E4/0x1E8/0x1EC | INT_EN / INT_CLR / INT_STS / INT_RAW | same (RAW unused) | yes |
| 0x1F0 | DPI_CTRL: b8 EDPI_TE_EN, b10 TE from ext pad, b16 HALT_EN | same bits, **opposite use of b16** | see below |
| 0x1F4 / 0x1F8 | DPI_H/V_TIMING: sync[7:0], bp[19:8], fp[31:20] | same packing | yes |
| 0x200 | DPU_ENHANCE_CFG (b0 scaler, b1 EPF, b3 CM, b4 SLP, b6 ...) | - | **must be 0** |
| 0x210..0x2FC | EPF, HSV LUT, CM coef, SLP, 3D-LUT | - | ignore |
| 0x300 | GAMMA LUT | - | ignore |
| 0x340.. | checksum, DPU_STS[18] (0x360..0x3A4) | - | debug only |
| 0x3B0..0x3B8 | FBC cfg0..2 | - | leave |
| 0x3C0..0x3D8 | SLP cfg4..10 | - | ignore |
| 0x400..0x47C | CABC histogram | - | ignore |
| 0x500..0x518 | CORNER_CONFIG + top/bot corner LUT | - | must stay 0 (no `sprd,corner-radius` in live DT) |
| 0x800..0x87F | **separate IOMMU (VAU) block**, DT node `iommu@20300800` | mainline treats as r2p0 MMU regs | **DIFFERENT** |
| 0x854/0x858/0x85C/0x860 | MMU VAOR rd/wr addr, INV rd/wr addr (status) | - | new |
| 0x8A0..0x8AC | MMU_INT_EN/CLR/STS/RAW (8 bits, masks in dpu_r4p0.c:29-38) | - | new |

Interrupt bits (V:sprd_dpu.h:37-51 vs mainline sprd_dpu.c:97-101): bits 0 DONE, 1 TE, 2 ERR(underflow), 4 UPDATE_DONE, 5 DPI_VSYNC are identical. r4p0 adds b3 EDPI_TE, b6 WB_DONE, b7 WB_FAIL, b8 FBC_PLD_ERR, b9 FBC_HDR_ERR (dpu_r4p0.c:28-29). LIVE INT_EN = 0x3F5.

Layer CTRL bits (V:dpu_img_ctrl dpu_r4p0.c:1118-1252 vs mainline sprd_dpu.c:63-91): b0 EN, b2 layer-alpha, b3 combo-alpha, [7:4] format (3 = ARGB8888, 4 = RGB565; r4p0 adds 8/9/10 = XFBC variants), [9:8] Y/data endian, [11:10] UV endian / RB swap (b10), b16 premult, [22:20] rotation, [31:28] y2r coef. They are the same as mainline except that r4p0 BGR565 uses **b12** for RB swap (dpu_r4p0.c BGR565 case), whereas mainline uses b10 (sprd_dpu.c drm_format_to_dpu). XRGB8888 gives CTRL = 0x35 in both, which matches LIVE 0x40 = 0x00000035.

### 1.2 Behavioural differences mainline must change

1. **MMU writes** (mainline sprd_dpu.c:404-415 `sprd_dpu_init`): `0x800=0, 0x83C=0, 0x840=0xffff, 0x844=0, 0x848=0xffff, 0x80C=0x1ffff`. On r4p0, 0x800 is the IOMMU VERSION register, 0x804 is VAU_CFG (enable), 0x80C is **AUTH_CFG**, 0x820 VPN_RANGE, 0x824..0x830 PPN1/2 window. Source: V:drivers/soc/sprd/iommu/drv/hal/sprd_iommuvau_hal_register.h:37-59 and mainline drivers/iommu/sprd-iommu.c:34-44. Delete these writes for r4p0, or replace them with an explicit IOMMU policy (section 1.4).
2. **DPI HALT**: mainline clears DPI_CTRL b16 ("disable Halt function for SPRD DSI", sprd_dpu.c:421), but r4p0 sets it ("enable Halt function for SPRD DSI", dpu_r4p0.c:1552). LIVE 0x1F0 = 0x00010000. Mainline also sets b10 (TE from pad) in DPI mode. Vendor r4p0 does not, and LIVE b10 = 0. Change both for r4p0.
3. **QoS**: write DPU_CFG1 = `awqos_high<<12 | awqos_low<<8 | arqos_high<<4 | arqos_low | BIT18 | BIT22` (dpu_r4p0.c:1008-1011). With qos@1 from live.dts:4777 (arqos-low 0x0c, arqos-high 0x0d, awqos-low 0x0a, awqos-high 0x0a) this is **0x0044AADC** (LIVE 0x0C = 0x0044AADC). DPU_CFG2 = 0x14002 (dpu_r4p0.c:1012). LIVE reads 0, so this one is uncertain and probably harmless either way. Vendor also writes DPU_CFG0 = 0 at init (:1007).
4. **Clear all 8 layers every flip and set BG = 0**: vendor `dpu_flip` (dpu_r4p0.c:1461-1489) writes BG_COLOR = 0, then CTRL = 0 for layers 0..7 (`dpu_clean_all` :1254), then programs only the active layers. LIVE layers 1-7 have CTRL = 0 but garbage in their other registers, so stale enables are the risk. Mainline only disables planes via atomic_disable. At least clear CTRL of layers 1..7 at init.
5. **Number of planes**: vendor reports `max_layers = 4` (dpu_r4p0.c:2515) and uses layer 7 for secure/WB. Mainline creates 6 planes (sprd_dpu.c:592). For bring-up use 1 primary plane, or cap at 4.
6. **Interrupt clear width**: vendor clears 0xFFFF at init (dpu_r4p0.c:1016), mainline 0xFF (sprd_dpu.c:457/801). Use 0xFFFF (r4p0 has bits 8/9).
7. **Enhancement / scaler**: vendor `dpu_init` always calls `dpu_enhance_reload` (writes 256-entry SLP LUT via 0x2D0/0x2D4, dpu_r4p0.c:2194-2210) and `dpu_scaling` toggles ENHANCE_CFG b0 and BLEND_SIZE (:1355-1429). For plain scanout, write **ENHANCE_CFG(0x200) = 0** and BLEND_SIZE = PANEL_SIZE. LIVE 0x200 = 0. CTM path (`dpu_cm_set`, :1431) sets b3, so don't expose CTM.
8. **Write-back**: enabled by vendor only when >1 layer (`max_vsync_count`, `wb_en`, dpu_r4p0.c:1467-1469, 741-830), using `sprd,wb-memory` (0xFF562000, size 0xA1E000). For mainline: never set WB_CTRL (0x1B4), and leave INT_EN bits 6/7 off. LIVE WB_CTRL = 0.
9. **Corner**: only if `sprd,corner-radius` exists (dpu_r4p0.c:443, 475-492). Absent on this device, so keep 0x500 = 0.
10. **Trusty firewall SMC**: vendor `dpu_init` calls `trusty_fast_call32(SMC_FC_DPU_FW_SET_SECURITY, FW_ATTR_SECURE)` (dpu_r4p0.c:1035; SMC id = `SMC_FASTCALL_NR(SMC_ENTITY_SECURE_MONITOR, 31)`, include/linux/trusty/smcall.h:112), and NON_SECURE in uninit (:1050). Mainline does nothing. Risk: if a previous kernel left the firewall in "secure" state, non-secure writes to some DPU regs may be dropped. UNCERTAIN which regs it protects. If DPU writes don't stick, this is the first suspect. Not needed when booting straight from U-Boot.
11. **`sprd,initial-stop-state` absent**: vendor assumes the DPU is already running from the bootloader (V:sprd_dpu.c:1200) and does NOT reset on first init (`if (ctx->is_stopped) reset`, :1002). Mainline also starts with `stopped=false`, so its first flip writes REG_UPDATE and waits for UPDATE_DONE. That only completes if the DPU really is running. If you reset the DPU, you must call RUN (b0) before the first REG_UPDATE.
12. **Compatible/binding**: mainline only matches `sprd,sharkl3-dpu` (sprd_dpu.c:845) and its binding allows only 2 clocks (`clk_src_128m`, `clk_src_384m`). You need a new compatible (e.g. `sprd,ums512-dpu`) with per-SoC data (halt bit, QoS, no MMU writes) and a binding update.

### 1.3 Minimal sequence: one XRGB8888 layer, 1200x1920, DSI video (DPI) mode

Panel timing (live.dts lcd_hx83102e_xy_hsd_mipi_hdp timing0): hactive 1200, hfp 40, hbp 16, hsync 12; vactive 1920, vfp 224, vbp 28, vsync 12; pclk 166 158 720 Hz, giving 1268 x 2184 = 60.0 Hz.

Prerequisites: section 4 clocks/QoS done; D-PHY PLL locked (the DPI clock is derived from it, see 4.3).

```
# optional: reset DPU (only if not running from bootloader; also resets GSP block sharing 0x20300000)
ap_ahb 0x20100004 |= BIT1 ; udelay(10) ; &= ~BIT1          (V:global_dpu.c:365-388)

# init (V:dpu_init dpu_r4p0.c:993-1040 + dpu_dpi_init :1542-1611)
0x02C BG_COLOR       = 0x00000000
0x020 PANEL_SIZE     = 0x078004B0   ; (1920<<16)|1200   (LIVE same)
0x024 BLEND_SIZE     = 0x078004B0
0x008 DPU_CFG0       = 0x00000000   ; b0=0 -> DPI
0x00C DPU_CFG1       = 0x0044AADC
0x010 DPU_CFG2       = 0x00014002   ; vendor; LIVE shows 0 (uncertain)
0x200 ENHANCE_CFG    = 0
0x1B4 WB_CTRL        = 0
0x040+n*0x30 (n=0..7) layer CTRL = 0
0x1E4 INT_CLR        = 0x0000FFFF
0x1F0 DPI_CTRL      |= BIT16        ; halt enable, b8/b10 = 0
0x1F4 DPI_H_TIMING   = 0x0280100C   ; 12 | 16<<8 | 40<<20  (LIVE same)
0x1F8 DPI_V_TIMING   = 0x0E001C0C   ; 12 | 28<<8 | 224<<20 (LIVE same); vsync+vbp=40 >= 32 OK (vendor warns <32)
0x1E0 INT_EN         = 0x00000037   ; DONE|TE|ERR|UPDATE_DONE|VSYNC (vendor also b6,b7,b8,b9)
0x8A0 MMU_INT_EN     = 0 (or 0xFF if IOMMU used)

# layer 0 (V:dpu_layer :1283-1353)
0x030 LAY0_ADDR0     = fb physical/IOVA addr (must be 16-byte aligned, :1316)
0x044 LAY0_SIZE      = 0x078004B0   ; (h<<16)|w
0x048 LAY0_PITCH     = 1200         ; in PIXELS (pitch_bytes / 4)
0x04C LAY0_POS       = 0
0x05C LAY0_CROP      = 0
0x050 LAY0_ALPHA     = 0xFF
0x040 LAY0_CTRL      = 0x00000035   ; EN | layer-alpha(b2) | fmt ARGB8888(3<<4), endian 0, rot 0 (LIVE same)

# start (after DSI is in video mode; V:sprd_dsi.c:218-255)
0x004 DPU_CTRL      |= BIT0 (RUN)

# page flip while running (V:dpu_flip :1461-1530)
write layer regs; 0x004 |= BIT2 (REG_UPDATE); wait INT_STS b4 UPDATE_DONE (shadowed regs latch at vsync)

# stop (V:dpu_stop :672-681)
0x004 |= BIT1 ; wait INT_STS b0 DONE
```

ISR (V:dpu_isr :542-627): read 0x1E8, write it back to 0x1E4, and on ERR clear INT_EN b2 (re-enabled on next flip). This is identical to mainline for bits 0-5.

### 1.4 IOMMU / physical scanout / logo memory

- The IOMMU is the "VAU" type at 0x20300800 (DT `compatible = "sprd,iommuvau-dispc"`, `sprd,iova-base = 0x30000000`, `sprd,iova-size = 0x10000000`, live.dts:1944-1953). Key regs (offsets from 0x20300800; V:hal/sprd_iommuvau_hal_register.h:37-59; mainline sprd-iommu.c:34-44 agrees):
  - +0x00 VERSION (mainline reads [15:8] to choose EX vs VAU, sprd-iommu.c:114-126). UNCERTAIN what value r4p0 reports; read 0x20300800 on the device before relying on mainline sprd-iommu.
  - +0x04 VAU_CFG: **b0 enable, b1 clock-gate enable, b4 VA-out-of-range bypass**. Vendor enable writes `|= 0x13` (V:hal .c:27-41 `mmu_vau_vaorbypass_clkgate_enable_combined`). The cll enable path also sets FIRST_VPN, FIRST_PPN (+0x10), DEFAULT_PPN (+0x14), VPN_RANGE (+0x20), PT_UPDATE_QOS(+0x34)=7, INT_EN(+0xA0)=0xFF (V:cll/sprd_iommuvau_cll.c:145-200).
  - +0x08 UPDATE (write 0xFFFFFFFF), +0x0C AUTH_CFG, +0x1C FIRST_VPN, +0xA0 MMU_INT_EN (= DPU 0x8A0).
- **Can the DPU scan out a PA with the IOMMU bypassed? Yes.** LIVE layer0 ADDR0 = 0x9E000000 = `logobuffer@9e000000` (live.dts:7523, size 0x9E4000) while the display is up. Because VAOR-bypass (b4) is on, any address outside [0x30000000, 0x40000000) is forwarded as a physical address. All DRAM on this board is >= 0x80000000. With the IOMMU disabled (VAU_CFG b0 = 0), everything is physical.
- How the vendor handles the logo: `sprd,logo-memory` is parsed (V:sprd_dpu.c:124-146). The bootloader-programmed layer keeps scanning it until the first real flip, after which the reserved area is freed (`free_reserved_area`, :211-218). On resume it calls `sprd_iommu_restore` (:673). Normal buffers are mapped through `sprd_iommu_map` into the IOVA window (:90-108).
- **Constraints for mainline:**
  - Layer address registers are 32-bit. With no IOMMU, framebuffers must sit below 4 GiB, which means a 32-bit DMA mask (the platform default; mainline sprd_dpu sets no mask). With 4 GB of RAM, DRAM above 0xFFFFFFFF exists, so verify `dma_alloc` stays low or add a CMA region below 4 GiB.
  - Option A (recommended for bring-up): omit `iommus` from the DPU node and make sure VAU_CFG has b0 = 0 (or b4 = 1). UNCERTAIN: vendor comment "sharkl3 dpu register is shadowed to internal ram" (hal .c:24-26) suggests IOMMU cfg writes may need a DPU REG_UPDATE/RUN edge to take effect.
  - Option B: mainline `sprd,iommu-v1` driver. Its aperture is 0..256 MiB (sprd-iommu.c:148-149, IOVA 0x00000000-0x0FFFFFFF, not 0x30000000), it sets only b0|b1 and never b4 (sprd-iommu.c:212-225), and it needs `clocks = <&apahb_gate CLK_DISPC_EB>` (optional clk, sprd-iommu.c probe). Its `reg` must be 0x20300800 size 0x80.
  - `simple-framebuffer` on 0x9E000000 (1200x1920 a8r8g8b8, stride 4800) is a zero-driver way to get pixels while the bootloader pipe is still running. This assumes the display clocks are kept (`clk_ignore_unused`).

---

## 2. DSI host controller

**The register map is identical.** Vendor `struct dsi_reg` (V:dsi/core/dsi_ctrl_r1p0.h:6-1410) vs mainline defines (sprd_dsi.c:20-110): every offset and bitfield mainline uses matches, including 0x04 SOFT_RESET, 0x0C/0x14 masks, 0x18 mode, 0x1C VCID, 0x20 format[5:0], 0x24 pkt size/chunks, 0x28 HBP/HSA, 0x2C line time, 0x30 VFP[9:0]/VBP[19:10]/VSA[29:20], 0x34, 0x38 VID_MODE_CFG, 0x40-0x48 timeouts, 0x5C esc div, 0x68 CMD_MODE_CFG, 0x6C GEN_HDR, 0x70 payload, 0x74 clk-lane ctrl, 0x78 PHY_INTERFACE_CTRL, 0x98 CMD status bits 1/3/5/7, 0x9C PHY status (b1 lock), 0xA0-0xBC, 0xC0/0xC4, 0xD0 sig delay, 0xF0/0xF4 test interface. Color-coding and burst enums are equal (mainline sprd_dsi.h:30-50 vs V:sprd_dsi.h:40-51).

Vendor-only registers (unused by mainline, not needed): 0x3C 3D mode, 0x4C-0x58 presp timeouts, 0x60/0x64 cmd-trans limits, 0x7C-0x94 deskew, 0xC8/0xCC int clear, 0x200/0x204/0x208 PLL int sts/msk/clr.

Behavioural differences (vendor flow V:sprd_dsi.c:140-260, V:dsi/sprd_dsi_api.c:131-361; mainline sprd_dsi.c:389-580, 790-826):

| Item | Vendor (works) | Mainline | Action |
|---|---|---|---|
| Rate units | `sprd,phy-bit-clock` = 997000 **kHz**; byte_clk = 124625 kHz | `hs_rate` used as kHz in all formulas (megacores_pll.c:114, sprd_dsi.c:392,451) despite the drm doc saying Hz | Panel driver must set `dsi->hs_rate = 997000` (kHz) or the math breaks/overflows |
| ESC clock div (0x5C) | `DIV_ROUND_UP(byte_clk, esc_clk=20000)` = **7** (LIVE 0x5C = 7) | `DIV_ROUND_UP(byte_clk, slave->lp_rate)` (sprd_dsi.c:409): **divide-by-zero if lp_rate=0** | Panel sets `lp_rate = 20000`, or default it |
| Video mode | burst (`dsi-work-mode = 1` = VIDEO_BURST, V:sprd_panel.c:1269-1284) giving VID_MODE_TYPE=2, pkt size 1200, nullpkt 0, chunks 0 | same if panel sets `MIPI_DSI_MODE_VIDEO_BURST` | Use BURST flag (the non-burst `total_bytes` formula differs: mainline divides by lanes, sprd_dsi.c:519; vendor multiplies by lanes and applies a 1.2 margin, sprd_dsi_api.c ~300. Mainline non-burst would fail for this panel) |
| LP during porches (0x38) | vporch LP b8-b11 = 1; hporch b12/b13 **off** (`sprd,hporch-lp-disable = 1`); b15 lp_cmd_en = 1 (`sprd,video-lp-cmd-enable = 1`) giving **0x8F02** (LIVE 0x38 = 0x00008F02) | sets b8-b13 all (sprd_dsi.c:493) and never b15 | Don't set HBP/HFP LP; set b15 |
| VBLK cmd limit (0x64) | 0x80 (LIVE 0x80) | not written | write 0x80 |
| Timeouts | TO_CLK_DIV=6, LRX/HTX = 405761 (truncated to 0x3101 in LIVE: register is effectively 16-bit) | same algorithm | ok |
| D-PHY timings (0xA8/0xAC) | formula gives clk 1/2, data 15/63; LIVE = 0x0004000F / 0x000F003E (U-Boot values) | same formula, same defaults (120/500/4/15 ns) | prefer LIVE values if HS entry is flaky |
| Max read time (0xB0) | default 0x8000 ns giving 4083 (LIVE 0xFF4) | 6000 ns giving 748 | cosmetic |
| Clock lane (0x74) | continuous: b0 TX_REQ_HS=1 (LIVE 0x74 = 1) | additionally writes `RF_PHY_CLK_EN` (b2, a 0x78 field) into 0x74 (sprd_dsi.c:816), a reserved bit | drop that write |
| `FRAME_BTA_ACK_EN` | b14 | written with shift 15 (sprd_dsi.c:478), harmless when 0 | fix shift |
| Order | dsi glb enable+reset, dsi_init, dpi_video (cmd mode), **dphy power/enable/PLL**, lp_cmd_en, **panel prepare/enable (init cmds)**, set video mode, state reset, HS clk, **dpu_run** (V:sprd_dsi.c:189-255) | `ctx->enabled = true` at bind (sprd_dsi.c:924), so the first encoder_enable is a no-op. Panel `prepare` runs via panel-bridge *before* encoder enable | Set `enabled=false`. Power DSI+PHY in `atomic_pre_enable` (or use `pre_enable_prev_first`) so panel init cmds have a link |
| Clocks/resets | `clk_ap_ahb_dsi_eb` + ap_ahb reset bit0 (section 4) | none | add |
| Compatible | `sprd,dsi-host` | `sprd,sharkl3-dsi-host` only (sprd_dsi.c:1026) | new compatible |

Expected DSI register values for this panel (vendor formulas, matching LIVE): 0x20=5, 0x24=0x000004B0, 0x28=0x0009000C, 0x2C=0x3B7 (951), 0x30=0x00C070E0, 0x34=0x780, 0x38=0x8F02, 0x40=6, 0x5C=7, 0x64=0x80, 0x74=1, 0x78=7, 0xA0=0x1C, 0xA4=3, 0xB4=3, 0xB8=1, 0xBC=0, 0xD0=0x387 (903). ratio_x1000 = 124625*1000/166158 = 750.

---

## 3. D-PHY PLL: mainline megacores_pll.c (sharkl3) vs V:dphy/pll/megacores_sharkl5.c

PHY test-interface access (TESTCLR/TESTCLK/TESTEN/DIN/DOUT through DSI 0xF0/0xF4) is the same in both (mainline sprd_dsi.c:163-210 vs V:dsi_ctrl_r1p0_ppi.c). The PHY bring-up sequence is also the same: rstz=0, shutdownz=0, clk_en=0, testclr 0-1-0, pll_config, timing_config, shutdownz=1, rstz=1, MIN_STOP_TIME=0x1C, clk_en=1, LANE_NUM=lanes-1, wait PHY_STATUS b1 (mainline sprd_dsi.c:743-769, V:dphy/sprd_dphy_api.c:89-115). Vendor additionally does SoC power/enable first (4.2).

### 3.1 Parameter calculation differences

| | mainline (sharkl3) | vendor sharkl5 |
|---|---|---|
| VCO band | 750 / 1100 / 1500 MHz (megacores_pll.c:25-27) | **1250 / 1800 / 2500 MHz** (megacores_sharkl5.c:217-219) |
| lpf_sel low band | 1 (:57) | **0** (:252) |
| cp_s | 0 (:75) | **2** (:270) |
| reg 0x0b | `out_sel \| ((kint<<4)&0xf)`: **bug, kint low nibble always 0** (:97) | `out_sel \| (kint&0xf)<<4` (:335-336) |
| extra regs | none | 0x02, 0x07, 0x0c, 0x0d written; **0x25 = mipi drive capability** (`sprd,mipi-drive-capability = 5`, live.dts dphy node) (:313-373) |
| write order | 03,04,06,08,09,0a,0b,0e,0f | 02,03,04,07,08,09,0a,0b,0c,0d,0e,0f, **06 last**, then 25 |
| hop/SSC | no | optional (kdelta/kstep), off by default |

Formula is the same (`FREQ = 26 MHz * (NINT + KINT/2^20) / out_sel`, refin=3, sdm_en=1, fdk_s=1, det_delay=1, div=0).

### 3.2 Concrete values for 997 MHz lane rate (freq = 997000 kHz)

Vendor sharkl5 (correct for this SoC): fvco = 1994 MHz (997<<1), out_sel = 2, vco_band = 1, lpf_sel = 0, NINT = 76, KINT = 725937 (0xB13B1); result = 996.99999 MHz.

```
0x02=E0  0x03=03  0x04=C8  0x07=00  0x08=0F  0x09=B1  0x0a=3B  0x0b=12
0x0c=00  0x0d=00  0x0e=10  0x0f=01  0x06=4C  0x25=05
```

Mainline as-is (wrong for sharkl5): fvco = 997 (outside the sharkl5 VCO range), out_sel = 1, vco_band = 0, lpf = 1, NINT = 38, KINT = 362968, giving `03=07 04=88 06=26 08=0E 09=58 0a=9D 0b=01 0e=10 0f=01`. The VCO would be asked to run at 997 MHz, below sharkl5's 1250 MHz floor, so the PLL likely won't lock.

### 3.3 Timing registers (same formulas, t_ui = 100 x 10 ps at 997 MHz)

Computed: REQUEST 23/23, PREPARE 16/16, ZERO clk 77 / data 40, TRAIL clk 30 / data 22, EXIT 23/23, CLKPOST 26.
Vendor writes the same register addresses as mainline (0x31.., 0x41.., 0x90.., 0xa0..; mainline megacores_pll.c:125-200) **except for these sharkl5 trims** (megacores_sharkl5.c:447-470):
- TRAIL: 0x34 = clk-1 (**29**), 0x44 = data-3 (**19**). Others are unchanged (0x54/64/74 = 22, 0x93 = 30, 0xa3.. = 22).
- EXIT: 0x46 = data-3 (**20**), 0x56/0x66/0x76 = data-1 (**22**). 0x36 = 23, 0x95/0xA5.. = 23.
- TA_GET 0x21 is only written if `sprd,dphy-taget-val` is set (not present in the live panel node).

---

## 4. SoC glue (sharkl5Pro): clocks, gates, resets, syscon

Syscon phandles resolved from live.dts: 0x26 = `syscon@20100000` (AP_AHB), 0x02 = `syscon@327e0000` (PMU_APB), 0x0b = `syscon@327d0000` (AON_APB), 0x96 = `syscon@323a0000` (ANLG_PHY_G1), 0x97 = `syscon@323e0000` (ANLG_PHY_GC). Clock providers: 0x07 = gc-pll (TWPLL taps), 0x1d = ap-clk @0x20200000, 0x25 = apahb-gate (syscon 0x20100000), 0x2b = g1-pll (syscon 0x323a0000), 0x29/0x2a = fixed "dphy-204m8"/"dphy-273m".

Sprd SC gates use set/clear aliases at +0x1000/+0x2000 of the syscon base.

### 4.1 DPU (V:sharkl5Pro/global_dpu.c)

| What | Register | Value | Source |
|---|---|---|---|
| dispc-eb (AHB gate, `clk_ap_ahb_disp_eb` = <&apahb_gate 1>) | 0x20100000 **bit1** (set 0x20101000) | 1 | global_dpu.c:349-357; V:sharkl5pro-clk.c:876; LIVE 0x20100000 = 0x83 |
| DPU soft reset (`syscons = <&ap_ahb 0x04 0x02>` "reset") | 0x20100004 **bit1** | pulse 1, 10 us, 0. Vendor first busy-waits GSP (`readl(gsp_base) & BIT2`) because GSP shares the 0x20300000 block | global_dpu.c:365-388; live.dts dpu node |
| QoS threshold (`syscons <&ap_ahb 0xbc 0xff>` "qos") | 0x201000BC [7:0] | `awqos-threshold \| arqos-threshold<<4` = 0x0F \| 0x0C<<4 = **0xCF** (LIVE 0x201000BC = 0x005566CF) | global_dpu.c:390-399 (`power(true)`); qos@1 live.dts:4777 |
| DPU core clock `clk_dpu_core` = <&ap_clk 23> = CLK_DISPC0 | mux 0x2020009C [2:0]: 0=153.6, 1=192, 2=256, 3=307.2, **4=384 MHz** | vendor always picks 384 MHz (`calc_dpu_core_clk` returns last entry, global_dpu.c:191-194) | V:sharkl5pro-clk.c:1007-1011; mainline ums512-clk.c:576-584 (same) |
| DPI clock `clk_dpu_dpi` = <&ap_clk 24> = CLK_DISPC0_DPI | comp clk 0x202000A0: mux [2:0], div [11:8]. Vendor parents: 0 twpll-96m, 1 128m, 2 153.6m, 3 192m, **4 dphy-204m8, 5 dphy-273m** | with `sprd,dpi-clk-div = 6`: parent = **dphy-273m (index 5)**, div 0 | global_dpu.c:96-107, 234-242; V:sharkl5pro-clk.c:1013-1018 |
| `dsi_div6clk_gate` = <&g1_pll 1> | ANLG_PHY_G1 0x323A0034 **bit2** (set alias 0x323A1034). sharkl5 regs header names 0x34 `DSI_ISO_SW` | must be on for the div6 path | V:sharkl5pro-clk.c:140-141 (`CLK_IGNORE_UNUSED`). Vendor DPU code only *gets* this clock and never enables it (global_dpu.c:135-186), so it relies on the bootloader |

Why DPI = PHY/6: 4 lanes x 997 Mbit/s / 24 bpp = 166.17 MHz = 997/6, which matches the panel pclk of 166.159 MHz. The "dphy-273m"/"dphy-204m8" entries in DT are fixed-clock placeholders (live.dts:4597-4612). The real source is the D-PHY PLL /6 (div6) or /8 (div8). Consequence: **the DPI clock only exists once the D-PHY PLL is locked**. Vendor r6p0 has an explicit "dpu resume after dsi resume on div6" workaround (V:sprd_dsi.c:243); for r4p0 the DPU is started (`run`) only after the PHY is up.

**Mainline ums512-clk gaps:**
- `dispc0_dpi_parents` has only 4 parents (ums512-clk.c:586-593). You need to add `dphy-204m8` and `dphy-273m`, or write mux = 5 directly.
- No `sprd,ums512-g1-pll` provider at all (only g0/g2/g3/gc, ums512-clk.c:2141-2149), so there is no `dsi_div6clk_gate`.
- `dsi-eb`/`dispc-eb` lack `CLK_IGNORE_UNUSED` (ums512-clk.c:405-408); vendor has it (V:sharkl5pro-clk.c:874-877).

### 4.2 DSI (V:sharkl5Pro/global_dsi.c)

| What | Register | Value |
|---|---|---|
| dsi-eb (`clk_ap_ahb_dsi_eb` = <&apahb_gate 0>) | 0x20100000 **bit0** (set 0x20101000) | 1 (global_dsi.c:60-66) |
| DSI soft reset (`syscons <&ap_ahb 0x04 0x01>`) | 0x20100004 **bit0** | pulse 1, 10 us, 0 (global_dsi.c:80-90) |
| DSI irqs | GIC SPI 30, 31 (level high) | optional |

### 4.3 D-PHY (V:sharkl5Pro/global_dphy.c), node `dphy` `syscons = <&ap_ahb 0x40 0x03>, <&pmu 0x35c 0x08>`

| What | Register | Value |
|---|---|---|
| "power": PMU_APB `ANALOG_PHY_PD_CFG` (name from sprd,sharkl5-regs.h:1047) | 0x327E035C **bit3** | **clear** to power on, then udelay(100) (global_dphy.c:92-110); set to power down. LIVE 0x327E035C = 0 |
| "enable": AP_AHB `MISC_CKG_EN` (0x40) | 0x20100040 **bits[1:0]** | set both (global_dphy.c:63-69). LIVE = 0x3. Exact bit names are UNCERTAIN (likely DPHY ref/cfg clock enables) |
| drive strength | PHY test reg 0x25 | 0x05 (section 3) |

Vendor resume order: DSI glb enable, reset, DSI init + video cfg, PHY power (PMU), PHY enable (MISC_CKG), PHY PLL program/lock (V:sprd_dsi.c:50-71, V:sprd_dphy.c:130-167).

### 4.4 Full ordered bring-up recipe (what a mainline driver must do, physical addresses)

1. 0x20101000 = BIT0|BIT1 (dsi-eb, dispc-eb on).
2. 0x201000BC[7:0] = 0xCF.
3. 0x2020009C[2:0] = 4 (384 MHz; or 3 = 307.2 MHz, see 5.1).
4. (optional resets) 0x20100004 bit0 (DSI) and bit1 (DPU) pulse.
5. 0x327E035C bit3 = 0; udelay(100). 0x20100040 |= 0x3.
6. DSI init (section 2 values, cmd mode, 0x04=1).
7. PHY: PLL regs (3.2), timings (3.3), lock on DSI 0x9C b1.
8. 0x323A1034 = BIT2 (div6 gate); 0x202000A0 = mux 5, div 0.
9. DPU init/layer (1.3).
10. Panel init commands in LP (0x38 b15=1 / 0x68 LP bits).
11. DSI 0x18 = 0 (video), soft reset pulse 0x04, 0x74 = 1.
12. DPU 0x04 |= RUN.

---

## 5. Other things that will bite

1. **DPU DVFS / apsys-dvfs @0x71700000** (`sprd,hwdvfs-apsys-sharkl5pro`, live.dts:1877; `dpu-dvfs` node live.dts:7361: `hw-dfs-en = 0`, work-index-def 4, OPPs 153.6/192/256/307.2 MHz @ 700 mV and **384 MHz @ 750 mV**). The vendor DVFS driver programs `dispc_index*_map` / `dispc_dvfs_index_cfg` in that block (V:drivers/devfreq/apsys/dpu/dpu_dvfs_sharkl5pro.c:29-160), and `ap_dvfs_cgm_cfg_dbg & 7` reports the effective DPU clock. UNCERTAIN whether the apsys DVFS block overrides the 0x2020009C mux. Mainline has no driver, so the safest bring-up is to leave the bootloader's DPU clock alone, or use <= 307.2 MHz so 700 mV suffices. 1200x1920@60 is about 140 Mpix/s, and one layer is fine at 256 MHz.
2. **`clk_disable_unused`**: see 0.4. Also the DSI/DPU have no power-domain in the vendor DT. The AP domain is always on.
3. **First-boot assumptions**: both vendor (`is_enabled`, V:sprd_dsi.c:171; no reset when not stopped, V:sprd_dpu.c:1002) and mainline (`enabled = true`, sprd_dsi.c:924) assume a bootloader-lit pipe. If you boot via kexec from the vendor kernel, also consider the trusty firewall (1.2.10) and IOMMU state (1.4).
4. **GSP shares the DPU register block**: `gsp@20300000` (size 0x2000) and the DPU (0x1000) overlap and share the reset bit. Don't enable a GSP driver, and don't pulse the DPU reset while GSP could be busy (vendor waits on GSP status b2, global_dpu.c:371-375).
5. **Cache coherency**: the vendor DPU node is `dma-coherent`. UNCERTAIN whether scanout reads snoop. Use write-combined DMA buffers (drm_gem_dma default) and don't add `dma-coherent` unless verified.
6. **Underflow risk**: vendor warns when vsync+vbp < 32 lines (dpu_r4p0.c:1563-1565). This panel has 40, which is OK.
7. **Enhancement LUT side effects**: vendor reloads the SLP LUT on every init (dpu_r4p0.c:2205-2210) even if SLP is disabled. Harmless to skip when ENHANCE_CFG = 0.
8. **Panel driver**: must set `lanes = 4`, `format = RGB888`, `mode_flags = VIDEO | VIDEO_BURST` (continuous clock), `hs_rate = 997000` (kHz per mainline math), and `lp_rate = 20000`. It must send init cmds as DCS long writes (`sprd,use-dcs-write`) while the link is in LP command mode.
9. **Binding/DT**: new compatibles plus clock lists. Mainline dpu binding allows only 2 clocks; you need core mux, dpi mux, parents, disp_eb, and the div6 gate. DSI needs dsi_eb plus syscon resets/PHY power. Mainline DSI has no separate PHY node; the vendor `dphy` node shares reg 0x20400000.

## 6. Open questions / verify on hardware

- IOMMU VERSION (0x20300800) and VAU_CFG (0x20300804) live values. The dump stops at 0x7F0; extend it to 0x8B0.
- DPU_CTRL (0x004) reads 0 while scanning out: RUN is probably self-clearing or write-only status. Don't use it as "is running".
- Exact meaning of DPU_CFG2 = 0x14002 and of AP_AHB 0x40 bits[1:0].
- Whether the apsys DVFS controls the dispc0 mux.
- Whether 0x323A0034 has other bits (an ISO switch?) that need setting. The vendor clk driver defines `CLK_DSI_ISO_SW_EN` index 0 but never instantiates it.
