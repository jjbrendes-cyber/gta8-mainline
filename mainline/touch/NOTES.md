# Tab A8 touch: Himax HX83102E on SPI - findings (Dec 17 2026)

Vendor source: `~/code/kernel-gta8/drivers/input/touchscreen/Tab_A8/hxchipset/` (WSL gta8-build).
File refs below are relative to that folder unless a path is given.
Vendor config (`~/code/kexec-build/KERNEL_OBJ/.config`): HIMAX_COMMON=y, INCELL=y, IC_HX83102=y,
DEBUG=y, INSPECT=y, EMBEDDED_FIRMWARE **not** set (firmware comes from `.i` arrays instead, see 2).

## 1. SPI wire protocol
- SPI mode 3, 8 bits/word, 9.6 MHz, CS0, full duplex required (`himax_platform.c:1281-1315`). DT says 10 MHz.
- Bus write: one transfer `F2 <cmd> <data...>` (`himax_platform.c:444-458`).
- Bus read: one full-duplex transfer `F3 <cmd> 00` + N dummy bytes; data = rx bytes from offset 3
  (`himax_platform.c:356-402`, `:427-441`). Max read 1024 B, max write 128 KiB (`himax_common.h:223-224`).
- Bus commands (`himax_ic_core.h:210-221`): 0x00 AHB address (4 bytes LE; for a write the data follows
  in the same transfer), 0x0C access direction (write 0x00 = read), 0x08 AHB read data,
  0x13 = 0x31 continuous, 0x0D = 0x10|autoinc (burst config), 0x31/0x32 password (0x27/0x95 = safe mode),
  0x30 = event stack.
- Register read (`himax_ic_incell_core.c:80-137`, `himax_ic_HX83102.c:93-141`):
  burst(0x13=0x31, 0x0D=0x10|len>4) ; write 0x00 addr[4] ; write 0x0C 0x00 ; read 0x08 len.
- Register write (`himax_ic_incell_core.c:139-232`): burst ; write 0x00 `addr[4] data[n]`.
- Event read on HX83102E: just `F3 30 00` + 80 bytes. The generic core toggles 0x11 around it,
  the 102E override does not (`himax_ic_HX83102.c:1337-1360`, wired at `:1481-1492`).
- IC ID: reg 0x900000D0 bytes[3..1] = 83 10 2E (`himax_ic_HX83102.c:1495-1550`).

## 2. Zero flash: YES
- `himax_common.h:81` `#define HX_ZERO_FLASH` (+ HX_RESUME_SET_FW :127, HX_RESUME_BY_DDI :135,
  FW_GET_FROM_I_FILE :137, HX_RST_PIN_FUNC :60). Zero flash also forces HX_SPI_OPERATION (:404-406).
- Firmware: `request_firmware("hx83102e_<panel>_firmware.bin")`, fallback to arrays built in from
  `firmware/*.i` (`himax_ic_incell_core.c:3533-3620`, names `himax_platform.c:1218-1270`,
  arrays `firmware/himax_firmware.h`). Our panel is `lcd_hx83102e_xy_hsd_mipi_hdp` ->
  `hx83102e_xy_hsd_firmware.bin` = `firmware/A8_HQ_SEC_LV_XingYuan_CID4211_D00_C13_20220908.i`
  (131072 bytes).
- It is uploaded at boot (boot-upgrade work) and on EVERY resume (`himax_common.c:3847-3900`,
  `fp_0f_op_file_dirly` at :3892).
- Upload sequence (fw > 64K -> partition table; `himax_ic_incell_core.c:3443-3460` + `:3046-3440`):
  1. reg 0x90000018 = 0x55 (system reset)
  2. sense_off (`himax_ic_HX83102.c:814-920`): 0x9000005C = 0xA5 ; bus 0x31=0x27, 0x32=0x95 ;
     until reg 0x900000A8 byte0 == 0x0C (else pulse TP reset 10 ms low / 20 ms high, retry) ;
     then 0x80020020 = 0.
  3. Partition table at fw offset 0x10000: count = byte 12; 16-byte entries
     {sram_addr LE32, size LE32, file_offset LE32, ...}. Entry 0 = code: write to SRAM,
     HW CRC must read 0. Entries 1..n = config: packed into one buffer starting at the lowest
     (4-aligned) sram addr, size rounded to 16, <= 32K; HW CRC must equal SW CRC
     (`:662-690`: CRC32C poly 0x82F63B78, init 0xFFFFFFFF, no final xor, LE words).
     HW CRC (`:692-755`): 0x80050020 = addr ; 0x80050028 = 0x0099<<16 | words ;
     poll 0x80050000 bit0 = 0 ; result 0x80050018.
  4. power_on_init (`:510-557`): 0x10007F00 = 0 (reload enable), 0x100072EC = 0 (raw out sel, 102E value
     from `himax_ic_HX83102.h:44`), 0x10007F04 = 0 (sorting), 0x10007294 = 1 (N frame),
     0x100072C0 = 0, 0x10007F28 = 0xA55AA55A (Samsung palm), then sense_on(0).
  5. sense_on(0) for 102E (`himax_ic_HX83102.c:771-812`): interface_on ; 0x9000005C = 0 ;
     TP pin reset (low 3 ms, high 2 ms; `himax_common.h:186-199`, `himax_ic_incell_core.c:2324-2331`) ;
     reload_to_active = write 0x90000048 = 0xEC until it reads back xx01EC (`himax_ic_HX83102.c:736-761`).
  6. Wait until 0x100072C0 == 0x000072C0 ("FW reload done").
  The TP reset pin restarts the MCU from SRAM; SRAM content survives it.
