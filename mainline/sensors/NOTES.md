# Tab A8 sensors on mainline: findings (Dec 18 2026, offline research, nothing run on the tablet)

Sources:
- `display/live.dts` (decompiled live DT of the 4.14 kernel)
- `logs/test106/ut-dmesg-after-test106.txt` (normal UT kernel boot log: sensor probe results)
- `scripts/mainline/logs/last_kmsg-kexec-test1.txt`
- vendor tree `~/code/kernel-gta8` (WSL gta8-build)
- mainline `~/code/mainline` (7.3.9)

## 1. Which sensors are fitted, and on which bus

| Sensor | Part | Bus | Evidence |
|---|---|---|---|
| Accelerometer | **Bosch BMI320** (IMU) | **CM4 sensor hub** (its own I3C/I2C) | ut-dmesg:10868-10874 "try compatible sensor: accelerometer_bmi320 ... init sensor success". bmi220 and icm42607 were tried first and failed (ret 248). |
| Gyroscope | BMI320 (same chip) | CM4 hub | ut-dmesg:10897-10903 |
| Magnetometer | **Memsic MMC5603** | CM4 hub | ut-dmesg:10915-10921 (qmc6308 failed first) |
| Ambient light | **STK3x1x** (type 123 "first light") and/or **LTR-578ALS** (type 124 "second light"), fused as "dual_light" (type 5) | CM4 hub | ut-dmesg:10984-11014. Both report "init sensor success", so the opcode download probably doesn't check the chip ID. Which one is really fitted is **unconfirmed** (see 5.1). |
| Proximity | none | - | prox_cali_info.size = 0 (ut-dmesg:11028). Hub sensor types 6/8/121 "request_send_firmware failed" (:10970-10981). |
| Hall (cover) | hall IC on **AP GPIO 84** | AP GPIO | live.dts:799-803 `hall_detect { hall,nirq-gpio = <ap_gpio 0x54 0> }`. Vendor driver `drivers/misc/hall/hallsensor.c:49-60`: level 0 = NEAR (cover closed). It reports EV_SW SW_FLIP (:68, :79, :114). |
| SAR / grip | TYHX HX9031A @0x29 (sx933x @0x28 is an alternative footprint) | AP I2C1 0x70400000 | live.dts:1322-1340. CONFIG_INPUT_HX9031A=y. The driver is active at runtime (test1 kmsg:8042 hx9031a_batch_store). Used for RF SAR only, so it doesn't matter for a desktop. |
| TCS3430 color/ALS | **NOT FITTED** | AP I2C4 0x70700000 @0x39 | live.dts:1549-1561, but ut-dmesg: "tcs3430 4-0039: ... failed 2x to write register 91 ... probe of 4-0039 failed with error -5". It is a reference-design node (`ums512-wifionly-overlay.dts:872`); the module is in the vendor socko. |
| VL53L0 ToF | **NOT FITTED** | AP I2C4 @0x52 | ut-dmesg: "vl53l0 doesn't exist", probe error 19 |

Bottom line: every sensor that matters for screen rotation or brightness (accel, light) sits behind the CM4 sensor hub. None of them can be reached from the AP I2C buses. The only AP-side sensor nodes (tcs3430, vl53l0) are not populated. The hall sensor is a plain GPIO.

The hub's sensor buses are inside the CM4 subsystem. The AON clock regs list `CGM_CM4_I3C0/I3C1/SPI` (`include/dt-bindings/soc/sprd,sharkl5pro-regs.h:1216-1218`). Neither bus is in the AP DT, and mainline has no Unisoc I3C driver.

## 2. Mainline drivers / DT for AP-reachable sensors

