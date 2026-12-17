# Wi-Fi milestone 2: CP2 firmware boot on mainline 7.3.9 (compile-only so far)

Driver: `wifi/unisoc-wcn/` (wcn.h, wcn_sdio.c ~270 lines, wcn_boot.c ~600 lines, Makefile obj-y).
Install into the tree: `wifi/ml-add-wcn.sh` (copies to drivers/misc/unisoc-wcn, adds `obj-y += unisoc-wcn/`;
undo line inside). Compile check + undo in one go: `wifi/ml-wcn-compile.sh`.
Result Dec 17 02:40: `make ... W=1 drivers/misc/unisoc-wcn/` clean (0 warnings), tree status unchanged afterwards.
Not hooked into ml-build.sh. No new Kconfig needed (MMC, GPIOLIB, FW_LOADER are already =y).

Vendor refs below = Samsung 4.14 `~/code/kernel-gta8/drivers/misc/sprdwcn/` (CONFIG_SC23XX + UMW2652 + SDIOHAL
+ WCN_BOOT + WCN_SLP). The vendor run that worked is in `logs/last_kmsg-kexec-test1.txt` lines ~5830-6660
(GNSS dl, then BTWF dl from the partition, start, cali, mem_pd, "then marlin download finished and run ok").

## Test 59 result and fix (Dec 17 02:50)
Steps 1-5 worked (chipid 0x2355b001, BUFFER mode, 947200 B in 185 ms, readback ok, CP_RESET 1 -> 0). The first
CMD53 read of SYNC after the release hung 10 s (-110; sdhci: byte-mode read of 4 bytes at F1 reg 0x0f, card never
sent data). CMD52 still OK; AON 0x140 went e1 3c 0f 13 -> eb 3c 0f 00.

What the vendor host does between release and the first SYNC read (marlin_start_run :1622 ->
pre_btwifi_download_sdio :1972): nothing special. PUB_INT_EN0 is written BEFORE the release (same as ours),
release, readback, then check_cp_clock_mode() (BUFFER -> regulator_disable(dcxo18), AP-side only), then
marlin_write_cali_data() reads SYNC at once (vendor log: about 50 us later, works). No delay, no re-enumeration,
no block-size or func change, same access path (sdiohal_readl = sdio_readl, byte-mode CMD53, like ours).
The CP2 sleep handshake is a no-op at this point (slp_mgr_reset() = STAY_AWAKING).

What IS different: the power state. The vendor reaches this point via chip_power_on() (:2092), which turns on
vddwcn (AVDD12, 1.2 V analog), vddkpled (rfcustom 2.8 V), vddwifipa (3.3 V) and sets the PMIC
"bound" bits that tie the LDOs/26 MHz buffer to the chip's WB/XTAL request line. After kexec, the old kernel's
marlin_shutdown() (:2920) has just done avdd12_bound_xtl(false), wifipa_bound_xtl(false), wifipa off, avdd12 off.
The boot ROM, SDIO slave and RAM writes run on the digital rails, so download works. The running CP2 then brings up
its PLL/RF (needs the analog rail and the buffered 26 MHz), its AHB stalls, and every CMD53 into CP2 memory hangs
while CMD52 to the SDIO slave still answers. This matches test 59 exactly.

Changes (all logged with dev_info):
- **Step 2b `wcn_pmic_power_on()`** (default on, `unisoc_wcn.pmic_power=0` = only log): uses the mainline
  sc2730 regmap (spi device of the "sprd,sc2730" node, goes through sprd-adi + hwspinlock). Logs every
  rail/bound register before and after, then does the PMIC half of chip_power_on() in vendor order: unlock 0x1bd0;
  0x1a4c bit0 = 0; vddwcn 1.2 V (0x1920 = 20, PD 0x191c bit0 = 0); 0x1ac8 |= 0x1000; vddkpled 2.8 V
  (0x1b8c: vol[14:7] = 160, PD bit15 = 0); vddwifipa 3.3 V (0x19d4 = 210, PD 0x19d0 bit0 = 0); 0x1acc |= 0x04.
  vddsim2 (dcxo18) untouched (BUFFER mode: vendor turns it off anyway). Regs from Samsung sc2730-regulator.c
  and the live DT (avdd12 = vddwcn, avdd33 = vddwifipa, rfcustom = vddkpled, dcxo18 = vddsim2).
