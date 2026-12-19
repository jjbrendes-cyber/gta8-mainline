# USB host on mainline: status (Dec 18 2026, compile-only, not run on the tablet yet)

Goal: Jake's USB-C hub with the keyboard dongle works on mainline. Plan and research: `USB-HOST.md`.

## What was built
Build: `USBHOST=1 CHG=1 NOWIFI=1 MLOUT=<dir> bash ml-build.sh` -> ML_BUILD_OK (Dec 18 06:55, Image 75.4 MB, dtb 23 KB, no new warnings; ml-make-dts.sh added vbus-supply = <&chg_otg_vbus> and dtc resolved it; the dtb itself was not re-read because WSL /tmp was wiped).
Default build (no switches) -> ML_BUILD_OK (06:59): CONFIG_USB off, musb GADGET, charger file and musb_host.c back to pristine.
The default-build gta8_musb.c preprocesses to exactly the old code (only the __LINE__ inside the initcall symbol name differs).
Note: MLOUT=/tmp/... inside WSL is wiped when the distro stops; for a real test build use the default push/ or a scratchpad MLOUT.

| Piece | File | What |
|---|---|---|
| Build switch | `ml-build.sh` | `USBHOST=1`: CONFIG_USB, USB_HID, HID_GENERIC, INPUT_EVDEV, USB_ANNOUNCE_NEW_DEVICES, musb DUAL_ROLE (hub support is in usbcore). Without it: musb GADGET, CONFIG_USB off (as before). |
| DT | `ml-make-dts.sh` | `USBHOST=1` + `CHG=1`: `vbus-supply = <&chg_otg_vbus>` on usb@5fff0000. |
| musb core hooks | `ml-add-usb.sh` | Only with USBHOST=1: `ops.host_rx_start` (called in musb_ep_program just before REQPKT; returns the RXCSR DMA bits), `ops.host_rx_abort` (musb_cleanup_urb, i.e. URB unlink / unplug), `musb_host_rx_dma_done()` (finishes the URB from our DMA irq). The script now restores the core files from git each run, so switching USBHOST on/off is clean. |
| Glue | `ml-usb/gta8_musb.c` | Host code only compiled in DUAL_ROLE builds, and only active with `gta8_musb.mode=host`: PHY host bits, SESSION + HOST_FORCE_EN, host FIFO table, OTG boost via the regulator, host IN through Unisoc DMA (logs the first 64 received packets as hex), isr filter for RX irqs on DMA-owned eps. |
| Charger | `charger/ml-add-charger.sh` step 6 | OTG boost behind `sgm41542_charger.gta8_otg=1`. |
| init | `mlinit/init.sh` | With `gta8_musb.mode=host` on the cmdline: every 10 s logs VBUS (ADC ch14), charger status, the USB devices seen; logs each new input device, and every key event as hex ("key /dev/input/eventN ..."). |

### Host-mode details (glue)
- PHY (vendor `phy-sprd-sharkl5.c` sprd_hostphy_set): aon 0x208 bit 3 (IDDIG) = 0; anlg_g2 0x74 |= 0x6; 0x60 |= 0x18; 0x58[15:0] = 0x200. VBUS-valid stays forced, as in gadget mode.
- Controller (vendor `musb_sprd.c` sprd_musb_enable): DEVCTL |= SESSION, then OTG_EXT_CSR 0x34b |= HOST_FORCE_EN 0x01 | TX_CMPL_MODE 0x40 (multipoint). Note: TX_CMPL_MODE is 0x40 in the vendor header, not 0x02 as USB-HOST.md says.
- musb runs as `MUSB_HOST`, 500 mA root budget, FIFO: eps 1-8 512 B, 9-15 64 B, both directions, single-buffered.
- Host IN: one 16-byte DMA node per URB (<= 0xfffc bytes), channel = RX ep + 15, same recipe as the proven gadget RX. AUTOREQ only when the URB is longer than one packet. Buffers: the HCD's DMA address when it mapped the URB, otherwise mapped by the glue. Isochronous and scatter-gather URBs fall back to PIO (they would read zeros, not needed for hub/keyboard).

## Charger writes (the only ones, and only with `sgm41542_charger.gta8_otg=1`)
Vendor file: `~/code/kernel-gta8/drivers/power/supply/sgm4154x_charger.c`.
1. REG05 bits 5:4 (WATCHDOG) = 00, only if they are not 00 already. Why: a chip watchdog timeout resets REG01 OTG_CONFIG to 0, and nothing feeds the watchdog on mainline. Vendor: lines 925-926 (`sgm4154x_update_bits(info, SGM4154X_REG_05, REG05_WDT_TIMER_MASK, SGM4154X_WDT_TIMER_DISABLE << ...)`). Test 88 read REG05 = 0x87, so the watchdog is already off and this write should not even happen.
2. REG01 bit 5 (OTG_CONFIG) = 1 to start the 5 V boost. Vendor: lines 1982-1983 (`sgm4154x_charger_enable_otg`).
3. REG01 bit 5 = 0 to stop it (regulator disable, and a reboot notifier before `reboot -f`). Vendor: lines 2019-2020 (`sgm4154x_charger_disable_otg`).
- Enable is refused (-EBUSY) while REG0A bit 7 VBUS_GD = 1 (a PC or charger cable gives 5 V). The glue retries every 2 s for up to 420 s (`gta8_musb.vbus_wait`). We never boost against another 5 V source.
- Without `gta8_otg=1` (and without `gta8_rw=1`) the OTG regulator now writes NOTHING (enable/disable return -EPERM). Boost voltage and current limit stay at what the chip has (test 88: REG06 0xe4 = 5.15 V, REG02 0x89 bit 7 = 2.0 A limit); their setters are blocked unless `gta8_rw=1`.
- Not done (vendor does): BC1.2 disable (skipped by the vendor too with the typec extcon), feeding the watchdog (we turn it off instead), the 500 ms "is it in OTG mode" retry loop (we only log REG08 600 ms after enable: "gta8 otg check: ... BOOST RUNNING / boost NOT running").