- **Hall: DT only, no new code.** Use a `gpio-keys` switch on `&ap_gpio 84` active-low, EV_SW / SW_LID. Mainline `gpio-sprd.c:165` supports IRQ_TYPE_EDGE_BOTH. KEYBOARD_GPIO + GPIO_SPRD are already in ml-build.sh. Draft: `sensors/dt-snippet.dtsi`.
- tcs3430 / vl53l0: not fitted, so nothing to do. For reference, mainline has tcs3472/tcs3414 but no tcs3430.
- hx9031a: mainline has no driver; it has hx9023s, which is a different chip. Low value.
- I2C controller, for reference: mainline `drivers/i2c/busses/i2c-sprd.c` ("sprd,sc9860-i2c") already runs AP I2C4 for the charger (`charger/dt-snippet.dtsi`). It needs clocks enable/i2c/source (`<&apapb_gate CLK_I2C4_EB>, <&ap_clk CLK_AP_I2C4>, <&ext_26m>`) and an `i2cN` alias, otherwise `i2c_add_numbered_adapter` fails. I2C1 (0x70400000, GIC SPI 12, CLK_I2C1_EB / CLK_AP_I2C1, live.dts:1308-1320) would follow the same pattern if hx9031a is ever wanted.
- For later, once the hub works: mainline 7.3.9 has drivers for the same parts on a direct bus (magnetometer/mmc5633.c matches "memsic,mmc5603", light/stk3310.c, imu/bmi323; no bmi320, no ltr578). These do not help here: the chips are wired to the CM4, not to the AP.

## 3. Vendor sensor hub: how the AP talks to it

Stack (vendor 4.14):
```
drivers/iio/sprd_hub/shub_core.c (3407 lines)    IIO device "sprd-sensor", sysfs class sprd_sensorhub/sensor_hub
drivers/iio/sprd_hub/shub_protocol.c (414)       packet framing
drivers/soc/sprd/modem/sipc/{smsg,smem,sbuf,sipc}.c (~3.2k of 10k)   SIPC transport
drivers/staging/sprd/mailbox/sprd_mailbox*.c (~3k)                    mailbox (live DT "sprd,mailbox" @0x320a0000, version 3, sprd,sensor = 6)
```

- **Firmware**
  - The CM4 image lives in the `pm_sys` partition (live.dts:7409 lists pm_sys in the vbmeta parts). It runs at 0x88040000 (live.dts:5575, scproc "pmic"; core reset = aon_apb 0x8c bit0, live.dts:5562-5567). The bootloader starts it. It is the same PM_SYS co-processor that feeds the PMIC watchdog (`/dev/sctl_pm` "watchdog rstoff" in tablet-jump.sh).
  - Per-sensor "opcode" blobs (`shub_fw_<type>_<chip>_cali`) are read by the AP from `/mnt/vendor/sensorhub/` and downloaded to the CM4 (shub_core.c:500-630).
  - Calibration comes from `/mnt/vendor/productinfo/sensor_calibration_data/{acc,...}`.
  - All of these are PROPRIETARY. Keep them out of scripts\mainline.
- **SIPC**
  - dst = SIPC_ID_PM_SYS = 6 (shub_core.c:3276). `sipc@d000 "sipc-pmsys"`, `sprd,dst = <6 1 6>` (dst, mailbox core 1, sensor core 6). There are two smem pools: AP 0x0000dc00 (CM4 view 0x2000bc00, 8 KiB) and AP 0x88000000 (CM4 view 0x18000000, 256 KiB) (live.dts:5606-5611).
  - smsg = one 8-byte mailbox message `{u8 channel, u8 type, u16 flag, u32 value}` (`include/linux/sipc.h:40-45`). Types: OPEN=1, CLOSE, DATA, EVENT=4, CMD, DONE=6, ... (sipc.h:225-241).
  - CORRECTION (Dec 18 evening, from sipc.c/sbuf.c/spipe.c): spipe_pm has no `sprd,smem`, so sbuf_create_ex uses pool **0** = AP 0x0000dc00 (AON IRAM), CM4 0x2000bc00, 8 KiB - NOT the 0x88000000 pool. spipe_pm is the first allocation, so its header should sit at 0xdc00 (size 0x44 + 2*(0x180+0xb00) = 0x1944); slog_pm/sctl_pm follow (~0x1948, ~0x1e70). Stage 0 of gta8-shub checks this.
  - Channel = SMSG_CH_PIPE (4) = the same sbuf as spipe "spipe_pm" (live.dts:5617: channel 4, 2 rings, rx 0xb00, tx 0x180). Ring 0 = commands/wake-up data, ring 1 = non-wake-up data (shub_core.c:183, 293, 333).
  - sbuf handshake: AP sends OPEN(magic) and waits for OPEN back. It allocates `sbuf_smem_header {ringnr; sbuf_ring_header[ringnr]}` (8 u32 each: tx addr/size/rd/wr, rx addr/size/rd/wr, sbuf.h:28-46) plus the ring buffers in smem. Then it sends DONE flag SMSG_DONE_SBUF_INIT with value = header address in the CM4 view (sbuf.c:248-270). After that, EVENT WRPTR/RDPTR messages signal ring updates.
