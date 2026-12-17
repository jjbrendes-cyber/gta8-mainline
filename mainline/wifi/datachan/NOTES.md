# Wi-Fi data channel: why CP2 boots but never answers the loopcheck (Dec 17, source-only analysis)

Status: patch written + compile-checked (scratch copy /tmp/ml-dc, `make W=1 drivers/misc/unisoc-wcn/`: 0 warnings,
0 errors; the apply script is idempotent). Not run on hardware. ~/code/mainline was only read.

Files:
- `patches/0001-unisoc-wcn-datachan.patch` - against drivers/misc/unisoc-wcn as ml-add-wcn.sh installs it: new
  `wcn_data.c` (data channel), old loopcheck code removed from wcn_boot.c, `wcn_pub_int_poll()` made non-static,
  Makefile + wcn.h hooks.
- `ml-add-datachan.sh` - run after `wifi/ml-add-wcn.sh` (idempotent, `ML=<tree>` for a scratch tree, undo line inside).
- `datachan-compile-scratch.sh [--fresh]` - the compile check above. `mkpatch.sh <orig> <new>` - regenerates the patch.

Vendor = Samsung 4.14 `~/code/kernel-gta8/drivers/misc/sprdwcn/`; uwe = Armbian `~/code/dl/uwe5622/unisocwcn/`;
vendor log = `logs/last_kmsg-kexec-test1.txt`.

## 1. How the vendor talks to CP2 after boot
- **RX trigger = out-of-band GPIO, level high.** `sdiohal_parse_dt()` sdio/sdiohal_main.c:972 takes
  `m2-wakeup-ap-gpios` (live DT: ap_gpio 32, flag ignored - raw `of_get_named_gpio`); `sdiohal_probe()` :1181
  `request_irq(IRQF_TRIGGER_HIGH)`, then disables it; `sdiohal_runtime_get()` :1097 enables it after boot (vendor log
  :6648 "sdiohal_runtime_get enable irq ok"). Handler :823 disables the irq and wakes the rx thread; the thread
  re-enables it (level high again) after the drain (sdiohal_rx.c:352 -> :814). CP2 drives that pin from its GPIO1
  (the pull-up we clear in step 2, sdiohal_main.c:1066). No in-band SDIO irq: `sdio_claim_irq` is never called, so
  CCCR IEN stays 0 - same as ours. `cap-sdio-irq` in our DT is therefore irrelevant.
- **PUB_INT** (CP2 -> AP mailbox: MEM_SAVE_BIN, REQ_SLP, BT/WIFI_OPEN): `m2-to-ap-irq-gpios` = ap_gpio 94
  (platform/wcn_boot.c:1050), `IRQF_TRIGGER_HIGH` (sleep/sdio_int.c:190), status AON 0x1f0, clear 0x1d0.
- **Block size 840, func1 enable, FBR 0x1ca |= 3**: sdiohal_main.c:1159-1172 (identical in ours).
- **DT says `adma-tx; adma-rx`** (live DT sprd-marlin3 node; read at sdiohal_main.c:957-961).
  - TX (sdiohal_config_packer_chain() :197, dir=write): `[puh][payload, 4-aligned]... + eof_buf padded to 840` in one
    CMD53 fixed-address to func1 0x20. eof_buf = puh with eof=1, rest 0 (sdiohal_common.c:1289). Byte-identical to
    the non-ADMA packer (sdiohal_tx.c:12-54) and to ours.
  - **RX (dir=read) is NOT the same as the non-ADMA path**: ONE CMD53 of `pac_num x 1680` (one packet per 1680-byte
    MAX_PAC_SIZE slot) `+ 840` (the "dtbs" block, SDIOHAL_DTBS_BUF_SIZE). The trailer is the last 8 bytes of the dtbs
    block: `valid_len`, then **number of packets for the next read** (sdiohal_rx.c:264-302, parser :95-154).
    First read: pac_num = 1 (:242) -> 2520 bytes. Non-ADMA (:303-327): read `dtbs` BYTES, contiguous packets,
    trailer at the end of what was read, "next" = byte count.
  - Which layout CP2 uses is a firmware setting: newer firmware takes it from an `sdio_config` word at SYNC+0x1c,
    bit4 `sdio_rx_mode: 0 = adma, 1 = sdma` (uwe platform/wcn_boot.c:160-217, sent by
    marlin_send_sdio_config_to_cp_vendor() :2166). Samsung's sync block is 28 bytes and the Samsung host never
    writes one, so this firmware runs its default = **ADMA layout**, which is what the vendor host reads.
