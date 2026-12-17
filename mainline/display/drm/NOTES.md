# Tab A8 display: real DRM/KMS (Linux 7.3.9), compile-only so far

Status (Dec 17): the patch applies cleanly to ~/code/mainline at HEAD 8ec0f54e and builds with
`W=1` with 0 warnings (sprd_drm objects plus panel-gta8-hx83102e.o). The DT snippet appended to
ums512-gta8-test.dts compiles with dtc and adds no new warnings. Nothing has been run on the
tablet yet.

## Path chosen: (a), extend mainline drivers/gpu/drm/sprd

PORT-DIFF.md showed that the DSI host register map is identical and the DPU r4p0 layer and
interrupt map matches r2p0, so the differences are behavioural only. They are handled with
per-SoC match data instead of a fork:

| File | Change |
|---|---|
| sprd_ums512_glue.{c,h} (new) | **The one function** `sprd_ums512_glue(glue, step)` with all direct SoC register writes: DPU_ON (dispc-eb, QoS 0xcf, dispc0 core 307.2 MHz, DPU reset), DSI_ON (dsi-eb, DSI reset, PMU 0x35c bit3 clear, AHB 0x40 \|= 3), DPI_CLK (0x202000a0 = 6), DSI_OFF. Register windows come from extra `reg-names` ("ap-ahb", "ap-clk", "pmu"). They are ioremapped but not requested. To swap in clk/reset/phy APIs later, change only this file. |
| sprd_dpu.{c,h} | `sprd,ums512-dpu` -> `sprd_dpu_soc{r4p0, 4 planes, cfg1 0x0044aadc, glue}`. r4p0 init: no r2p0 MMU writes. Instead IOMMU-VAU 0x804 = 0x12 (off + VA-out-of-range bypass = physical scanout), CFG1 QoS, CFG2/ENHANCE/WB = 0, all 8 layers cleared, INT_CLR 0xffff, DPI_CTRL halt **set** + no ext TE, INT_EN without TE. The glue runs in `mode_set_nofb` (and at bind so registers are reachable). |
| sprd_dsi.{c,h} | `sprd,ums512-dsi-host` -> `sprd_dsi_soc{r1p0, sharkl5 PHY, glue, ns times}`. r1p0: VID_MODE_CFG 0x8f02 (LP in the vertical porches only + lp_cmd_en b15), 0x64 = 0x80, CMD_MODE_CFG 0x010f7f00 (all commands in LP), no write of bit2 to 0x74. **The DSI and D-PHY come up in encoder `mode_set`**, which runs before the panel's prepare, so the init commands have a link. The first enable is a real enable (`enabled=false`). Disable runs dpu stop, PHY fini, DSI fini, then glue OFF. Also fixed: (1) `wr_pkt` sends long packet types (0x39 with 1-2 bytes) as long packets. This is the test-47 bug, and it is in mainline too. (2) After the header write, `wr_pkt` waits for the command FIFO to empty, and `rd_pkt` waits for it instead of failing at once (r1p0 only). (3) The FRAME_BTA_ACK shift is fixed. (4) Lane rates are accepted in Hz (the DRM convention) or kHz, and lp_rate defaults to 20 MHz. |
| megacores_pll.c | sharkl5 PLL: VCO 1250-2500 MHz, cp_s 2, lpf 0, KINT nibble fix, extra regs 0x02/07/0c/0d, 0x06 written last, 0x25 drive = 5. Timing trims: 0x34 -1, 0x44 -3, 0x46 -3, 0x56/66/76 -1. The pll struct is memset on every enable (mainline kept a stale fvco). |
| sprd_drm.c | 32-bit DMA mask, `aperture_remove_all_conflicting_devices()` before register (simpledrm handover), `drm_client_setup()` (fbdev/fbcon on the real driver), DRM_FBDEV_DMA_DRIVER_OPS. Kconfig selects DRM_CLIENT_SELECTION. |
| panel/panel-gta8-hx83102e.c (+ -init.h) | Finished drm_panel from the draft: 4 lanes, RGB888, burst video, LPM, hs_rate 997 MHz, lp_rate 20 MHz, fixed 1200x1920 mode. prepare = avdd, 3 ms, avee, 13 ms, reset 1/5/0/5/1/60, 58 init commands, power-mode read. disable = display off + sleep in (link still up). unprepare = GPIOs only. Backlight device: RAW, max 4095, default 0x0676, DCS 0x51 12-bit (sent by `drm_panel_enable` through backlight_enable). `exact_types=1` (module param, default) sends each command with the vendor packet type, as proven on hardware; `exact_types=0` uses the standard `mipi_dsi_dcs_write_buffer()`. Kconfig DRM_PANEL_GTA8_HX83102E. |

