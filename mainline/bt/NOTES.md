# Bluetooth on mainline (uwe5622 tty-sdio) - Tab A8 (raw path proven on the tablet)

Status Dec 18: tests 96 + 98 (raw) PASS: vendor init done, HCI_Reset 0x00, manufacturer 1855, LE scan 2-3 devices.
Test 97 (`gta8.bt=hci`, N_HCI ldisc on ttyBT0) left NO mainline log at all - don't rerun hci mode unattended.
Replacement for hci mode: the userspace VHCI bridge below (`gta8.bt=vhci`, compile + PC tested only).

## VHCI bridge (Dec 18, not run on the tablet yet)
- Goal: a normal kernel hci0 (BlueZ-usable) without hci_uart: `bt/btvhci.c` (static aarch64 -> /bin/btvhci)
  opens /dev/ttyBT0 (cfmakeraw, like btscan) and /dev/vhci (CONFIG_BT_HCIVHCI=y, added to BT=1), writes the
  create packet `ff 00` (primary controller; vhci auto-creates one after 1 s anyway), reads back `ff 00 idx16`,
  writes the index to /tmp/btvhci.idx, then poll()s both: vhci->tty one packet per read as is; tty->vhci
  reassembles whole H4 packets (04 evt, 02 ACL, 03 SCO, 05 ISO; any other leading byte = SDIO padding, skipped)
  and writes each with one write(). Logs `gta8-btvhci: ...` to /dev/kmsg, including the first 80 packets each way
  (`> cmd 0x0c03`, `< evt cmd-complete 0x0c03 status 0x00`) = a trace of the kernel's own HCI init. `-t N` changes it.
- `btscan -m vhci [-x N]`: no tty, waits up to 20 s for /sys/class/bluetooth/hciN, HCIDEVUP (EALREADY ok), then the
  same command/scan sequence over the raw HCI socket as `-m hci`.
- bt-test.sh `gta8.bt=vhci`: rfkill unblock as before; if no ini (EN=-e) a short `btscan -m raw -e -i 0 -l 0`
  first; btvhci in the background (/tmp/btvhci.log); waits for the index; `btscan -m vhci -x N`. The bridge stays
  running afterwards (hci0 left up for BlueZ); `gta8.btvhci=stop` kills it after the scan. raw stays the default.
- PC tests (WSL, native gcc): `gcc -DBTVHCI_TEST ... && btvhci-test -s` = reassembly self-test, 2000 rounds of
  random 1-9 byte fragments with padding: PASS. End-to-end: pty as fake controller + SOCK_SEQPACKET pair as fake
  /dev/vhci (`-v fd:N`): commands + ACL reach the tty byte-exact; 5 packets (events, 205 B ACL, 258 B LE meta, SCO)
  fed in random 1-39 B fragments with padding arrive as 5 whole packets: PASS. btscan -m vhci not testable on the
  PC (no BT in the WSL kernel).
- Expected success lines: `gta8-btvhci: hci0 created on /dev/vhci, bridging /dev/ttyBT0 (H4)`,
  `gta8-btvhci: > cmd 0x0c03 plen 0` / `< evt cmd-complete 0x0c03 status 0x00`, ..., `gta8-bt: vhci bridge up: hci0`,
  `gta8-bt: hci0 present (vhci bridge)`, `gta8-bt: hci0 up (kernel init done)`, `gta8-bt: HCI_Reset: status 0x00`,
  `gta8-bt: dev LE ...`, `gta8-bt: RESULT: PASS N devices`.
