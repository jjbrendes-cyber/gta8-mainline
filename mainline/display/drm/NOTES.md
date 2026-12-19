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

## Test 69 (Dec 17 10:26, DISP=drm): no sprd DRM card - cause and fix (PC-only)

Seen: sprd-drm-drv, sprd-dpu-drv and sprd-dsi-drv all bound, devices_deferred empty, panel backlight
registered, but no sprd card, and no sprd/dpu/dsi/panel line in dmesg. Backlight sysfs writes changed the
current by 0 mA. Touch firmware upload failed with -5.

**Cause: the component master could never complete its match.** `drm_of_component_probe()` adds the node
that `ports` points at as the CRTC match. In our DT (and in the sprd binding) that is the DPU's `port` node,
not the DPU device node. The match used `component_compare_of`, which needs `dev->of_node == data`, so the
DPU component never matched, the aggregate never completed, and `sprd_drm_bind` never ran. There is no error
for this, which is why dmesg was silent. The platform drivers still show as "bound", because
`component_master_add_with_match` and `component_add` succeed. Mainline sprd has the same bug. It has no
in-tree DTS user, so nobody hit it.

What follows from that:
- The panel probed and attached (DSI `component_add` ran on host attach), but `drm_panel_prepare` never
  ran, so the panel was never powered, reset or given its init commands. `gta8_bl_update` returns early
  while `ctx->on` is false, which explains the 0 mA.
- The touch upload failed with -5 because the TDDI panel half was never powered or released from reset.
  If touch probes before the first modeset it can still fail once DRM works, because touch then probes
  before panel prepare. Watch the order of these lines.

Fix (sprd_drm.c): `sprd_drm_compare_of()` matches the device node itself, a `port` node against its
parent, or an `endpoint` node against its grandparent. The DSI is still matched by its device node, through
the remote-endpoint walk.

Logging added (all `dev_info`/`drm_info`, every error path `dev_err` with the code). Expected order:
1. `sprd-drm: ports[0] = /dpu@20300000/port (owner /dpu@20300000)`, then `component master added`
2. `dpu: probed, component added` and `dsi: probed, DSI host registered`
3. `panel-gta8-hx83102e ...: probed, attached to DSI host (gpios ...)`, then
   `dsi: host attach ...: 4 lanes ... hs 997000 kHz` and `dsi: component added`
4. `sprd-drm: component match /dpu@20300000/port -> 20300000.dpu` (NEW: this line never appeared before)
   and `... /dsi@20400000 -> 20400000.dsi`
5. `sprd-drm: master bind start`, `dpu: component bind start/done`, `dpu: context ready, irq N`,
   `dsi: possible crtcs 0x00000001`, `dsi: panel bridge attached`, `dsi: component bind done`,
   `all components bound (1 crtc, 1 encoder, 1 connector)`
6. `firmware framebuffers (simpledrm) removed`, `registered DRM minor N`, `master bind done`
7. First modeset (from fbdev): `dpu: mode_set_nofb 1200x1920`, `dsi: encoder mode_set`, `dsi: d-phy locked`,
   `dpu: crtc atomic_enable`, panel `prepare: power + reset`, `sent 58 init commands`, `power mode 0x9d`,
   `dsi: encoder enable done`, `backlight DCS 0x51 = ... sent`

Where it stops tells you what is next. No line 4 means a match problem; check
/sys/kernel/debug/device_component/display-subsystem (needs debugfs). Line 5 with an error code means bind.
No line 7 means fbdev or client setup. `backlight ... stored, panel not prepared yet` on a sysfs write
means the modeset never reached panel prepare.