- **Fallbacks for the first SYNC read**: `release_delay_ms` (default 0, like the vendor), and on an SDIO error
  `sync_retries` (default 2) re-tries after 100 ms then 1 s, logging BTWF_SLP_STS (0x148) and the PUB_INT status
  each time. Each failed CMD53 still costs about 10 s (sdhci software timeout).
- AON dump now also prints BTWF_SLP_STS.
- No CMD52-only route to CP2 memory exists in the vendor code (FBR 0x180-0x183 "APBRW" are defined but unused),
  so there is no byte-register fallback for reading SYNC.

What to look for in test 60: `pmic before: ...` (expect vddwcn PD bit0 = 1 and wifipa PD = 1, which would
confirm the cause), `pmic after:` (PD bits 0, bound bits set), then `CP2 sync = CALI_WAITING`.
If the rails were already on and it still hangs: next suspects are the 32 kHz clock (aon gate, not touched by
marlin_shutdown) and the sc2730 26 MHz buffer enable for WCN (no vendor code touches it directly). Compare
PMIC regs 0x1a00-0x1aff from the normal kernel (pmicdump) against mainline.
Note: `ml-wcn-compile.sh` now keeps the driver installed if ml-build had installed it.

## Firmware for the initramfs
`dd if=/dev/block/by-name/wcnmodem of=wcnmodem.bin` on the normal kernel (or from mainline, read-only), put it in
the initramfs `/lib/firmware/wcnmodem.bin`. A whole-partition copy is fine: the driver does what the vendor
partition path does (raw image -> first `FIRMWARE_MAX_SIZE` = 0xe7400 = 947200 bytes; the vendor log read exactly
947200 and saw magic 0x1a0aa0 = raw, no SEC header, no WCNM pack). SEC ("BTHD") and WCNM packs are handled too.
Not needed for this milestone: gnssmodem, tsx_bt_data.txt, connectivity_*.ini.

## What the driver does (in a workqueue after sdio probe)
0. Match: sdio_driver for `SDIO_DEVICE(0,0)` (vendor `sdiohal_ids`, sdio/sdiohal_main.c:1246) - our card reports
   0x0000/0x0000. Power/reset/enumeration = mainline mmc core + mmc-pwrseq-simple (replaces vendor
   chip_power_on() wcn_boot.c:2092 and the `mmc_detect_change` rescan hooks sdiohal_scan_card() :1292).
1. SDIO setup (wcn_sdio_init): fake func0 handle (vendor kmemdup trick, sdiohal_get_dev_func() :889) for CMD52 to
   chip registers 0x100-0x1ff; enable func1; block size 840 (SDIOHAL_BLK_SIZE; sdiohal_probe() :1159); FBR 0x1ca |= 3
   (sdiohal_enable_slave_irq() :846).
2. Chip id: readl 0x4083c208 (marlin_get_wcn_chipid() wcn_boot.c:118; vendor saw 0x2355b001); CP_GPIO1 0x40840014
   pull-up off (sdiohal_set_cp_pin_status() :1066); efuse 0x40859060 (info); 26 MHz mode via RF SPI
   0x408a0000/AD_DCXO_BONDING_OPT (wcn_check_xtal_26m_clk() :1556; vendor: TSX, BUFFER mode); dump AON 0x140.
   "Direct" access = write 32-bit address to FBR 0x15c-0x15f, then CMD53 on func1 reg 0x0f in 840-byte pieces
   (sdiohal_dt_set_addr :411, sdiohal_dt_write :634, dt_read :685, readl :570, writel :532).
3. request_firmware("wcnmodem.bin"), image pick: 8-byte functionmask skip if bytes 0,1 = 0
   (btwf_load_firmware_data() :425), SEC strip (:479 / :863), WCNM pack by chip tag (marlin_judge_images() :327),
   else raw clamped to 0xe7400 (marlin_download_from_partition() :455).
4. Download: 32 KiB chunks to CP_START_ADDR 0x40500000 + off (btwifi_download_firmware() :889, PACKET_SIZE),
   then reads back the first 32 bytes and compares.