- Risks: (1) the kernel's own init (hci_sync: LE features, read codecs, event mask page 2, ...) may hit a command the
  Unisoc firmware rejects or ignores -> `Bluetooth: hci0: ... timeout` and HCIDEVUP fails (`RESULT: FAIL vhci hci0
  up`); the btvhci trace shows which command was last. Fix then = vhci quirks (opcode bits) or answer that command
  in btvhci. (2) The kernel's register-time auto power-on runs init before btscan; harmless, but it powers off
  again after 2 s without mgmt (btscan's HCIDEVUP brings it back). (3) btscan's own HCI_Reset over the raw socket
  while the kernel has hci0 up resets controller state the kernel set up - fine for the scan, BlueZ should not
  run at the same time. (4) Kernel 'unexpected event' warnings from stray padding mis-parse are possible but
  padding is zeros, which are skipped.


## What was built
- Build switch `BT=1` in ml-build.sh (implies `WIFI=uwe`). Config: `RFKILL BT BT_HCIUART BT_HCIUART_H4
  TTY_OVERY_SDIO TTY_OVERY_SDIO_BT_VENDOR_INIT` (BT USB/SDIO/BCM/QCA/... and RFCOMM/BNEP/HIDP off). Without BT=1
  tty-sdio stays off exactly as before.
- Kernel driver = Armbian uwe5622 `tty-sdio` (module name `sprdbt_tty`), already in the tree copied by
  wifi/uwe5622-port/ml-add-uwe5622.sh. It self-registers a "mtty" platform device (no DT node; our test DT has no
  `sprd,mtty` node - the vendor's live DT only gives it the name "ttyBT", no gpios), makes `/dev/ttyBT0`
  (H4 byte stream over SDIO channels: TX 3, RX 17) and an rfkill switch named `bluetooth`, initially blocked.
- New uwe5622 patch `0005-gta8-bt-raw-without-ini.patch` (tty-sdio/bt_init.c, GTA8 only): if
  `bt_configure_pskey.ini` is missing, rfkill unblock keeps the core powered "raw" (log line below) instead of
  powering it down with an error. Listed in mkpatches.sh.
- Nothing BT-specific was needed in gta8_board.c: the vendor DT has no BT gpio (only marlin3's
  `permit-ap-send-gpios` ap_gpio 121 and `m2-to-ap-coexist-gpios` ap_gpio 119, both unused by uwe5622's AW path),
  and BT power = `start_marlin(MARLIN_BLUETOOTH)` through the same marlin bus/PMIC path Wi-Fi uses.
- `btscan.c` (static aarch64, built by ml-build.sh into /bin/btscan): talks HCI itself, no BlueZ.
  `-m raw` (default) = H4 straight over /dev/ttyBT0; `-m hci` = kernel N_HCI line discipline (H4) -> hci0,
  HCIDEVUP, same commands over a raw HCI socket. Sequence: [0xFCA1 core enable with -e] -> HCI_Reset -> Read
  Local Version -> Read BD_ADDR -> event masks -> inquiry mode EIR -> Inquiry 10.24 s -> remote name requests
  (max 4) -> LE active scan 10 s. Every new device -> `gta8-bt: dev ...` in the kernel log. Tested on the PC
  against a fake H4 controller on a pty (with 4-byte SDIO padding): PASS 3 devices (BR + EIR name + LE).
- `bt-test.sh` (/bin/bt-test.sh): waits for wlan0 (max 60 s, `gta8.btwait=N`), unblocks rfkill `bluetooth`,
  waits for /dev/ttyBT0, runs btscan (raw; if the controller is silent and no vendor init ran, retries with -e).
  Bootargs: `gta8.bt=0` skip, `gta8.bt=hci`, `gta8.bt=both`. Logs to /tmp/btscan-<mode>.log too.
  **Line for mlinit/init.sh** (after the touchpaint/gpu-proof lines):
  `[ -x /bin/bt-test.sh ] && { /bin/bt-test.sh & log "bt-test started"; }`

## How BT starts (order)
1. ~1.5 s: marlin_init/uwe_bsp probe; tty-sdio probe: `mtty_probe init device addr`, rfkill `bluetooth` (blocked).
2. ~4.5 s: Wi-Fi start work -> start_marlin(WIFI) -> PMIC rails, CP2 firmware download (wcnmodem.bin contains the
   BT part, "bt 0x1a8000-0x1de200"), mem_pd saves Wi-Fi/BT RAM and powers both down, CP2 ready. wlan0 appears.
3. bt-test.sh: wlan0 seen -> +2 s -> `echo 0 > /sys/class/rfkill/rfkillN/soft` -> bluetooth_set_power ->
   start_marlin(MARLIN_BLUETOOTH) (mem_pd restores the BT RAM, BT power bit) -> sprd_bt_init: PSKEY 0xFCA0 (176 B),
   RF 0xFCA2 (252 B), core enable 0xFCA1 - sent from the kernel over the BT channel while the tty is still closed.
4. btscan opens /dev/ttyBT0 and does the HCI sequence above.

## Files for /lib/firmware (optional, proprietary - keep local)
`bt_configure_pskey.ini`, `bt_configure_rf.ini` from the tablet's /vendor/etc (find the exact path there; the
Unisoc libbt-vendor loads them). Put them in scripts\mainline\wifi\fw\ (gitignored/local like wcnmodem.bin);
ml-build.sh BT=1 copies them if present. **Not on the PC today** -> today's build runs the raw path. The parser
needs every key bt_init.c expects (PSKEY 176 B / RF 252 B); Samsung's files may have different keys -> then
"incomplete or malformed, PSKEY length N" and rfkill unblock fails (see risks).

## Expected log lines (`dmesg | grep -iE 'gta8-bt|bluetooth|mtty|sprd_bt|hci_cmd|MARLIN_BLUETOOTH'`)
Success:
- `mtty_probe init device addr: ...`, `-->rfkill_bluetooth_init` / `<--rfkill_bluetooth_init`
- `gta8-bt: wlan0 present after Ns (CP2 booted), starting BT`, `gta8-bt: unblocking /sys/class/rfkill/rfkillN ...`
- `bluetooth_set_power: start_block=0`, `start_marlin [MARLIN_BLUETOOTH]`
- with ini: `woble_data_recv opcode: 0xFCA0, status: 0` (and 0xFCA2, 0xFCA1), `Bluetooth vendor init done (PSKEY 176 B, RF 252 B)`
  without ini: `gta8: bt_configure_pskey.ini missing: BT core powered WITHOUT vendor init (raw)`
- `bluetooth_set_power: end_block=0`, `mtty_open device success!`
- `gta8-bt: HCI_Reset: status 0x00`, `gta8-bt: local version: hci .. manufacturer N ...` (any answer = controller alive), `gta8-bt: own BD_ADDR ...`
- `gta8-bt: dev BR XX:..:XX rssi -NN class 0x...... name '...'`, `gta8-bt: dev LE XX:.. (random) rssi -NN name '...'`
- `gta8-bt: inquiry complete: N BR/EDR devices`, `gta8-bt: LE scan 10 s: N LE devices`
- **`gta8-bt: RESULT: PASS N devices (br X, le Y)`**  (needs any BT device nearby: phones, earbuds, TVs advertise LE)
Failure signatures:
- `gta8-bt: RESULT: FAIL no bt rfkill` - sprdbt_tty not built/probed.
- `bluetooth_power_on: start_marlin failed` / `write .../soft failed` - marlin path (CP2 not up, mem_pd).
- `hci_cmd_send_sync CMD_TIMEOUT for CMD: 0xFCA0` - BT channel dead (no RX on channel 17) or BT core not running.
- `gta8-bt: no reply to HCI_Reset` then the `-e` retry also silent -> `RESULT: FAIL controller silent`.
- `controller: HARDWARE ERROR` / `bluetooth_reset:reset callback coming` / `cp2 asserts in dmesg: >0` - CP2 assert.
- `RESULT: FAIL controller alive=1 but no devices heard` - controller works, RF/PSKEY (or nothing nearby).

## Risks (top first)
1. **No PSKEY/RF ini on the PC.** Without them the BT core may refuse HCI_Reset or run with wrong RF/BD address;
   0xFCA1 enable without PSKEY could even assert CP2. Best fix: copy /vendor/etc/bt_configure_{pskey,rf}.ini
   read-only from the normal kernel into wifi\fw\ and rebuild BT=1. Samsung's key set may differ from the
   Allwinner/Armbian layout bt_init.c expects (176/252 B) - then patch build_pskey/build_rf, or send the raw files
   from userspace (btscan could grow a `-p` option).
2. **CP2 asserts / protocol skew**: Samsung phone firmware (MARLIN3_20A_W24.24.2) vs the TV-box uwe5622 driver;
   Wi-Fi commands matched, BT's SDIO channel numbers (TX 3 / RX 17) and the 4-byte header are the AW layout -
   unverified against the vendor. A CP2 assert takes Wi-Fi down too (Wi-Fi tests in the same run lose their link).
3. **mem_pd BT RAM restore**: start_marlin(BT) must download the saved BT RAM back (mem_pd_mgr) - untested here;
   if wrong, CP2 runs garbage in the BT region -> assert.
4. **Sleep/wakeup**: AP<->CP2 sleep handshake (slp_mgr) and the BT wake paths (/proc/bluetooth/sleep/btwrite,
   WOBLE) are not wired to any gpio; the vendor DT has no bt-wake gpio, so BT traffic relies on the SDIO data irq
   (gpio 32) + pub int (gpio 94) like Wi-Fi. If CP2 sleeps between commands, replies may stall -> btscan timeouts.
   `echo 1 > /proc/bluetooth/sleep/btwrite` forces wake if needed.
5. **hci mode**: the kernel's own HCI init (HCIDEVUP) sends more commands (LE features, etc.); unknown vendor
   replies can fail HCIDEVUP - raw mode is the default for that reason.
6. BD address: without the ini/addr_mgt the controller uses its default (maybe 00:00:00:00:00:00) - scanning still
   works; connecting later needs a real address (`sprdbt_tty.bdaddr=` bootarg).
7. Reboot: the CP2 reboot notifier in gta8_board.c resets CP2 for Wi-Fi + BT alike; BT adds no extra state.
