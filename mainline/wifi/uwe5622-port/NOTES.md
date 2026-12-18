# Wi-Fi milestone 3 prep: Armbian uwe5622 on mainline 7.3.9 for the Tab A8 (compile-only)

Status Dec 17 03:53: **builds** for arm64 against ~/code/mainline 7.3.9 with our .config + WLAN/BT/uwe5622 symbols,
all built in (CONFIG_MODULES is off): `make ... drivers/net/wireless/uwe5622/` -> 0 errors, 0 warnings
(pristine + patches; the only warning seen, an unused `marlin_send_sdio_config_to_cp`, is fixed by patch 0003).
Not run on hardware. Tree restored afterwards (git status identical, .config byte-identical, auto.conf resynced).

Files here:
- `ml-add-uwe5622.sh` - idempotent: copies pristine ~/code/dl/uwe5622 (@5c07ece4) to drivers/net/wireless/uwe5622,
  applies `patches/*.patch`, adds the Makefile/Kconfig lines (undo line inside). NOT in ml-build.sh.
- `uwe-compile.sh [--keep]` - compile check: installs, sets config symbols, builds the dir, prints warnings, then
  removes everything and restores .config (+ syncconfig) and diffs `git status`. `--keep` leaves it installed.
- `mkpatches.sh <pristine> <modified>` - regenerates the patch files after editing a working copy.
- `patches/`: 0001 Kconfig/Makefiles (board flavor), 0002 gta8_board.c shim, 0003 boot flow, 0004 deferred Wi-Fi start.

## How uwe5622 finds and powers the chip (task 1)
- Layers: `unisocwcn` (wcn_bus + sdiohal + marlin boot/sleep/mem_pd/loopcheck, built as `uwe5622_bsp_sdio`),
  `unisocwifi` (sprdwl_ng FullMAC cfg80211 driver, no mac80211), `tty-sdio` (BT over SDIO -> /dev/ttyBT0 + rfkill).
  All three self-register platform devices ("uwe_bsp", "unisoc_wifi", "mtty") when no DT node -> **no DT node needed**
  - BUT only without CONFIG_WCN_PARSE_DTS, which the RK flavor adds: see "Test 68 fix".
- Board flavors are Makefile ccflags: AW (Allwinner H6/H616) = `-DCONFIG_AW_BOARD -DCONFIG_UWE5622`, RK = DT-parsed.
  The Armbian AW path is already "mainline style": chip_en/power are dummies ("need manually set GPIO"),
  the card is enumerated by the mmc core (mmc-pwrseq-simple on those boards too), sdiohal_remove_card() is a no-op,
  re-power = `mmc_hw_reset()` (pulses our pwrseq gpios 143/95). The only sunxi externs left
  (`sunxi_wlan_get_bus_index/oob_irq`, `sunxi_mmc_rescan_card`) are commented out / `#if 0`; the
  `allwinner,sunxi-btlpm` lookup only runs with BT_WAKE_HOST_EN, which we do not set. So nothing needed shimming
  except what this board adds (below).
- Chip variant: `CONFIG_UWE5622` = marlin3 lite: chipid reg 0x4083c208, MARLIN3L_AB 0x2355B001 (= ours), CP_START_ADDR
  0x40500000, FIRMWARE_MAX_SIZE 0xe7400 (= our 947200 B), SYNC_ADDR 0x405E73B0, CP_RESET_REG, PUB_INT regs, block size
  840 - all identical to our unisoc-wcn driver and the Samsung vendor (UMW2652). (UWE5621 = full marlin3 0x2355000x,
  UWE5623 = marlin3E; not ours.) We keep `CONFIG_UWE5622` without CHECK_DRIVER_BY_CHIPID.
- sdiohal protocol vs Samsung sdiohal (sprdwcn/sdio): same code base (same direct-mode FBR 0x15c addressing, func1
  reg 0x0f/0x20, puh packet headers, channel numbering, AON regs, mem_pd, loopcheck AT). Differences that matter
  are handled in patch 0003 (see "Boot flow").