5. Release CP2 (marlin_start_run() :1622): AON PUB_INT_EN0 0x1c0 |= 0x7d (sdio_pub_int_btwf_en0(),
   sleep/sdio_int.c:252); readl CP_RESET_REG 0x40088288 (expect 0x1), clear bit0, read back (expect 0x0).
6. Cali handshake (marlin_write_cali_data() :1467): poll SYNC 0x405E73B0 for 0xF0F0F0F1 (<=66 x 3-5 ms), write
   tsx_dac 0xffff at SYNC+0x18 (no TSX file - same as the vendor log), write 0xF0F0F0F2.
7. mem_pd (mem_pd_save_bin(), platform/mem_pd_mgr.c:490): poll AON PUB_INT_STS0 0x1f0 up to 2 s (instead of the
   gpio-94 IRQ, sdio_int.c:87/131), clear via 0x1d0; on MEM_SAVE_BIN (bit0) write AP_INT_CP0 0x1b0 = bit3
   (SAVE_CP_MEM) to break CP2's while(1). DIFFERENCE: vendor first reads Wi-Fi/BT RAM and powers it down
   (:505-513); we keep it powered.
8. Wait ready (check_cp_ready() :1663): dt_read the 28-byte sync block until 0xF0F0F0FF (<=2500 x 3-5 ms),
   print prj_type + mem_pd ranges. Then gnss_powerdomain_close() (:2212) like vendor path 5.2 (:2452-2466).
9. One loopcheck (loopcheck.c:30/120): packet `[puh type0/chn0 len][at+loopcheck=<now_ms>,<boot_ms>\r\n][eof puh]`,
   padded to 840, CMD53 fixed-address to func1 reg 0x20 (sdiohal_tx_data_list_send() sdio/sdiohal_tx.c:13,
   sdiohal_sdio_pt_write() :107). RX = non-ADMA variant of sdiohal_rx_thread() (sdio/sdiohal_rx.c ~:211):
   read 1680 bytes from reg 0x20, trailer = [valid_len][next_len], parse puh list; channel 12 = loopcheck ack,
   13 = AT, 14 = assert, 15 = log. Every received packet is printed (first 96 bytes, escaped).
   Without the optional rx gpio: one blind read 200 ms after tx.

Module params (bootargs `unisoc_wcn.x=y`): `fw_name`, `boot=0` (stop after step 2: pure "does direct mode work"
test), `loopcheck=0`, `gnss_pd_close=0`.

Optional DT (append to `&sdio1` in dt-snippet.dtsi to give the driver the two status gpios; it only READS them):
```
	wcn@1 {
		reg = <1>;
		m2-wakeup-ap-gpios = <&ap_gpio 32 GPIO_ACTIVE_HIGH>;	/* rx data irq */
		m2-to-ap-irq-gpios = <&ap_gpio 94 GPIO_ACTIVE_HIGH>;	/* pub int */
	};
```

## dmesg: `dmesg | grep -i unisoc-wcn` (lines are prefixed `unisoc-wcn mmc1:8800:1:`)
Success, in order:
- `func1 enabled, blksz 840, ...` and `slave irq enable: ret 0, FBR 0x1ca = 0x..`
- `chipid 0x2355b001 (MLAB, ...)`
- `raw image (magic 0x1a0aa0), sending 947200 bytes (clamped ...)`
- `downloaded 947200 bytes to 0x40500000 in N ms` + `readback ok`
- `CP_RESET_REG 0x40088288 = 0x1` then `CP2 released, CP_RESET_REG now 0x0`
- `CP2 sync = CALI_WAITING`, `cali: tsx_dac 0xffff written`
- `PUB_INT_STS0 0x01 MEM_SAVE_BIN` + `mem_pd: ... acked SAVE_CP_MEM`
- **`CP2 boot finished (SYNC_ALL_FINISHED) N ms after release`**  <- the milestone line
- `rx type 0 chn 12 (loopcheck) ...` + **`loopcheck OK - CP2 is alive`** (bonus)