- **Shub packets** (shub_protocol.h)
  - Format: `7e 7e 7e 7e | type | subtype | len16 | crc16 | data | datacrc16`, header 10 bytes.
  - Subtypes: ENABLE 0, DISABLE 1, BATCH 2, FLUSH 3, DATA 4, LOG 5, DOWNLOAD_OPCODE 6, DOWNLOAD_CALIBRATION 7, RESPONSE 8.
  - The `type` byte = sensor handle: accel 1, mag 2, gyro 4, light 5 (matches "sensor_type = 1/2/4/5" in the log).
- **Boot order seen in the log:** "Get Version" retries until the CM4 answers ("CM4 Version:20231020"). Then: opcode download per sensor type (tries each chip variant until one succeeds), calibration download, then enable/batch from the HAL via sysfs `enable` "handle 1" / `batch` (shub_core.c:1553-1610). Data arrives as DATA packets and goes into an IIO kfifo.

### Minimal mainline path (estimate)
One self-contained driver `gta8-shub.c`, in the style of the other gta8 shims (direct register access, no SIPC framework):
1. Mailbox: either extend mainline `drivers/mailbox/sprd-mailbox.c` with a ums512 entry, or poll the AON mailbox 0x320a0000 directly. The vendor uses version 3, i.e. r1p2 with the V2 layout (core size 0x1000). Mainline's ums9230 entry has supp_id 6, which matches `sprd,sensor = <6>`, but that is unverified. ~150 lines.
2. smsg OPEN on channel 4 to dst 6, sbuf header + 2 rings in the 0x88000000 pool (reserved-memory already no-map in our DT), DONE(SBUF_INIT). ~300 lines.
3. Shub framing + CRC (port shub_protocol.c, ~250 lines). Get version, opcode download for accelerometer_bmi320 (plus light), enable handle 1 with batch ~100 ms, parse DATA. Expose as an IIO accel device (`in_accel_{x,y,z}_raw`) so iio-sensor-proxy / sway scripts can rotate. ~400 lines.
4. The opcode blobs must come from the tablet's /vendor/sensorhub at runtime: copy them to the Alpine squashfs or the initramfs locally, never into git.

Total ~1000-1200 lines, 2-4 test iterations.

**Big risk (must check first):** the vendor 4.14 kernel itself, after a kexec jump, logged "Sensorhub sbuf not ready" (CLAUDE.md test notes). So the CM4 may not accept a second OPEN/SBUF_INIT handshake without a CM4 restart. A restart (aon 0x8c bit0 + firmware reload from the pm_sys partition) also touches the PMIC watchdog feeder, which is risky. Second risk: talking to PM_SYS from mainline could disturb power management / the PMIC watchdog. A positive side effect: the same SIPC code would let mainline send "watchdog rstoff" via sctl_pm (channel 6) itself.

Plan C (not recommended): drive the CM4 I3C controller from the AP. No register docs, it would fight the running CM4 firmware, and the bus address is unknown.

## 4. Recommendation
**First target: the hall sensor.** It is DT only and has zero risk: gpio-keys SW_LID on ap_gpio 84 active-low, `sensors/dt-snippet.dtsi`. It gives a "cover closed" switch (screen off / suspend later).