- **Channels/format**: AT tx = channel 0, puh type 0 / subtype 0 (sdiohal_common.c:459, platform/wcn_txrx.h:93);
  rx channel = subtype + 12: 12 loopcheck, 13 AT reply, 14 assert, 15 log (wcn_txrx.h:94-98, sdiohal_rx.c:13).
  puh = pad:6 csum:1 len:16 eof:1 subtype:4 type:4 (include/misc/wcn_bus.h:228). Loopcheck string
  `at+loopcheck=<now_ms>,<boot_ms>\r\n`, sent with `sprdwcn_bus_push_list_direct` (platform/loopcheck.c:29-74,
  :134), reply awaited 4 s on chn 12 (:146).
- **First data exchange in the vendor log**: right after "enable irq ok" (:6648) the host sends AT on chn 0 (:6655,
  `at+spatgetcp2info` from wcn_firmware_init(), platform/sysfs.c:236), a 1 KiB log block arrives (:6657) and 2.8 ms
  later the AT reply "WCN_VER:...MARLIN3_20A_W24.24.2..." (:6662). Then at+armlog/at+loglevel/at+debug=43.
  Loopcheck itself starts 2 s later (loopcheck.c:171). So CP2 answers AT within ms, in the state we reach.
- **Nothing else is required before CP2 talks**: no host-ready register. Sleep: `slp_mgr_wakeup()`
  (sleep/slp_mgr.c:60) writes CP_SLP_CTL 0x1a2 = 0 only if the host had allowed sleep before (state is reset to
  STAY_AWAKING at power-on, :109), so the vendor's first tx does no wake write either. Sync block (28 bytes):
  init_status, mem_pd bt/wifi start/end, prj_type, u16 tsx_dac (written 0xffff) - nothing about the bus.

## 2. Ours (test 60) vs vendor, step by step
| | vendor | unisoc-wcn (test 60) | uwe5622-port |
|---|---|---|---|
| func1 enable, blksz 840, FBR 0x1ca | yes | same | same |
| CCCR IEN / in-band irq | off | off | off (external irq) |
| rx trigger | gpio 32 level-high irq, re-armed after drain | **none**: no gpio in DT, ONE blind read 200 ms after tx | gpio 32 irq (TRIGGER_HIGH) |
| rx layout | **ADMA**: pac x 1680 + 840, trailer at end of dtbs, next = packet count | **SDMA**: 1680 bytes, trailer at 1672, next = bytes | ADMA (SDIO_RX_ADMA_MODE) |
| drain boot output before 1st command | yes (irq enabled before AT) | no | yes |
| tx layout | puh+payload+eof, padded 840 | same | same |
| CP sleep handling | REQ_SLP -> forbid while a module is active | ignored (never writes 0x1a2) | slp_mgr |
| mem_pd | saves + powers down Wi-Fi/BT RAM, acks | ack only (RAM stays on) | like vendor |
| first command | at+spatgetcp2info | at+loopcheck | AT (cp2 version) |
| sdio_config word | not written (28-byte sync) | not written | not written (patched out) |

## 3. Ranked candidates
1. **RX layout mismatch (ADMA vs SDMA)** - high. CP2 queues `1680 + 840` bytes with the trailer at 2512; we read 1680,
   looked for the trailer at 1672 (inside slot 0 padding -> valid 0 -> nothing parsed) and left CP2's transfer half
   done, which can also block everything CP2 sends afterwards. Fix: read in the vendor ADMA layout (patch default).
2. **No rx trigger / one blind read** - high (partly fixed already by the wcn@1 node built for test 61). With no gpio we
   read once at 200 ms. The patch polls gpio 32 (raw level, vendor semantics) every 1-2 ms and drains while it is high,
   up to 4 s per command; boot-time output is drained first (the vendor gets a 1 KiB log block before the AT reply).
3. **Wrong/missing pin or polarity of gpio 32** - medium. Live DT flags = 1 (active low) but the vendor ignores them and
   uses raw level-high. The patch logs the raw level before/after each step, counts rising edges with a do-nothing irq,
   and stops reading on it if it stays high with nothing to read (stuck/inverted).
4. **CP2 asleep when we send** - low-medium. We ignore REQ_SLP and never touch CP_SLP_CTL. The patch writes 0x1a2 = 0
   (ap_wakeup_cp) before each tx and waits up to 5 ms for BTWF_SLP_STS[7:4] to leave the sleep values (vendor
   slp_mgr_wakeup); logs both. Harmless if CP2 was awake.
5. **mem_pd not done like the vendor** (RAM not powered down / not re-downloaded) - low: the vendor's AT reply arrives
   while CP2 sits in the same "wifi/bt power down, wait event" state; AT/loopcheck run in the always-on code.
6. **Host side (sdhci-sprd, multi-block CMD53 reads of 840-byte blocks)** - low: multi-block writes of 840 work
   (947200-byte download + readback), but a multi-block READ was never done. A read error shows as VERDICT D.
