# Wi-Fi on mainline 7.3.9 for SM-X200 (UMS512): plan

Research date 2026-12-17. Sources: live.dts (vendor running DT), ~/code/kernel-gta8 (Samsung 4.14),
~/code/mainline (7.3.9), fix-wcn-kexec-reset.sh. Nothing on the tablet was touched.

## 1. Hardware facts (from live.dts + wcn_boot.c)
- Chip: Unisoc marlin3, defconfig `CONFIG_SC23XX=y CONFIG_UMW2652=y CONFIG_SDIOHAL=y CONFIG_WCN_BOOT=y CONFIG_WCN_SLP=y`.
  Wi-Fi + BT (+FM `sprd,marlin3-fm`, BT tty `sprd,mtty` "ttyBT") share one SDIO link. GNSS fw exists but unused here.
- SDIO host: `sdio1` = `sdio@71200000`, vendor compat `sprd,sdhc-r11p1` (mainline: `sprd,sdhci-r11`),
  GIC SPI 20 level-high, 4-bit, `no-sd; no-mmc`, vendor advertises SDR50/SDR104
  (`sprd,sdr104-dly = <0x7f 0x76 0x69 0x69>`, `sprd,sdr50-dly = <0x7f 0xf7 0xf5 0xf5>`).
  Clocks: ap-clk #20 (= mainline `CLK_SDIO1_2X`, 20), parent pll2 (vendor; mainline sdio0/3 use `&pll1 CLK_RPLL`),
  apapb-gate #23 (= mainline `CLK_SDIO1_EB`, 23). Mainline ums512.dtsi has only sdio0 (mmc@1100000)
  and sdio3 (mmc@1400000): the sdio1 node at mmc@1200000 must be added.
- WCN node `sprd-marlin3` (compatible `sprd,marlin3`), all GPIOs on ap gpio@32070000:
  | function | gpio | DT flag |
  |---|---|---|
  | enable (CHIP_EN) | 143 | 1 |
  | reset (RST_N) | 95 | 1 |
  | m2-to-ap-irq (SDIO out-of-band data irq) | 94 | 1 |
  | permit-ap-send | 121 | 1 |
  | m2-wakeup-ap | 32 | 1 |
  | m2-to-ap-coexist | 119 | 1 |
  (flag 1 is ignored by the vendor driver, which drives raw levels: treat all as active-high in mainline and verify.)
