# USB host mode on mainline (hub + keyboard dongle): research and plan (Dec 18 2026)

Goal: plug a USB-C hub (or OTG adapter) with Jake's keyboard dongle and get `/dev/input/eventN` on mainline.
Today `ml-usb/gta8_musb.c` is peripheral-only (`.mode = MUSB_PERIPHERAL`, RNDIS gadget, forced VBUS-valid, Unisoc DMA for bulk RX).
The 4.14 normal kernel already does this (CLAUDE.md: "a USB-C hub with keyboard/mouse dongles has worked"), so the hardware path exists.

## What the host role needs on this board

### 1. VBUS 5 V out = the SGM41542 boost (charger/)
- Vendor: the `sgm4154x_otg_vbus` regulator sets REG01 bit 5 OTG_CONFIG=1. With `use-typec-extcon` set, the vendor skips its BC1.2-disable step. It then polls for 500 ms that the boost is valid (REG08 VBUS_STAT = 111 = OTG) and retries up to 10 times. It also feeds the chip watchdog every 15 s, because a watchdog timeout resets OTG_CONFIG to 0.
- Mainline: the `sgm41542_charger.c` regulator `otg-vbus` (REG01 bit 5, BOOSTV REG06[5:4] 4.85-5.3 V, BOOST_LIM REG02 bit 7 1.2/2.0 A) is already in our DT snippet as `&chg_otg_vbus`.
- WATCHDOG TRAP: in read-only mode we never touch REG05. If Android left the chip watchdog on, the chip resets to POR within 40 s, which clears OTG_CONFIG. So before enabling OTG we need either one REG05 write (WDT off), done only in the OTG enable path, or a feeder. Plan: a small `gta8_otg_enable` hook in the patched driver that disables the WDT (REG05[5:4]=0), then sets OTG_EN. That is the only write, and it doesn't touch charge limits.
- Power budget: BOOST_LIM POR is 1.2 A (REG02 bit 7 = 0). A hub plus a keyboard dongle needs well under 500 mA.

### 2. Role detection = SC2730 Type-C block (`typec@380`, PMIC irq 8)
- Live DT: `typec@380` "sprd,sc27xx-typec","sprd,sc2730-typec", mode = 2 (DRP), `use_pdhub_c2c`, nvmem cc1/cc2 calibration. The vendor driver is `drivers/usb/typec/sc27xx_typec.c`. On attach it reports `SC27XX_ATTACHED_SRC`, which sets EXTCON_USB_HOST (and EXTCON_SOURCE); attach as sink sets EXTCON_USB. The PHY, musb_sprd and the charger all listen to this extcon (phandle 0x51).
- **Mainline has no sc27xx typec driver** (nothing matches in ~/code/mainline/drivers). Options:
  a. First pass: no detection. A bootarg or sysfs forces host mode (`gta8_musb.mode=host`) and enables VBUS at boot. That is enough to prove a hub and keyboard. The catch: no RNDIS shell in the same boot. Use a timed switch instead, e.g. gadget for N seconds, then host, then back, or the reverse, so the PC can still reach the shell.
  b. Later: port `sc27xx_typec.c` (about 700 lines, regmap on the sc2730 we already have) as a mainline typec driver that registers a `typec_port` + `usb_role_switch` consumer. musb has no role-switch support in mainline glue, so our glue registers a `usb_role_switch` and switches `musb->port_mode` / `MUSB_DEVCTL` itself.
- No ID pin: on USB-C the role comes from CC (Rd on the hub/OTG adapter means we must be the source = host). An OTG adapter or hub shows Rd, so the SC2730 reports ATTACHED_SRC.
- Kexec trap: the old kernel's typec state carries over. Read SC2730 typec status at probe instead of waiting for an IRQ.

### 3. PHY host bits (Samsung `drivers/usb/phy/phy-sprd-sharkl5.c`, `sprd_hostphy_set`)
Turning host on, using our glue's existing ioremaps (aon_apb 0x327d0000, anlg_phy_g2 0x323b0000):
- aon_apb `OTG_PHY_CTRL` 0x0208: clear bit 3 (USB2_PHY_IDDIG = 0 means A-device/host). Our glue already writes this register (UTMI_WIDTH_SEL bit 30).
- anlg_g2 `REG_SEL_CFG_0` 0x0074: set bits 1|2 (DBG_SEL DM/DP pulldown = software control).
- anlg_g2 `UTMI_CTL2` 0x0060: set bits 3|4 (DMPULLDOWN | DPPULLDOWN = the 15 k host pulldowns).
- anlg_g2 `UTMI_CTL1` 0x0058: RESERVED field [15:0] = 0x200.
- Host off is the reverse: IDDIG = 1, pulldowns cleared. VBUS-valid stays forced (aon 0x0204 bit 24 + g2 0x58 bit 16), as now. In host mode VBUS really is there, from our boost.