Other changes: ml-add-drm.sh now recovers when an older version of this patch is applied (it resets the
patch's files to HEAD and applies again). It is still idempotent. Note: ml-build.sh's non-drm branch removes
the patch with `apply -R` of the current patch, so a tree that still holds the OLD version must be reset by
running a DISP=drm build once, or by `git checkout` of drivers/gpu/drm/{sprd,panel}.
New drm-compile-scratch.sh regenerates the patch from src/ (mkpatch.sh) and compile-checks it in
~/ml-drm-scratch (git archive copy). ~/code/mainline is only read. Result Dec 17: patch 14 files,
1848 lines, applies to ~/code/mainline (`--check`), W=1, MAKE_RC=0, 0 errors, 0 warnings.

## Test 71: the match works, DPU bind fails -22 (drmm vs .destroy)

Test 71: `component match /dpu@20300000/port -> 20300000.dpu`, then a WARN in `__drmm_universal_plane_alloc`
(`funcs->destroy` set), `planes init failed: -22`, `component_bind_all failed -22`. The DSI `component_add`
returned that error from the panel's `mipi_dsi_attach`, so the panel probe failed too.
Mainline sprd mixes drmm allocators with manual `.destroy` callbacks. Fixed:
- plane funcs and CRTC funcs: `.destroy` removed (`drmm_universal_plane_alloc` / `drmm_crtc_alloc_with_planes`
  reject it)
- encoder: `drm_encoder_init` + `.destroy = drm_encoder_cleanup` -> `drmm_encoder_init` with no `.destroy`
- `sprd_dsi_unbind`: dropped `drm_of_panel_bridge_remove()` (the bridge is from `devm_drm_of_get_bridge`) and
  `drm_encoder_cleanup()` (now drmm). Both would have run twice.
devm resources taken in bind (irq, ioremaps, panel bridge) are fine: the component core opens a devres
group per component bind and releases it on unbind or failure.
Compile (scratch): 14 files, 1902 lines, W=1, 0 errors, 0 warnings; `git apply --check` on ~/code/mainline OK.
Expected next: `dpu: component bind done`, then the line-5..7 sequence above.

## Test 73: pipeline up, then CPU0 stuck in irq/softirq (DPU irq storm suspected)

Test 73: the whole pipeline came up in 0.35 s (panel 0x9d, backlight sent, fb0 sprddrmfb). Then no log
after 1.3 s, and rcu stalls on CPU0 in softirq until the 600 s failsafe.
Register layout checked against vendor dpu_r4p0.c dpu_isr(): DPU INT_EN/CLR/STS/RAW 0x1E0-0x1EC and
bits 0-5 match. The ISR was not wrong for those. **What was missing:** the IOMMU-VAU interrupts (MMU_INT
EN/CLR/STS 0x8A0/0x8A4/0x8A8) share the DPU irq line, and the vendor ISR clears them. The live
vendor kernel leaves MMU_INT_EN = 0xff (display-live-regs.txt). Our VAU runs in VA-out-of-range bypass,
so every fetch can raise VAOR. Nobody cleared it, so it stayed asserted on a level irq: the storm. The
cause is still not proven on hardware.
Changes:
- `sprd_dpu.irq_off` (bootarg, **default 1**): the irq is not requested, all DPU and MMU ints are masked,
  update-done and stop-done are polled on INT_RAW (raw latches with INT_EN = 0, as in gta8-disp), there is
  no drm_vblank_init, so commits are no_vblank, and the flip event is sent from atomic_flush.
- The MMU ints are always masked and cleared: at bind (the old values are logged), in init_r4p0, and in
  the ISR (clear + mask whatever fires).
- Storm guard (irq mode): more than 10000 irqs in 1 s -> logs `IRQ STORM ... int_en/sts/raw mmu_en/mmu_sts`,
  masks everything, then disable_irq_nosync and switches to polling.
Lines to look for: `dpu: old mmu_int_en 0x.. mmu_sts 0x.. int_raw 0x..` (0xff here supports the theory),
`irq_off=1: irq 17 NOT requested`, `no vblank support`, `crtc atomic_enable (polled, no irq)`. Expect none of
`dpu poll for ... time out`. Then the A/B test is `sprd_dpu.irq_off=0`: either it stays healthy (MMU clear
fixed it) or `IRQ STORM` prints the guilty bits.
Compile (scratch): patch 14 files, 2099 lines, W=1, 0 errors, 0 warnings; applies to ~/code/mainline.

## Test 77: still stormed with the DPU irq off -> not the DPU. irqtop diagnostic added

The DSI is NOT the source either: mainline sprd_dsi (and our version) never calls request_irq for
GIC SPI 30/31. An irq that was never requested stays disabled at the GIC and cannot storm.
`sprd_dsi_init()` already writes both controller mask registers to all-1s. So an `irq_off` param
would do nothing. Added only a bind log line (`dsi: no DSI irq requested (by design)`).
No register access at bind, because dsi-eb may still be gated there.
Prime suspect now: the touch controller. HX83102E is TDDI, so the panel reset in `gta8_prepare`
(first modeset, ~1.2 s) also resets the touch core. Its firmware is wiped (zero-flash), and its EIC
level irq can stay asserted while the gta8-himax handler can't clear it. In the bring-up build the
panel init ran before touch probed. Here touch probes first, then gets reset. The other candidate is
the EIC/GPIO parent irq (test 23 had a storm in sprd_eic_irq_handler).
New: `scripts/mainline/ml-add-irqtop.sh` (hooked into ml-build.sh after failsafe) -> drivers/misc/gta8-irqtop.c.
It starts at arch_initcall and runs a delayed work on CPU1. At 5, 10 ... 30 s it logs
`gta8-irqtop: #N irq I hwirq H chip C name X count T (+D/5s)` (top 5 by delta). Bootargs
`gta8_irqtop.runs=` and `.period=` control it. Compiled in scratch: 0 errors, 0 warnings.
Note: ~/code/mainline currently holds an OLDER version of this patch. The new one does not
`--check` there directly. ml-add-drm.sh's reset-and-reapply path handles that.

## Test 78: no irq storm; CPU0 stuck in softirq, init never starts

irqtop: only arch_timer (~500/s), no SPI. RCU reports "softirq=76/78" on CPU0. That pair is RCU's
snapshot/count of RCU_SOFTIRQ, so RCU's own softirq hardly ran. CPU0 seems stuck in one long softirq
handler, or crawling, not re-raising softirqs.
Audit of the DRM patch and mainline sprd: nothing arms a timer, hrtimer, tasklet or work in the irq_off
path. The only sleeps are readl_poll_timeout (50 us, 500 ms cap, process context) in the commit,
plus udelay/msleep in DSI/panel. With no drm_vblank_init there is no vblank timer, and the helpers
fake the vblank events. kms poll: the panel connector has no `polled` flags, so no poll work runs.
No change was needed.
gta8-irqtop now also logs, every sample: CPU0 per-softirq counts with deltas, CPU0's next hard and
soft hrtimer callbacks (%ps) and how soon they fire, and CPU0's current task. While init has not
started it also logs pid 1's stack once (where the boot thread waits) and an all-CPU backtrace once.
New `gta8_irqtop.panic_secs=N`: panics if init hasn't started by N s.
`panic_on_rcu_stall`: in 7.3 it is only a sysctl (static, kernel/rcu/tree_stall.h), with no bootarg of
its own. The `sysctl.kernel.panic_on_rcu_stall=1` form is applied by do_sysctl_args() in kernel_init
after all initcalls, right before init runs. Init never ran here, so it never took effect. Use
`gta8_irqtop.panic_secs=40 panic=1` instead. panic=1 -> emergency_restart -> failsafe restart handler.

## Test 79: pid 1 asleep in dpu_poll_raw (usleep never woke) during fbcon takeover

Vendor dpu_r4p0 flip/run matches ours: DPI mode sets DPU_CTRL bit2 (REG_UPDATE), and only when the DPU
is running (!is_stopped). It then waits for INT bit4 UPDATE_DONE, and the ISR sees it because INT_EN has
it. Stop = CTRL bit1, wait bit0 DONE. Run = CTRL bit0. Same bits, same conditions.
Fix:
- dpu_poll_raw is a busy-wait now: readl_poll_timeout_atomic, 10 us steps, at most 50 ms, polls
  RAW|STS. On timeout it logs once per bit, `dpu: poll timeout (...) bit raw sts en ctrl, continuing`,
  and goes on. The first success is logged once (`dpu: poll ok`).
- Polled mode now sets INT_EN = DONE|UPDATE_DONE, in case RAW only latches enabled sources (vendor
  always has them enabled). The irq is still not requested, so the line stays masked at the GIC.
Why usleep never woke: unproven. ums512.dtsi's only idle state CORE_PD has `local-timer-stop`, and
the DT has no SoC broadcast timer, so wakeups depend on the hrtimer broadcast. A lost CPU0 timer
wakeup after PSCI CORE_PD (post-kexec firmware state?) fits "arch_timer ~7/s, all idle".
irqtop now logs arch_timer counts per CPU. Quick A/B: bootarg `cpuidle.off=1`. If the hang goes away,
it's the idle state or the broadcast setup, not the DPU.
Compile (scratch): 0 errors, 0 warnings.

## Tests 80/82: poll OK, but CPUs 0/5/7 stop taking ticks (cpuidle.off=1 too)

Every SoC register write in the DRM path, compared with gta8-disp.c: same registers, same values
(AP_AHB 0x1000 set dsi|dispc, 0xbc QoS 0xcf, 0x4 resets, 0x40 |= 3; AP_CLK 0x9c = 3, 0xa0 = 6;
PMU 0x35c bit3; DPU 0x804 = 0x12, CFG1 0x0044aadc). No GIC, AON or CPU-cluster register is touched,
and nothing calls stop_machine or holds irqs off for long.
What differs is the DPU's behaviour after RUN: gta8-disp scans out the reserved 0x9e000000
logo buffer once, with no further register updates. DRM scans out a CMA/GEM buffer (CMA 128 MB) and
does REG_UPDATE flips. Prime suspect: the scanout itself, i.e. DDR traffic, address or QoS. A bad
address (truncated above 4 GiB) or a starving QoS would hit the interconnect, not one register write.
New A/B bootargs: `sprd_dpu.no_run=1` (never set RUN, no scanout) and `sprd_dpu.no_qos=1` (skip AP_AHB
0xbc + CFG1). New log line, once: `dpu: layer 0 plane 0 scanout dma 0x...`, which flags "ABOVE 4 GiB" if
truncated. Also `dpu: run (scanout starts)`.
irqtop now logs, per CPU: idle, current task, IPIs, timer irqs. It also lists cpuhp/N, ksoftirqd/N
and migration/N threads that are not sleeping. cpuhp per-CPU state is static in kernel/cpu.c, so it
can't be read.
Compile (scratch): 0 errors, 0 warnings.