## Our board flavor: `CONFIG_GTA8_WIFI_DEVICE_UWE5622` (selected by SPARD_WLAN_SUPPORT on ARCH_SPRD)
Reuses `CONFIG_AW_BOARD` + adds, all guarded by CONFIG_GTA8_WIFI_DEVICE_UWE5622:
- flags like the vendor build/live DT: CONFIG_UWE5622, WCN_SDIO/SLP/SWD, MEM_PD, SDIO_TX/RX_ADMA_MODE (live DT has
  adma-tx/adma-rx), external data irq (NOT inband), WCN_LOOPCHECK, WCN_POWER_UP_DOWN; built in (selects
  WCN_BSP_DRIVER_BUILDIN when !MODULES).
- `platform/gta8_board.c`: `gta8_wcn_pmic_power()` = exactly our unisoc-wcn step 2b (sc2730 regmap via the
  "sprd,sc2730" spi device: unlock 0x1bd0, 0x1a4c bit0=0, vddwcn 1.2 V, 0x1ac8|=0x1000, vddkpled 2.8 V, vddwifipa 3.3 V,
  0x1acc|=0x4) called in chip_power_on() before the card scan; off path (vendor marlin_shutdown order) only with
  `gta8_pmic_off=1`. `gta8_wcn_get_gpiod()` reads `m2-to-ap-irq-gpios` (ap_gpio 94 -> CP2 pub int, needed for
  mem_pd) and `m2-wakeup-ap-gpios` (ap_gpio 32 -> SDIO rx data irq) from the first DT node that has them = the
  `wcn@1` child already in wifi/dt-snippet.dtsi. No gpio 32 -> falls back to rx polling (logged).
- marlin_init = device_initcall (not late_initcall) so link order puts it before sprdwl/mtty.
- sprdwl device is added from a delayed work (`gta8_start_delay_ms`, default 3000; <0 = manual via
  `/sys/module/sprdwl_ng/parameters/gta8_start` - check the exact module dir name, it is KBUILD_MODNAME), after
  `wait_for_initramfs()`, because probing powers CP2 and loads firmware at once.
Bootargs (built-in prefixes): `uwe5622_bsp_sdio.gta8_pmic=0` (log only), `uwe5622_bsp_sdio.gta8_pmic_off=1`,
`sprdwl_ng.gta8_start_delay_ms=-1`. (Module names = the composite object names: uwe5622_bsp_sdio, sprdwl_ng, sprdbt_tty.)

## Boot flow: uwe5622 (patched) vs ours vs vendor
1. sprdwl probe -> start_marlin(WIFI) -> marlin_set_power -> chip_power_on: (dummies) -> **gta8 PMIC on** ->
   sdio_register_driver(SDIO_DEVICE(0,0)) -> probe (card already there; 2.5 s timeout) -> on later power-ons
   mmc_hw_reset() instead. Ours: sdio probe directly. Vendor: real regulators + chip_en + mmc rescan.
2. firmware: AW path (`is_btwf_in_sysfs=1`) reads with filp/kernel_read, first `/lib/firmware/uwe5622/wcnmodem.bin`,
   then `/lib/firmware/wcnmodem.bin`, exactly FIRMWARE_MAX_SIZE (0xe7400) bytes -> our initramfs file
   (ml-build.sh copies wifi/fw/wcnmodem.bin to /lib/firmware/) works unchanged; raw image (no WCNM/SEC header) is
   fine, the 8-byte functionmask skip is the same as ours. (Not request_firmware; that path is only used when
   is_btwf_in_sysfs=0. Same files either way.) Armbian's bundled `unisocwcn/fw/wcnmodem.bin.hex` is an Allwinner
   module image - do NOT use it (only with CONFIG_WCN_DOWNLOAD_FIRMWARE_FROM_HEX, which we do not set).