- Driver implements this behind `fw_upload=1` (not tested on hardware).

### Does the LCD reset (ap_gpio 50) also reset the touch core? Almost certainly yes.
- `drivers/gpu/drm/sprd/sprd_panel.c:281-296` (vendor kernel): inside the panel's LCD reset GPIO
  sequence, at step i == 2, it calls `himax_resume_by_ddi()` ("Tab A8 code for AX6300DEV-1778"),
  which queues the resume work that re-uploads the whole firmware (`himax_common.c:3314-3323`,
  `:3078-3085`, `:3892`). `HX_RESUME_BY_DDI` sets DELAY_TIME 0 (`himax_common.h:174-180`).
  Uploading firmware in lock-step with the panel reset only makes sense if LCD reset/power wipes
  the touch MCU. The chip-detect error text also lists "LCM_RST,TP_RST" (`himax_ic_HX83102.c:1595-1600`).
- Consequence for mainline: if gta8-disp.c power-cycles the panel or pulses gpio 50, the firmware the
  old kernel loaded is gone -> use `fw_upload=1` (and probe touch AFTER the display bring-up), or make
  gta8-disp skip the panel reset on kexec boots so the running touch firmware survives.
  Also unknown: whether the old 4.14 kernel blanks the panel during the kexec shutdown (that would kill it too).

## 3. Running-IC init, event format, irq
- If the firmware is already running, nothing is strictly required: read the event stack on each IRQ.
  Driver default: interface_on (burst config; harmless), log IC ID + central state (0x900000A8 byte0
  0x05 = fw active, `himax_ic_core.h:492-495`), optional `kick_active=1` = reload_to_active.
- IRQ: falling edge (`int-is-edge = 1`, `himax_platform.c:912-918`). Reading the event stack is the
  ack; no other register write. Driver drains one event after requesting the edge IRQ.
- Event = 80 bytes (`himax_common.c:1416-1486`: (10 + 2 + 2) * 4 = 56, + SEC_FINGER_INFO_SZ 24,
  `himax_common.h:205-207`). Layout (`himax_common.c:2214-2330`, `:2420-2440`, `:2144-2170`):
  - 0..39: 10 x {X hi, X lo, Y hi, Y lo}, big endian; 0xFFFF / out of range = no finger. Slot = index.
  - 40..51: per-point area/width (10 used).
  - 52: low nibble = finger count (0xFF = none), high nibble = raw-out select (0xF or 0 for normal).
  - 53: state info (bit3 = palm), 54: state 2, 55: checksum byte.
  - Checksum: sum of bytes 0..55 mod 256 == 0 (`himax_common.c:1766-1850`); all-zero = invalid.
  - 56..75: per point {touch major, touch minor} (Samsung palm func); 76..79 pad.
  - All bytes 0xEB/0xEC/0xED = exception event (IC reset/ESD; vendor then resets + re-uploads,
    `himax_common.c:1975-2104`).
- Coordinates already in display space: x 0..1199, y 0..1919 (DT display-coords, no swap/flip in vendor).

## 4. Mainline side
- `gta8-himax-spi.c`: spi_driver, compatible "samsung,gta8-himax", threaded IRQ, input_mt (10 slots,
  DIRECT|DROP_UNUSED), touchscreen_parse_properties. Reset gpio requested GPIOD_ASIS and only driven
  with `fw_upload=1`. Module params: fw_upload, fw_name (default `himax/hx83102e_xy_hsd_firmware.bin`),
  kick_active, dump_events (hex-dumps the first 3 raw events by default).
- Compile check Dec 17: built `drivers/input/touchscreen/gta8-himax-spi.o` in ~/code/mainline (7.3.9, W=1),
  no errors or warnings; copy + Makefile line removed afterwards.
- `dt-snippet.dtsi`: spi2 node (clocks apapb_gate CLK_SPI2_EB, ap_clk CLK_AP_SPI2, pll2 CLK_TWPLL_192M,
  same as live) + AP EIC async node (`sprd,sc9860-eic-async`, aon +0x200a0, GIC SPI 72). Not yet run
  through dtc with the test DT.
- Kconfig to add for the test build: CONFIG_SPI_SPRD=y, CONFIG_GPIO_EIC_SPRD=y (both currently off).
- Firmware file for fw_upload (from the vendor .i, Python):
  `python3 -c "import re,sys;open(sys.argv[2],'wb').write(bytes(int(x,16) for x in re.findall(r'0x([0-9A-Fa-f]{2})',open(sys.argv[1]).read())))" A8_HQ_SEC_LV_XingYuan_CID4211_D00_C13_20220908.i hx83102e_xy_hsd_firmware.bin`
  -> must be 131072 bytes. Easiest delivery for a built-in driver: CONFIG_EXTRA_FIRMWARE="himax/hx83102e_xy_hsd_firmware.bin"
  with CONFIG_EXTRA_FIRMWARE_DIR, or /lib/firmware/himax/ inside the initramfs.

## First test plan
1. Jump with fw_upload=0. Look for "IC id 83102e", central state 05, and `hexdump /dev/input/eventN` while touching.
2. If state != 05 or events are all 0/EB/EC/ED: the firmware is gone (panel reset) -> retry with
   bootarg `gta8_himax_spi.fw_upload=1` (same name built-in or as module) and the firmware file.