### 4. musb controller in host mode (Samsung `musb_sprd.c` `sprd_musb_enable`)
- Host: optionally wait 150 ms for VBUS, then DEVCTL |= SESSION, then the Unisoc-only register `MUSB_OTG_EXT_CSR` 0x34b |= HOST_FORCE_EN (0x01) (and TX_CMPL_MODE 0x02 if multipoint). Without HOST_FORCE_EN the session doesn't start as A-device.
- The vendor uses separate FIFO tables for host and device (`sprd_musb_host_mode_cfg`). Mainline musb takes one `fifo_cfg`; our current table is device-oriented, so add a host-friendly one (ep1-ep15 TX+RX, 512 B bulk, a few interrupt eps).
- Mainline Kconfig: `USB_MUSB_DUAL_ROLE` (or `USB_MUSB_HOST` for a host-only test build), plus `USB` (host stack), `USB_HID`, `HID_GENERIC`, `USB_HIDDEV` (optional), and hub support (built into usbcore). Our glue sets `.mode = MUSB_PERIPHERAL`; for dual role use `MUSB_OTG` and drive the role from the glue (`musb->xceiv->otg->state` / `musb_set_host()`-style code; look at sunxi.c and mediatek.c in drivers/usb/musb for glues that switch roles by hand). Note `MUSB_PIO_ONLY` stays.

### 5. Data path: the big one. Host IN transfers need Unisoc DMA
- Tests 36/37: on this chip, endpoint (ep>=1) RX FIFO data reads as zeros via the CPU, and RXCSR DMAMODE is hard-wired. ep0 works by PIO (enumeration and control transfers are fine).
- In host mode **every IN pipe is an RX endpoint**: the hub status-change interrupt pipe, the keyboard HID interrupt-IN reports (8 bytes) and mass storage bulk-IN all fail the same way. Enumeration (ep0 control) would succeed, so the hub and keyboard would show up in `lsusb`, but no keys and no hub port changes would arrive. Note: hub port status also goes over ep0 (GET_PORT_STATUS), so the hub's downstream devices may still enumerate after a timeout poll. HID reports will not arrive.
- Fix: reuse our RX DMA engine (channel = RX ep + 15, 16-byte node, AUTOCLEAR|DMAMODE|DMAENAB, done = INTR bit 18) from the host RX path. Mainline hook points: `musb_host_rx()` / `musb_host_packet_rx()` in musb_host.c (the gadget side used a new `musb_platform_ops.rx_start` called from `rxstate()`). Add a `host_rx_start(musb, hw_ep, urb, len)` op called before the PIO read when `MUSB_PIO_ONLY`, and complete the URB from our DMA-done IRQ. Interrupt-IN with tiny packets = one node, `max_packet` sized, short packet ends it (already proven in gadget mode).
- The vendor's `sprd_musbhsdma.c` has `musb_host_prepare_nodes` / `musb_host_listnodes` / `musb_host_channel_abort`, which is the reference for host-side node setup and abort. Abort matters in host mode: URB unlink (keyboard unplug, hub disconnect) must stop an in-flight channel (CH_ST_CLEAR bit 21 / clear-enable), which our gadget code doesn't do yet.
- TX (OUT) stays PIO with the DMA pause wrapper (0x1000), same as gadget. Keyboard LED SET_REPORT goes over ep0 anyway.
- Hub with a transaction translator: a full/low-speed keyboard dongle behind a high-speed hub uses split transactions. musb handles splits via the TxHubAddr/TxHubPort registers (multipoint, `is_multipoint`), and that is why the vendor sets TX_CMPL_MODE. Without a hub (OTG adapter straight to the dongle) the controller talks full speed directly, the simpler first test.

## Step plan (each step = one compile, then one jump test with Jake's OK)
1. **Charger probe test (CHG=1)**: confirm the I2C bus + SGM read-only dump (charger/NOTES.md). Gives the REG05 WDT state and REG08 VBUS_STAT. Zero risk: reads only.
2. **OTG boost only**: add `gta8_otg=1` to the patched driver. At probe it disables the WDT (REG05) and sets OTG_EN. Verify REG08 = OTG mode (111) and the PMIC ADC VBUS channel (ch14, already working via the fuel gauge) at about 5 V. Jake plugs the OTG adapter + dongle; the dongle LED lights = VBUS works. The RNDIS cable to the PC can't be connected at the same time (one USB-C port), so the log comes from last_kmsg after the failsafe reboot, or over Wi-Fi (WIFI=uwe + DISTRO).
3. **Host role, PIO only**: `gta8_musb.mode=host` bootarg means PHY host bits (IDDIG=0, pulldowns, CTL1=0x200), DEVCTL SESSION + OTG_EXT_CSR HOST_FORCE_EN, `MUSB_OTG`/dual-role Kconfig, the USB host stack + HID. Expect `usb 1-1: new full-speed USB device` + the HID probe in dmesg (ep0 works). Keys will probably not arrive (step 4). The shell has to come over Wi-Fi (Alpine + uwe5622, proven in test 76) because the port is in host mode.
4. **Host RX DMA**: `host_rx_start` hook in musb_host.c + glue, reusing gta8_rx_start/gta8_rx_done; abort on unlink. Test: `hexdump /dev/input/eventN` while typing. Then the hub: hub interrupt endpoint + split transactions.
5. **Role switching**: port the SC2730 typec driver (or a minimal CC-status poller) and switch gadget/host + OTG VBUS automatically. Until then, use a bootarg or sysfs.

Risks: VBUS boost with a cable to a PC = two sources fighting (only enable OTG when typec says ATTACHED_SRC, or by hand with nothing but the adapter plugged). The chip watchdog clears OTG. Our forced VBUS-valid in peripheral mode must be undone when switching roles.

Shortcut idea: Wi-Fi already works on mainline (uwe5622), so a Bluetooth keyboard via the same chip (BT over SDIO, `TTY_OVERY_SDIO` in the uwe5622 tree) avoids all of steps 2-5. But Jake specifically wants the hub + dongle.