3. download 32 KiB chunks to 0x40500000, marlin_start_run (PUB_INT_EN0, CP_RESET bit0 clear) - same as ours.
4. cali: uwe5622 upstream writes a 32-bit `sdio_config` word at SYNC+0x1c and NO tsx_dac. Samsung's struct is
   28 bytes (u16 tsx_dac at 0x18, nothing at 0x1c) -> **patched**: write u16 0xffff at SYNC+0x18 (like the vendor
   log and our driver), no sdio_config, then CALI_WRITE_DONE.
5. **patched order**: vendor = cali -> mem_pd_save_bin -> check_cp_ready; upstream uwe5622 = check_cp_ready first
   (Allwinner firmware has no mem_pd). Our Samsung firmware spins in while(1) on MEM_SAVE_BIN until SAVE_CP_MEM, so
   GTA8 does mem_pd first (needs the pub-int gpio 94 irq; otherwise mem_pd times out after 2 s and CP2 never
   finishes). Unlike our driver, uwe5622's mem_pd_mgr saves the Wi-Fi/BT RAM and powers it down like the vendor,
   then downloads it back on wifi/bt open (vendor log lines ~6630-6670 / 8192-8225 show the same).
   check_cp_ready timeout raised 200 ms -> 2 s for GTA8.
6. runtime_get (sdio irq on), get_cp2_version / loopcheck AT over SDIO channels, then sprdwl: SYNC_VERSION,
   DOWNLOAD_INI (wifi ini), GET_INFO, SET_REGDOM, POWER_SAVE, OPEN -> wlan0 (same command sequence as the
   Samsung sprdwl_ng in logs/last_kmsg-kexec-test1.txt ~8236-8786).

## Files needed in the initramfs /lib/firmware
- `wcnmodem.bin` (have it: wifi/fw, 947200 B used) - or `uwe5622/wcnmodem.bin`.
- `wifi_2355b001_<N>ant.ini` - sprdwl's board/RF config (rf_marlin3.c, dir `/lib/firmware`). N comes from CP2 via the
  AT command `at+getantnum` (loopcheck.c get_board_ant_num), so it is 1 or 2; ship both names. Source: the tablet's
  **/vendor/etc/wifi_board_config.ini** (0x1bd0 = 7120 bytes; Samsung's sprdwl reads exactly that file, same
  wifi_nvm_parse() parser) - copy it read-only from the normal kernel (`cp /vendor/etc/wifi_board_config.ini`),
  keep it local (proprietary calibration).
- Optional/BT: `bt_configure_pskey.ini`, `bt_configure_rf.ini` (tty-sdio bt_init.c, request_firmware, also tries
  a subdir) - from the tablet's /vendor/etc (find them there; the vendor BT HAL loads them). `wifimac.txt` /
  MAC file not needed (random MAC; the vendor log also says "can't be found wifimac.txt").
- Not needed: gnssmodem.bin, connectivity_configure.ini / connectivity_calibration.ini (platform/rf/rf.c is not
  compiled), wifi_dbg.ini, unisoc_cp2log_config.txt (debug only).

## Switching between our unisoc-wcn and uwe5622
Both bind `SDIO_DEVICE(0x0000,0x0000)`; ours is `obj-y` and probes at boot, uwe5622 registers its sdio driver
only at Wi-Fi power-on -> if ours is built, it gets the card and boots CP2 itself, and uwe5622's scan times out.
**Build only one.** Now automated: `WIFI=uwe bash ml-build.sh` = uwe5622 (removes unisoc-wcn from the tree, runs
ml-add-uwe5622.sh, enables WLAN + SPARD_WLAN_SUPPORT + GTA8_WIFI_DEVICE_UWE5622 + WCN_BSP_DRIVER_BUILDIN + WLAN_UWE5622,
BT/tty-sdio off, copies wifi/fw/wifi_board_config.ini to /lib/firmware/wifi_2355b001_{1,2}ant.ini if present);
plain `ml-build.sh` = today's unisoc-wcn build and removes any uwe5622 leftovers. Manual steps, for reference:
1. in ml-build.sh: comment out the `ml-add-wcn.sh` line, remove `-d WLAN -d BT` and add
   `-e WLAN -e SPARD_WLAN_SUPPORT -e GTA8_WIFI_DEVICE_UWE5622 -e WCN_BSP_DRIVER_BUILDIN -e WLAN_UWE5622`
   (+ `-e BT -e TTY_OVERY_SDIO` later), add `bash ml-add-uwe5622.sh` (piped with tr -d '\r').