**The real goal (rotation + auto-brightness) = the CM4 sensor hub driver for BMI320 accel (+ STK/LTR light).** No mainline driver can help; it needs the SIPC-lite transport above. Do the read-only checks in 5.1 before writing it.

## 5. Concrete steps

### 5.1 Read-only checks on the normal UT kernel (no risk; do these when the tablet is available)
```
cat /sys/class/sprd_sensorhub/sensor_hub/sensor_info     # "1 <type> <chip>" lines: which light chip is real
cat /sys/class/sprd_sensorhub/sensor_hub/version
ls -l /vendor/sensorhub/ /mnt/vendor/sensorhub/ 2>/dev/null # opcode blob names/sizes (do NOT copy into scripts\mainline)
grep -i "sipc\|sbuf\|smsg" /proc/interrupts; cat /sys/kernel/debug/sipc/* 2>/dev/null | head -60   # smem/sbuf addresses actually used
cat /sys/kernel/debug/gpio | grep -i hall                   # GPIO 84 level with cover open/closed
```
The last line confirms the hall polarity. With a magnet or the book cover: expect `lo` when closed.

### 5.2 Hall test on mainline
1. Wire it in: in `ml-make-dts.sh` after the gpu snippet line, add
   `[ "$HALL" = 1 ] && tr -d '\r' < /path/to/gta8-mainline/mainline/sensors/dt-snippet.dtsi | grep -v '^#include' >> $OUT`
   (or append it unconditionally: it is harmless).
2. Config: nothing new (CONFIG_KEYBOARD_GPIO, CONFIG_GPIO_SPRD, CONFIG_INPUT_EVDEV already `-e` in ml-build.sh).
3. init.sh logging (busybox):
   ```
   for d in /sys/class/input/input*; do n=$(cat $d/name); case "$n" in *hall*) echo "hall: $d $n";; esac; done
   grep -A3 gta8-hall /proc/bus/input/devices
   cat /sys/kernel/debug/gpio 2>/dev/null | grep -i "Hall Sensor"    # needs debugfs mounted
   ```
   Live test over ml-shell: `hexdump -C /dev/input/eventN` while closing/opening the cover. Expect type 05 code 00 value 1/0.
4. Expected dmesg: `input: gta8-hall as /devices/platform/gpio-keys-hall/input/inputN`. If the level looks inverted, flip the flag to 0 (GPIO_ACTIVE_HIGH).

### 5.3 Sensor hub (after 5.1)
- Check the sipc debugfs dump for the real smem/sbuf header addresses the 4.14 kernel uses.
- Write `gta8-shub.c` with "version only" mode first (`gta8_shub.mode=version`): OPEN + SBUF_INIT + GET version.
- Print "CM4 Version:..." or a clear "no OPEN reply in 2 s". That test alone answers the kexec re-handshake question before any opcode/enable work.

## 6. gta8-shub (Dec 18 evening, compile-only, NOT run yet)
Files: `sensors/gta8-shub.c` (built-in platform driver, 976 lines), `sensors/shub-dt-snippet.dtsi` (node `samsung,gta8-shub`: inbox 0x320a0000, outbox 0x320a8000, smem pool 0 0xdc00/0x2000, SPI 82/83/84 listed but never requested), `sensors/ml-add-shub.sh` (copies the .c to drivers/misc, `obj-y`; NOT yet in ml-build.sh). Compile check: `make drivers/misc/gta8-shub.o` W=1 = 0 warnings (Dec 18 22:52).
To build a test: add `tr -d "\r" < $G/sensors/ml-add-shub.sh | bash` to ml-build.sh and the SHUB=1 dts line from the header of ml-add-shub.sh to ml-make-dts.sh.