Files here: `src/` (full edited files = the b side), `0001-drm-sprd-ums512-gta8.patch` (made from
src/ by `mkpatch.sh` against HEAD), `ml-add-drm.sh` (idempotent apply; the UNDO line is in its
header), `dt-snippet.dtsi`, `config.fragment`, `compile-check.sh` (+ `compile-check.log`). It is
NOT hooked into ml-build.sh.

## Hardware sequence: bring-up step -> where it lives now

DRM commit order (`drm_atomic_helper_commit_tail_rpm`): crtc `mode_set_nofb` -> encoder `mode_set` ->
crtc `atomic_enable` -> bridge pre_enable (= panel prepare) -> encoder `enable` -> bridge enable
(= panel enable/backlight) -> planes + `atomic_flush`.

| gta8-disp.c step | New home |
|---|---|
| 1-4 ahb gates, QoS, dispc core 307.2 MHz, DPU reset | glue DPU_ON <- `sprd_crtc_mode_set_nofb` (also at DPU bind) |
| 1, 4-5 dsi-eb, DSI reset, PHY power + enable | glue DSI_ON <- `sprd_dsi_power_on` <- encoder `mode_set` |
| IOMMU 0x804 = 0x12 | `sprd_dpu_init_r4p0` (crtc atomic_enable) |
| 6 DSI init (live values) | `sprd_dsi_init` + `sprd_dsi_dpi_video` (mainline math gives the live values exactly, see below) |
| 7 D-PHY PLL + timings + lock | `sprd_dphy_init` -> `dphy_pll_config`/`dphy_timing_config` (sharkl5) |
| 8 pixel clock 0xa0 = 6 | glue DPI_CLK, right after PHY lock |
| 9 DPU init, panel/blend size, timings | `sprd_dpi_init` (mode_set_nofb) + `sprd_dpu_init_r4p0` (atomic_enable) |
| 9 layer 0 = framebuffer | plane atomic_update (the GEM DMA buffer, no longer 0x9e000000), latched by REG_UPDATE in atomic_flush |
| 10 panel power/reset + 58 cmds in LP + DCS 0x0A read | `gta8_prepare` |
| 11 video mode, soft reset, HS clock; 12 DPU run | `sprd_dsi_encoder_enable` (r1p0 branch) |
| backlight DCS 0x51 | `gta8_bl_update` via `drm_panel_enable` |

I checked the mainline formulas against the live/bring-up register values for this mode (997000 kHz, 166159 kHz pclk).
0x20=5, 0x24=0x4b0, 0x28=0x0009000c, 0x2c=0x3b7, 0x30=0x00c070e0, 0x34=0x780, 0x38=0x8f02, 0x40=6,
0x44/0x48=0x3101 (16-bit truncation as live), 0x5c=7, 0xa8=0x0004000f, 0xac=0x000f003e, 0xb0=0xff4,
0xd0=0x387. PLL 02=e0 03=03 04=c8 07=00 08=0f 09=b1 0a=3b 0b=12 0c=00 0d=00 0e=10 0f=01 06=4c 25=05.
Timings REQ 23, PREP 16/16, ZERO 77/40, TRAIL 30/22 (-1/-3 trims), EXIT 23 (trims), CLKPOST 26.
All match gta8-disp.c. The 0xa8/0xac/0xb0 match comes from choosing the ums512 ns values
(data 120/497, clk 32/120, max_rd 32770).