- Supplies (sc2730 LDOs): avdd12 = vddwcn, avdd33 = vddwifipa, dcxo18 = vddsim2, rfcustom = vddkpled (Samsung board quirk).
  Plus PMIC register pokes via ADI syscon: `avdd12-bound-wbreq <0x1ac8 0x1000>`, `avdd33-bound-wbreq <0x1acc 0x04>`,
  `avdd12-parent-bound-chip <0x1a4c 0x01>` (bind LDOs to the chip's XTAL/WB request line).
- Clocks: `clk_32k` = aonapb-clk #2 reparented to `ext-32k` (fixed 32768 Hz), `enable` = aonapb-gate #3
  (vendor sharkl5pro numbering, check against mainline ums512 headers). `xtal-26m-clk-type = "TSX"`.
- Power-on order (chip_power_on): RST_N low -> dcxo18 -> 32k clk -> DVDD12 -> CHIP_EN high -> 4-5 ms ->
  RST_N high -> AVDD12 -> 50 us -> rfcustom, wifipa (AVDD33) -> SDIO rescan (`mmc_detect_change`).
  After kexec: CHIP_EN low >=200 ms first (our vendor fix), else CP2 assert / CMD52 errors.
- SDIO id: vendor `sdiohal_ids = { SDIO_DEVICE(0, 0) }` (wildcard!), sdio-func-def = 3. Read the real
  vendor/device id from the CIS at milestone 1.
- Firmware:
  - `wcnmodem.bin` via `request_firmware_direct` (Wi-Fi/BT CP2 image, may carry a SEC_IMAGE_MAGIC header which
    the driver strips); fallback: raw read of eMMC partition `by-name/wcnmodem`. GNSS: `gnssmodem.bin` / `gnssmodem` partition.
    Easy path for us: `dd` the `wcnmodem` partition to /lib/firmware/wcnmodem.bin.
  - `/productinfo/wcn/tsx_bt_data.txt` (TSX AFC calibration, optional).
  - Wi-Fi driver side (sprdwl, not in this tree): `connectivity_configure.ini`, `connectivity_calibration.ini`
    from /vendor/etc(/wcn) - copy from the vendor partition; BT side loads `bt_configure_*.ini` from userspace (hciattach/libbt).
  - Downloaded with CMD53 direct writes to `CP_START_ADDR`; protocol is Unisoc-private.

## 2. Vendor software stack
| layer | where | lines | verdict |
|---|---|---|---|
| wcn_bus.c (bus ops abstraction) | drivers/misc/sprdwcn | small | essential (thin) |
| platform/ (marlin.o: wcn_boot.c 3010, loopcheck, reset, bufring, txrx, gnss/*, procfs, debugfs, rdc_debug, ca_trusty, swd) | drivers/misc/sprdwcn/platform | 17360 | ~4-5k essential (wcn_boot power/fw download, wcn_txrx, reset); rest = GNSS, Android log/dump to /data, trusty, debug |
| sdio/ sdiohal (main 1391, common 1371, tx 157, rx 356, if 183, ctl 1080 debugfs) | drivers/misc/sprdwcn/sdio | 4953 | essential (~3.5k without ctl) - channelized DMA-list transport over SDIO |
| sleep/ (CP2 sleep handshake) | sprdwcn/sleep | 825 | essential once traffic flows (can stub at first) |
| boot/ (integrated WCN), pcie/, sipc/ | sprdwcn | 15114 | NOT used on this board (`WCN_INTEG`/`WCN_PCIE`/`WCN_SIPC` off) |
| sprd_wcn_n6pro (obj-m, newer BSP copy) | drivers/misc | 47182 | not used |
| sprdwl / sprdwl_ng cfg80211 FullMAC | **not in the Samsung kernel source**: built as a vendor module (/vendor/lib/modules) | est. 25-35k | essential; must be sourced elsewhere (see 3A) |
| BT: mtty (`sprd,mtty` -> /dev/ttyBT) + userspace libbt | not in tree either | ~2-3k | later; mainline would want a real hci driver |

## 3. Options (ranked)
**A. Port vendor sprdwcn (sdio+platform core) + a sprdwl_ng to 7.3 as an in-tree staging-style driver. RECOMMENDED.**
- Wi-Fi source: the Samsung OSS kernel lacks sprdwl. Best candidate is Armbian's `uwe5622` driver
  (unisocwcn + unisocwifi(sprdwl_ng) + tty-sdio), maintained against 6.x kernels for Allwinner boards. It is the same
  marlin3-family code base (UWE5621/5622 = marlin3/marlin3-lite) with sdiohal/marlin/sprdwl_ng layout, already
  fixed for modern cfg80211/timer/netdev APIs. Confidence: medium-high that it exists and builds on 6.x;
  medium that its chip tables cover UMW2652 without changes (chip id, CP_START_ADDR, fw header, ini format may differ).
  Fallbacks: other public Unisoc 4.14/5.4 trees (UMS512/UMS9230 phones) that ship `sprdwl_ng` sources.
- API breakage 4.14 -> 7.3 if we port from the Samsung tree ourselves: timer_setup/from_timer (-> timer_container_of
  in 6.16+), `del_timer` -> `timer_delete`, `kernel_read`/`filp_open` of /vendor paths (drop; use request_firmware),
  `get_fs/set_fs` removed, wakeup_source API, `mmc_*` host internals (vendor calls sprd-sdhci private rescan / ADMA
  hooks), procfs `file_operations`->`proc_ops`, cfg80211: per-link (MLO) APIs (`link_id` args on add_key/get_channel/
  ch_switch_notify/connect_result), `cfg80211_roamed` struct form, `wdev->u.client`, netif_rx/napi changes,
  `dev_addr` const (`eth_hw_addr_set`), `__dev_get_by_name`, scan `info`, `regulatory_set_wiphy_regd`.
  Estimate: 2-4k changed lines across ~25k kept lines if from Samsung 4.14 + a 4.14 sprdwl; ~300-800 lines if
  starting from the Armbian 6.x port (mostly DT/power/chip-variant glue for UMS512 + UMW2652).
- Not upstreamable as-is (private SDIO protocol, huge), fine as a local in-tree driver.

**B. Minimal new driver.** Would still need the undocumented sdiohal framing, CP2 boot/firmware protocol and the
WCN FullMAC command set (sprdwl "cmd/evt" ids). Only feasible by reading the vendor code anyway; 10k+ lines
of new work, months. Not recommended except as a long-term cleanup of A.

**C. USB Wi-Fi dongle (stopgap, works today once USB host/OTG mode works).** Proven mainline drivers:
mt7921u (MT7921AU, Wi-Fi 6, best), mt76x2u (MT7612U), mt7601u (cheap 2.4 GHz), ath9k_htc (AR9271, needs
htc_9271 firmware, very reliable), rtw88_8821cu/8822bu (RTL8811CU/8822BU), rtl8xxxu, rtw89 USB (8851BU/8852BU,
newer). Needs OTG host + VBUS (sc2730 charger boost/OTG) and linux-firmware blobs. Low effort, high certainty.

**D. Other.** USB-Ethernet adapter (r8152/ax88179) for networking now; USB gadget networking (cdc_ncm/rndis via
our existing USB) for SSH/apt through the PC - zero new code, already the best dev-time stopgap.

Mainline status: `grep -ri "unisoc|sprd" drivers/net/wireless drivers/bluetooth` in 7.3.9 = nothing
(only drivers/mmc/host/sdhci-sprd.c). I know of no LKML submission of a Unisoc Wi-Fi/BT driver (no
"sprdwl-ng"/"unisoc-wifi" series). Confidence: medium-high (knowledge to mid-2026, not verified online).

## 4. Option A: first-step sequence (kexec workflow)
**Milestone 1: mainline enumerates the marlin3 SDIO card on sdio1 (`mmc1: new ... SDIO card`, CIS ids printed).**
1. DT (ums512.dtsi): add `sdio1: mmc@1200000` (`sprd,sdhci-r11`, reg 0x1200000, GIC_SPI 20,
   `<&ap_clk CLK_SDIO1_2X>, <&apapb_gate CLK_SDIO1_EB>`, assigned parent RPLL like sdio0/3).
2. Board DT: `&sdio1 { bus-width = <4>; non-removable; no-sd; no-mmc; cap-sd-highspeed; max-frequency = <50000000>;
   keep-power-in-suspend; cap-sdio-irq; mmc-pwrseq = <&wcn_pwrseq>; vmmc/vqmmc = fixed 3.3/1.8 V always-on; }`
   (start without SDR104/UHS; add phy delays later from the vendor values).
3. `wcn_pwrseq: mmc-pwrseq-simple` with `reset-gpios = <&ap_gpio 143 GPIO_ACTIVE_LOW>, <&ap_gpio 95 GPIO_ACTIVE_LOW>;`
   `post-power-on-delay-ms = <10>; power-off-delay-us = <200000>`. This gives the kexec cold reset (CHIP_EN low)
   and the CHIP_EN -> RST_N order for free. Check the ap gpio driver (gpio-sprd/gpio-eic) handles 143/95.
4. Rails: after kexec vddwcn/vddwifipa/vddsim2/vddkpled are still on from the vendor kernel - model them as
   fixed regulators (as done for eMMC) or skip; the 32 kHz clock is PMIC-sourced and stays on. Note them as
   deps to solve properly later (sc2730 regulator driver + the 3 ADI bound-wbreq bits).
5. Build, kexec, check: `dmesg | grep mmc1`, `/sys/bus/sdio/devices/*/{vendor,device}`, `cat /sys/kernel/debug/mmc1/ios`.
   If no card: toggle order (CHIP_EN/RST_N), add 100 ms delay, dump sdhci regs; compare with vendor via regdump.
**Milestone 2**: port sdiohal + wcn_boot (power/fw only) as `drivers/misc/unisoc-wcn/`, load `wcnmodem.bin`
from /lib/firmware (dd'd from the wcnmodem partition), see CP2 boot + loopcheck OK, no CP2 assert.
**Milestone 3**: sprdwl_ng (Armbian uwe5622 base) on top: `iw dev wlan0 scan`, then wpa_supplicant + DHCP.
**Milestone 4**: sleep/wakeup gpios, suspend, BT (tty-sdio + hciattach or a btsprd hci driver).

## Biggest risks
- Wi-Fi driver source is not in Samsung's release; must adapt a third-party (Armbian uwe5622) or other Unisoc tree,
  and the CP2 firmware/host-driver protocol version must match our wcnmodem.bin.
- Firmware/calibration: ini files and TSX calibration must match this board's RF (vddkpled as rfcustom!).
- sc2730 regulators + ADI "bound-wbreq" bits are not in mainline; works under kexec only while vendor left rails on.
- SDIO 4.14 vendor sdhci quirks (ADMA, private rescan hook, SDR104 tuning) may be needed by sdiohal.