2. remove ours from the tree: `rm -rf drivers/misc/unisoc-wcn && sed -i '/unisoc-wcn/d' drivers/misc/Makefile`.
3. copy wifi_board_config.ini as /lib/firmware/wifi_2355b001_1ant.ini and _2ant.ini into the initramfs.
Back: the reverse (undo line in ml-add-uwe5622.sh, re-run ml-add-wcn.sh). A runtime switch (bootarg in our
driver that makes its probe return -ENODEV) would be a 3-line change in wifi/unisoc-wcn/wcn_boot.c if wanted;
not done here (out of scope for this folder).
Reboot: gta8_board.c has the same reboot notifier as our driver (armed by `gta8_wcn_cp2_released()` right after
marlin_start_run() succeeds): writes 0x1 to CP_RESET_REG 0x40088288 via sprdwcn_bus_reg_write, then unlock 0x1bd0,
0x1acc &= ~0x4, vddwifipa off, 0x1ac8 &= ~0x1000, vddwcn off. Logs `WCN gta8: reboot: CP2 back in reset` /
`... vddwifipa + vddwcn off`. Only on kernel_restart (reboot -f), not on a watchdog reset. marlin_shutdown()
runs after it but only calls no-ops on this board.

## First on-hardware test plan
DT: wifi/dt-snippet.dtsi as is (sdio1 + pwrseq + `wcn@1` with gpios 32/94). Bootargs: `printk.devkmsg=on`.
Then over ml-shell: `dmesg | grep -iE 'WCN|sdiohal|marlin|sprdwl|gta8|unisoc' | head -200`.
Success, in order:
- `WCN gta8: m2-to-ap-irq-gpios = gpio ...`, `sdiohal ... adma_tx:1, adma_rx:1, ... irq type:gpio`, `marlin_probe ok!`
- ~3 s later `gta8: adding unisoc_wifi device`, `start_marlin [MARLIN_WIFI]`, `WCN gta8: pmic before on ... after on`
- `sdiohal_probe: ... vendor=0x0000` + `probe ok`, chipid/`marlin3 lite`, firmware `from /lib/firmware/... start`
- `marlin_start_run read reset reg val:0x1`, `sync init_state:0xf0f0f0f1`, `gta8: tsx_dac 0xffff written`,
  `marlin_write_cali_data finish`, `mem_pd_save_bin entry`, `cp first power on`, `wifi/bt mem power down`,
  `check_cp_ready sync val:0xf0f0f0ff`
- CP2 version string (get_cp2_version / AT reply), `wifi ini path = /lib/firmware/wifi_2355b001_1ant.ini`,
  `[WIFI_CMD_SYNC_VERSION]rsp received`, `WIFI_CMD_DOWNLOAD_INI`, `WIFI_CMD_OPEN ... rsp received`
- `ip link` shows **wlan0**; `iw dev wlan0 scan` (needs iw in the initramfs busybox image - busybox has no iw;
  add a static iw or use `cat /proc/net/wireless` + wpa_cli later) lists APs. Then wpa_supplicant + udhcpc.
Failure signatures: `wait scan card time out` (ours still built, or card not enumerated - check mmc1), `marlin3 read
SYNC_ADDR error -110` (rails: check gta8 pmic lines), `cp version has no mem_pd function` + `sync val:0xf0f0f0f2`
forever (pub-int irq not firing -> check gpio 94 polarity/trigger: request is IRQF_TRIGGER_HIGH on the raw level),
`get ant config failed` (AT channel dead = our loopcheck-ack problem), `wifi_nvm_parse` open error (ini missing),
`API version not match` lines are normal (vendor shows them too).