## To test (one jump)

1. `bash scripts/mainline/display/drm/ml-add-drm.sh` and merge `config.fragment`. Append `dt-snippet.dtsi`
   to the test dts (in ml-make-dts.sh, after the old display block). Its `/delete-node/ gta8-disp` removes the
   first-stage driver's node, so gta8-disp.c can stay built in and simply never probes.
   Add `cma=128M` to bootargs if CMA_SIZE_MBYTES isn't raised.
2. Expected dmesg, in order:
   - `simpledrm ... on minor 0` (logo/console as today)
   - `sprd-drm-drv display-subsystem: bound 20300000.dpu` / `bound 20400000.dsi`
   - `[drm] dsi: d-phy locked at 997000 kHz/lane, 4 lanes`
   - `panel-gta8-hx83102e 20400000.dsi.0: sent 58 init commands` and `power mode 0x9d (ret 0 ...)`
   - `[drm] Initialized sprd 1.0.0 for display-subsystem on minor N`, then an `fb0: ... frame buffer device` line from the sprd fbdev client
   - none of: `dpu wait for reg update done time out`, `dphy pll can not be locked`, `dpu underflow`
3. Checks over ml-shell: `cat /sys/class/drm/card*-DSI-1/status` (connected), `cat /sys/class/drm/card*-DSI-1/modes`
   (1200x1920), `ls /sys/class/backlight/` then `echo 4000 > .../brightness` (does it get brighter?).
   touchpaint on /dev/fb0 should draw as before. modetest (libdrm tests, static build needed):
   `modetest -M sprd -c` then `modetest -M sprd -s <conn>@<crtc>:1200x1920 -v` (page flips, fps ~60).
   Register cross-check with the old values: DSI 0x38 = 0x8f02, 0x9c lanes busy, DPU 0x40 = 0x35.

## Risks (most likely first)

1. **DPU interrupt (GIC SPI 27) never tested.** Each flip waits for UPDATE_DONE (500 ms timeout). If the IRQ
   number/trigger is wrong, every commit takes 500 ms and logs "reg update done time out". The bring-up polled.
2. **Reset at bind/mode_set** drops the bootloader picture (simpledrm buffer) until the first modeset finishes.
   That is expected, but the screen stays black if anything in the chain fails. Logs are still over USB.
3. **CMA**: 32 MiB today. fbdev needs ~18 MiB (overalloc 100%), and any second buffer can fail -> raise to 128 MiB.
   Buffers must be < 4 GiB physical (IOMMU bypassed). The 32-bit DMA mask on display-subsystem enforces this.
4. **Video-mode LP commands** (backlight, display off) depend on lp_cmd_en + 0x64. The bring-up only sent one
   such command (0x51), with that result never seen by eye.
5. **exact_types bypasses the mipi core** (host->ops->transfer directly). If a later DRM core change needs it,
   use `exact_types=0` (standard DCS short/long by length). HX83102 parts normally accept that.
6. **Disable/re-enable** (DPMS off/on, `modetest` exit) is untested: dpu stop waits for the DONE irq,
   then PHY power off, then a full re-init in mode_set. The bring-up never did a second enable.
7. **Glue writes 0x2020009c/0xa0 and PMU 0x35c** behind the back of ums512-clk and the PMU syscon. Fine while
   nothing else touches them. If ums512-clk ever registers dispc0 clocks, it could reparent them. `clk_ignore_unused`
   is still required (dsi-eb/dispc-eb are unclaimed).
8. **GSP shares 0x20300000 and the DPU reset bit**: never enable a GSP driver alongside this.
9. Panel GPIOs use GPIOD_ASIS and keep their current state at probe. The bring-up used OUT_LOW. Prepare drives
   them fully either way.
10. Not upstream-ready: the binding YAMLs are not updated for the new compatibles and reg-names, and the glue should
    become clk/reset/phy providers. For upstream the panel belongs in panel-himax-hx83102.c.