7. Not causes (checked equal): block size, func1/FBR setup, channel numbers, puh bit layout, eof block, tx padding,
   loopcheck string, chip/firmware (same image the vendor loads).

## 4. What the patch does (`unisoc_wcn.*` bootargs)
Step 9 becomes `wcn_data_check()`: log setup + register dump -> CP wakeup -> drain boot output (300 ms) ->
`at+spatgetcp2info` + wait for chn 13 -> `at+loopcheck=...` + wait for chn 12 -> one blind read if nothing came ->
dump -> summary + one VERDICT line. Params: `rx_adma` (1; 0 = old SDMA layout), `rx_wait_ms` (4000), `cp_wakeup` (1),
`get_ver` (1), `blind_rx` (1), `cccr_ien` (0; 1 = set CCCR IEN so CCCR INT shows in-band irqs, host irq stays off),
`gpio_irqs` (1; edge counters on gpio 32/94). Dumps: CCCR IOE/IOR/IEN/INT/BUSIF/CAP, F1 block size (0x110/1),
FBR 0x1ca, CP_SLP_CTL, PUB_EN0/PUB_STS0, BTWF_SLP_STS, AON 0x140/0x144, raw gpio 32/94, edge counts.
Safety caps: max 64 reads per run, 16 per drain.

## 5. One-run test plan
Build: ml-build.sh as for test 61 (DT with `wcn@1` gpios 32/94) plus, after its `ml-add-wcn.sh` line,
`tr -d '\r' < wifi/datachan/ml-add-datachan.sh | bash`. No extra bootargs. Then
`dmesg | grep -E 'unisoc-wcn|datachan|loopcheck' | cut -c1-300`.

Read it in this order:
- `datachan: rx layout ADMA ..., rx gpio32 yes (level L)` - L should be 0. `gpio32 ... counter: 0` = edge irq ok.
- `datachan after boot @.. : ... INT=xx ... PUB_STS0=.. BTWF_SLP(148)=.. | gpio32(rx)=..` - baseline.
- `cp wakeup: CP_SLP_CTL was XX ... BTWF_SLP_STS a -> b (awake)` - "STILL ASLEEP" = sleep handshake is the problem.
- `boot-drain: gpio32 0 -> 1 at +N ms` and `rx#1 adma read 2520 (pac 1): valid V next X | ...` followed by
  `rx adma[0]: type 0 chn 15 (log) ...` = CP2 output arrives -> **candidate 1/2 confirmed fixed**.
- `rx ... chn 13 (atcmd) len ..: WCN_VER:Platform Version:MARLIN3_20A...` = AT works.
- **`loopcheck OK - CP2 is alive (data channel works, layout adma)`** = done; next milestone 3 (uwe5622 / sprdwl).
- VERDICT lines when it fails:
  - **B** AT reply but no loopcheck ack: channel works; look at the loopcheck payload/timing (vendor waits 2 s first).
  - **C** packets but no reply: look for `chn 14 (ASSERT)` text = CP2 says why.
  - **D** read errors (`adma read 2520 ... failed: -110` etc.): host can't do the multi-block read or wrong size;
    rerun with `unisoc_wcn.rx_adma=0` to compare (old 1680-byte read).
  - **E** gpio32 rose but nothing parsed: layout mismatch the other way -> rerun with `unisoc_wcn.rx_adma=0`.
    Also compare in the rx#1 line: `dtbs tail` (ADMA trailer) vs `sdma-trailer@1672`; the one with sane small numbers
    is the real layout.
  - **F** gpio32 high from the start: polarity/pinmux of ap_gpio 32 (check `/sys/kernel/debug/gpio`), or the irq pin
    is a different one.
  - **G** gpio32 never moved and no packet: CP2 did not answer at all. Check the dumps: `IOR` bit1 must be 1,
    `BTWF_SLP` not a sleep value, `PUB_STS0` (REQ_SLP 0x04 pending?). Next run: `unisoc_wcn.cccr_ien=1` (does `INT`
    show 0x02 = CP2 signalling in-band instead?).
  - **H** no rx gpio in the DT.
- `datachan summary: ... reads R (err E, empty M) | packets P` + per-channel counts on every run.
Cost if CP2 sends nothing: ~4 s per command + at most one 10 s CMD53 timeout from the blind read (`blind_rx=0` skips it).
Undo: see the line in ml-add-datachan.sh (re-run wifi/ml-add-wcn.sh + delete wcn_data.c).

## Notes for milestone 3 (uwe5622-port)
The uwe5622 port already uses ADMA rx + the gpio-32 level irq + mem_pd like the vendor, i.e. what this patch adds to
our driver. If this patch gets the loopcheck ack, the uwe5622 data path is very likely right too; if it gets VERDICT E
with adma and success with `rx_adma=0`, uwe5622 needs `CONFIG_SDIO_RX_ADMA_MODE` off for GTA8.