Design: direct MMIO, polling (1-2 ms kthread) instead of IRQs -> no storm possible. Mail = `ch | type<<8 | flag<<16 | value<<32` to mailbox core 1; CM4 mails read from AP outbox block 0 and sensor outbox block 6 (pop = write TRI). Send waits (bounded, 2 ms) for the v3 "recv flag" (inbox FIFO_STS bit 24+core) - the vendor waits UNBOUNDED with irqs off, a plausible cause of the 4.14 same-kernel kexec trouble. Vendor shutdown: no sbuf close at all; shub reboot notifier only DISABLEs enabled sensors. gta8-shub does the same (CLOSE at reboot only with `gta8_shub.close_on_reboot=1`). Mainline `drivers/mailbox/sprd-mailbox.c` R1 matches the register layout, but would need a `{R1, supp_id 6}` compatible + the v3 recv-flag wait + a mbox client; not used.

Stages (bootarg `gta8_shub.stage=N`, starts `gta8_shub.start_ms=3000` after probe; keep `gta8.hold<=140`):
- **0 (default, read only)**: `gta8_shub.stage=0` (or nothing). Expect:
  - `stage 0 start: aon eb0 0x... (mailbox clock on)` (if OFF it stops there, touching nothing)
  - `mailbox inbox(AP) sts ... | outbox depth 64 version 0x...` + 7 `outboxN sts` lines (pending counts)
  - `old kernel's: sbuf header @AP 0xdc00 (CM4 0x2000bc00): ringnr 2`, two `ringN tx addr 0x2000bc44 size 0x180 ...` lines
  - `header MATCHES the vendor spipe_pm layout` = pool/offset confirmed. `does NOT match` = header elsewhere: look at the `pool words` line, try `gta8_shub.hdr_off=`.
- **1**: `gta8_shub.stage=1`. Drains stale mails, resets an inbox block toward core 1 if set, rewrites the header (`gta8_shub.reinit=0` to keep the old one), sends OPEN. Success:
  - `sent OPEN ch4 to core 1 (try 1)` -> `CM4 -> OPEN ch4 flag 0xbeee` -> `OPEN handshake done`
  - `CM4 -> CMD flag 0x0001` -> `sent DONE(SBUF_INIT, 0x2000bc00): sbuf READY`
  - `CM4 version 20231020 (try N)`; `[CM4] ...` lines = hub log packets.
  Failure signatures: `mail ... NOT sent: inbox sts ... (blocked|previous mail pending)` = mailbox path dead; `no OPEN reply in 2000 ms: sending CLOSE, then OPEN again` then nothing = CM4 ignores re-open after kexec (the big risk); `sending DONE(SBUF_INIT ...) unasked` = OPEN ok but no CMD, we try anyway; `get version: no answer` x15 + `FAIL: no version answer` = rings not used by the CM4 (wrong header address?); `mail boxN core X ... not ours` = traffic for other cores/channels (fine, logged 20x max).
- **2 (rough draft)**: `gta8_shub.stage=2`, needs `/lib/firmware/shub_fw_accelerometer_bmi320` (+ `_cali`, 30 B) in the initramfs (copy from the tablet locally, never into git). Downloads the opcode (type 1, subtype 6, expects RESPONSE status 0 = `init sensor success`), sends a cali packet with only the acc cali (vendor layout: 8 size bytes + data + u32 fusion_mode=2), batch (period `gta8_shub.period_ns=100000000`, unit unverified), enable handle 1, logs `gta8_shub.samples=20` samples as `accel #N ... x y z (milli, if float m/s^2) raw ...` (values assumed at payload offsets 8/12/16 as float32 - the first 3 packets are hex-dumped to check), then disables. `FAIL: no data` -> try `period_ns=100` (ms?) or 66667 (us?). No time sync is sent (vendor needs sprd_systimer); the hub may want it.

Next: run stage 0 (zero risk), then stage 1. If stage 1 gets the version, stage 2; then an IIO accel device (`in_accel_{x,y,z}_raw`) and the light sensor (handle 5, dual_light opcode blobs). If the CM4 refuses the re-open, compare with a normal-kernel boot (the vendor re-opens after every reboot without a close, so the warm-reset path works) and look for what the old kernel leaves behind at the jump (spipe/sbuf state, mailbox recv flags).