## Risks (top first)
1. **SDIO data channel / rx irq** - our own driver never got the loopcheck ack. uwe5622 needs the same channel for
   AT (ant num, cp version) and all Wi-Fi commands. Now with a real gpio-32 irq + ADMA rx like the vendor, but if
   the irq polarity or the AP_INT/sleep handshake (slp_mgr, CP2 sleep vs AP wakeup over 0x1a2) is wrong, nothing
   comes back. Fallback knobs: build with `CONFIG_SDIO_INBAND_POLLING`-style polling (the shim already falls back
   to polling when gpio 32 is absent).
2. **Firmware/driver protocol skew**: Samsung firmware is the phone build of marlin3 lite (sprdwl_ng "sc2355"
   flavor, Android). uwe5622 is the OTT/box flavor (OTT_UWE, ATCMD_ASSERT, different cmd API versions). The
   vendor log already shows per-command API version negotiation (`API version not match` for cmds 65/87/90/91/
   144/162/250) - basic STA scan/connect cmds matched there, but struct layouts in uwe5622 may differ from
   Samsung's driver for some cmds/events. sdio_config / sync struct difference is handled; others may appear.
3. **ini format**: wifi_board_config.ini parsed by uwe5622's wifi_nvm_parse may not match field-for-field (the
   vendor itself got one DOWNLOAD_INI UNKNOWN_ERROR and still worked).
4. **mem_pd**: depends on the pub-int irq (gpio 94); the vendor flow then restores Wi-Fi RAM on WIFI open
   (mem_pd_mgr) - untested here.
5. **Timing at boot**: built-in probe at +3 s; if sdio1 is not enumerated yet, the 2.5 s scan wait fails and Wi-Fi
   stays off (no retry) -> raise gta8_start_delay_ms or start by hand (gta8_start).
6. Power: rails stay on after Wi-Fi off unless gta8_pmic_off=1; CP2 left running at mainline reboot can wedge the
   normal kernel's driver (see test 61).
7. Size: ~45k lines of vendor code built in; debugfs/procfs/log threads (wcn_log, rdc_debug, slp_test) all start.

## Test 68 fix (Dec 17, PC only, not yet run on the tablet)
**What was wrong.** The oops was `mdbg_proc` NULL (get_loopcheck_status+0x8 = `ldr w0,[x0,#0x1c8]`, mdbg_proc->fail_count;
not marlin_dev): proc_fs_init() never ran because **marlin_probe() never ran**. Cause: our arm64 .config also has
ARCH_SUNXI and ARCH_ROCKCHIP, so `SPARD_WLAN_SUPPORT` selected the RK and AW flavors next to GTA8. The RK Makefile block
added `-DCONFIG_WCN_PARSE_DTS` (+ RK_BOARD, SDIO_INBAND_INT, CHECK_DRIVER_BY_CHIPID, BT/WL_WAKE_HOST_EN), which compiles
out `platform_device_register(&uwe_device)` and makes the uwe_bsp driver match only a "unisoc,uwe_bsp" DT node (we have
none) -> driver registered, nothing to probe (objdump of test-68-era marlin_init: no platform_device_register call).
The same flags also skipped our gpio-32 data irq patch (it is in the !PARSE_DTS branch) and turned in-band irq on.
Empty /sys/bus/sdio/drivers before Wi-Fi start is **by design**: sdiohal registers its sdio driver inside
start_marlin -> chip_power_on (after the gta8 PMIC step), it was not part of the bug.

**What changed.**
- 0001: RK/AW selects get `&& !ARCH_SPRD`, RK/AW symbols `depends on !GTA8_WIFI_DEVICE_UWE5622` (stale .config values
  are dropped by olddefconfig); unisocwcn/Makefile `$(error)` if GTA8 is mixed with RK/AW. ml-build.sh also does
  `-d RK_WIFI_DEVICE_UWE562x -d AW_WIFI_DEVICE_UWE5622 -d AW_BIND_VERIFY` and prints them.