Failure signatures:
- `set block size 840 failed` -> host max_blk_size < 840; try 512 (protocol risk, vendor never did that).
- `cannot read chip id` / `readl ... failed: -110` -> direct mode dead: chip not out of reset, rails/clocks off
  after kexec, or 4-bit/50 MHz timing. Compare with the vendor log's AON dump.
- `readback MISMATCH` -> FBR address window or incrementing-address assumption wrong.
- `CP_RESET_REG ... = 0x0` before release -> CP2 already running (no cold reset); pwrseq power-off not working.
- `never reached CALI_WAITING, sync 0x...`: sync 0 = CP2 never ran (wrong load address/image, 26 MHz clock
  missing); other values = CP2 alive but in another state.
- `CP2 boot NOT finished` with status 0xF0F0F0F2 = CP2 stuck after cali (mem_pd? clock calibration?).
- `rx ... chn 14 (ASSERT)` = CP2 assert text (e.g. TX_DATA timeout); the text says why.
- `no loopcheck ack` with boot finished = TX/RX framing (ADMA vs our SDMA layout) - not a boot failure.

## Open questions / risks
1. **Rails + clocks are borrowed from the vendor kernel.** The chip needs vddwcn (AVDD12), vddwifipa (AVDD33),
   vddsim2 (dcxo18), vddkpled (rfcustom 2.8 V, Samsung quirk), the 32 kHz clock (aonapb-clk #2 from ext-32k +
   aonapb-gate #3), and the 26 MHz path: the chip runs in BUFFER mode, i.e. it gets 26 MHz from the sc2730 XTAL
   buffer, gated by the PMIC "WB request" bindings `avdd12-bound-wbreq <0x1ac8 0x1000 0 0x1000>`,
   `avdd33-bound-wbreq <0x1acc 0x04 0 0x04>`, `avdd12-parent-bound-chip <0x1a4c 0x01 0 0x01>` (ADI regs;
   addr/mask/unbound/bound). Milestone 1 enumerating proves enough is on for SDIO. If the vendor shutdown path
   (marlin_shutdown -> chip_power_off) turned AVDD33/rfcustom off or unbound the XTAL request, CP2 may stall at
   cali/boot. Fix then = a gta8-power.c-style ADI poke (LDO enable + the three bound bits), as done for eMMC/USB.
2. **GNSS-first on the vendor's first power-on.** The vendor boots GNSS (gnssmodem + GNSS cali backup) BEFORE BTWF
   on its first power-on (marlin_set_power() :2301-2336). We use the "later power-on" path 5.2 (BTWF only). Should
   be fine for CP2 boot; GNSS cali matters only for GPS.
3. **mem_pd not done**: Wi-Fi/BT RAM stays powered. Milestone 3's WIFI_OPEN/BT_OPEN handshake (mem_pd_mgr() :599)
   expects the saved bins and the powered-down state; port mem_pd_read_add_from_cp/sdio_read_mem_from_cp then.
4. **ADMA vs SDMA framing.** Vendor DT has `adma-tx; adma-rx` (descriptor chains built inside the vendor sdhci).
   We send/read plain CMD53 like the vendor's non-ADMA path. The byte stream should be identical, but the RX
   trailer location (vendor ADMA reads it from a separate 840-byte "dtbs" block) is unverified -> loopcheck may
   fail even if boot works.
5. **CP2 sleep**: we never allow sleep and ignore REQ_SLP. OK for a test; real use needs slp_mgr.
6. **`sdio-func-def = <3>`** (Samsung P211110-02599): vendor sends `at+debug=3` style commands after boot
   (platform/sysfs.c:226 wcn_set_sdio_pin). Skipped; probably an SDIO pin-function tweak for this board -
   revisit if the link misbehaves under load.
7. **Protocol version**: constants are from the UMW2652 headers of the same tree that shipped this firmware, so the
   sync address 0x405E73B0 / reset reg / packet header should match our wcnmodem partition. The Wi-Fi driver
   (sprdwl, milestone 3) is the real version risk.
8. **After kexec**: pwrseq gives CHIP_EN low 200 ms (proven in milestone 1). If `CP_RESET_REG` is already 0 at
   step 5, the chip was not cold-reset and the old CP2 is running.
9. Not covered: suspend/resume, unbind (only disables func1), re-download after assert, rx IRQ.