## Bootargs
- `sgm41542_charger.gta8_otg=1`: allows the OTG writes above.
- `gta8_musb.mode=host`: host mode (default `gadget`). No USB shell in this mode (one port).
- `gta8_musb.vbus_wait=420`: seconds to keep waiting for the PC cable to be unplugged.
Add them to the jump dtb bootargs with fdtput (same way as earlier tests), e.g.
`fdtput -t s ums512-gta8-test.dtb /chosen bootargs "$(fdtget ... /chosen bootargs) sgm41542_charger.gta8_otg=1 gta8_musb.mode=host"`.

## First on-tablet test (needs Jake there, all logs from last_kmsg after the restart)
Build: `USBHOST=1 CHG=1 NOWIFI=1`. Mainline runs 540 s, then `reboot -f` (boost turned off by the reboot notifier), failsafe at 600 s. fbcon shows the kernel log on the panel, so Jake can also read it live.

1. **Boost only, nothing plugged.** Bootargs `sgm41542_charger.gta8_otg=1 gta8_musb.mode=host`. Jump through the laptop cable as usual. Mainline starts in host mode and logs "external 5 V present - unplug the PC cable". Jake unplugs the cable. Expect within 2 s: "gta8: OTG boost ON", then "gta8 otg check: ... VBUS_STAT 7 ... BOOST RUNNING", and the init log `host t=..s vbus_adc14=~5000` (ADC ch14, mV; was 4844 on the PC cable in test 45). Nothing else plugged in. If REG09 shows a boost fault or vbus_adc14 stays near 0: stop, don't plug the hub.
2. **Hub enumeration.** Same run (or the next): Jake plugs the hub (keyboard dongle in it). Expect "usb 1-1: new high-speed USB device", "hub 1-1:1.0: N ports detected", then the dongle "usb 1-1.x: new full-speed ...". Enumeration is ep0 (CPU reads, already proven in gadget mode). The hub's status pipe is the first DMA IN user: look for "gta8-usb: host rx epN dev D ep1: 1 bytes: 0x" lines.
3. **Keyboard reports.** Jake types a few letters. Expect "host rx epN ... 8 bytes: 00 00 04 00 ..." (raw HID report, 0x04 = 'a') and the init lines "key /dev/input/eventN ..." (evdev events). Without the hub (dongle on a plain OTG adapter) is the simpler fallback if the hub fails.
- Return to the normal system after every test: init's `reboot -f` at 540 s (failsafe watchdog at 600 s if that hangs) -> warm reset -> normal kernel. Then Jake plugs the laptop cable back, and we read last_kmsg. Do NOT plug the PC cable back while mainline is still running in host mode (wait for the restart: screen goes dark/reboots).

## What can go wrong
- Boost never starts: charger probe deferred/failed (no "gta8 read-only: regs" lines), -EPERM (missing bootarg), or VBUS_GD stays 1 after unplugging (then the glue gives up after 420 s, harmless).
- Boost fault (REG09 bit 6) with the hub plugged: the hub draws too much (BOOST_LIM read 2.0 A in test 88). Unplug.
- VBUS stays on after a failsafe/sysrq reset (no reboot notifier then): the normal kernel's vendor charger probe resets the chip registers (REG_RST), which clears OTG_CONFIG. Until it does, the port gives 5 V; keep the PC cable out until the normal system is up.
- Host session doesn't start (no "new ... USB device"): check "host enable: devctl" (bit 0 SESSION, bit 7 BDEVICE should be 0 = A-device) and "host phy:" values. Missing piece could be the vendor's 150 ms VBUS wait before SESSION, or the typec block (SC2730) needing a CC state; we have no typec driver.
- Enumeration OK but no "host rx" lines: the DMA engine may need something host-specific (AUTOREQ / request count, or RX irq ordering). The isr drops RX irqs for DMA-owned eps; errors (STALL/three strikes) stop the channel and go to musb_host_rx.
- A full/low-speed dongle behind a high-speed hub uses split transactions (multipoint hub address registers, TX_CMPL_MODE); untested. Fallback: dongle straight on an OTG adapter.
- Abort path: unplug while a transfer is in flight stops the channel (PAUSE bit 15, wait for the clear status up to 2 ms). Not proven; a stuck channel would only stop that endpoint.
- Waiting for the cable unplug: the regulator core logs "failed to enable: -EBUSY" every 2 s until then (noise, harmless).
- Default build safety: host code is compiled only with USBHOST=1; the charger OTG writes need the bootarg even then.