- 0003: `#error` in wcn_boot.c if PARSE_DTS/RK_BOARD/INBAND_INT/CHECK_DRIVER_BY_CHIPID leak into a GTA8 build;
  marlin_init logs register results and whether uwe_bsp probed; `marlin_probe_done` flag; start_marlin/stop_marlin
  return -ENODEV with a log line if not probed; get_loopcheck_status returns -ENODEV if mdbg_proc is NULL;
  new `marlin_gta8_wifi_ready()` (marlin_platform.h) = uwe_bsp probed AND the chip's SDIO func 1 exists.
- 0002: gta8_wcn_find_sdio_func(): wcn@1 DT node -> parent sdio1 platform dev -> mmcN host -> card -> "...:1" func,
  plus its bound driver name (warns if something other than sdiohal holds it, e.g. unisoc-wcn built in by mistake).
- 0004: gta8_wlan_start_work polls marlin_gta8_wifi_ready() every 500 ms (up to `sprdwl_ng.gta8_start_wait_ms`,
  default 30000) and only then adds unisoc_wifi; on timeout it logs and never calls start_marlin.
- Scratch compile (`T=~/ml-uwe` - a WSL restart wiped /tmp mid-session): 0 errors; FLAVOR only GTA8;
  wcn_boot flags now AW_BOARD MEM_PD SDIO_RX_ADMA_MODE (no PARSE_DTS/RK/INBAND); marlin_init calls
  platform_device_register again. New W=1 "unused" warnings (bt_wake helpers, marlin_match_table) are expected now.

**Expect on the next tablet test** (`dmesg | grep -iE 'WCN|gta8|sdiohal|marlin|sprdwl'`):
1. ~1.5 s: `marlin_init entry! (gta8: no DT node, self-registered uwe_bsp)`, `WCN gta8: m2-to-ap-irq-gpios = gpio ...`,
   `WCN gta8: m2-wakeup-ap-gpios = gpio ...` (sdiohal ext irq), `marlin_probe ok!`, `gta8: uwe_bsp probed (marlin_dev set)`.
   If instead `gta8: uwe_bsp NOT probed after init (dev X drv Y)` -> registration error code is in that line.
2. ~4.5 s: `gta8: ready: uwe_bsp probed, sdio func mmc1:8800:1, driver (none, sdiohal binds at power on)`, then
   `gta8: adding unisoc_wifi device (powers CP2)`, `start_marlin [MARLIN_WIFI]`, then the "First on-hardware test plan" list.
   (If the card is slow: `gta8: waiting for uwe_bsp + SDIO card (max 30000 ms)` first.)
3. Failure now = log, no oops: `gta8: Wi-Fi NOT started: ... not ready after 30000 ms`, or
   `start_marlin [..]: uwe_bsp (marlin) not probed, refusing`. After the "not ready" timeout, `echo 1 > /sys/module/sprdwl_ng/parameters/gta8_start` retries (not after a failed sprdwl probe: the device stays added).

### Test 70 follow-up (lookup returned -517 for 30 s although mmc1:8800:1 existed)
- Most likely the first DT node with `m2-wakeup-ap-gpios` was not wcn@1 (e.g. a leftover vendor marlin node whose
  parent has no platform device). Now `gta8_wcn_node()` prefers the node whose parent is `sprd,sdhci-r11` (or named
  `wcn`); also used for the gpio 94/32 lookups, which now log `(from /soc/.../wcn@1)`.
- The walk now goes by name: platform dev -> child `mmcN` (no ':') -> child `mmcN:RCA` -> child `mmcN:RCA:1`.
- With verbose (first try at ~4.5 s and the final try) each failing step logs a distinct line:
  `WCN gta8: sdio lookup: step 1: no DT node ...` / `step 2: ... no parent` / `step 3: no platform device for <node>` /
  `step 4: <pdev> has no mmcN host child (driver ...)` / `step 5: mmcN has no mmcN:RCA card child` /
  `step 6: card ... has no child ...:1`. Success line unchanged: `gta8: ready: ... sdio func mmc1:8800:1`.
- Scratch compile: 0 errors, no gta8_board warnings; patches regenerated and re-verified against the working tree.
