# Tab A8 sound on mainline - findings and plan (Dec 18 2026, offline research only)

Sources: live DT of the running 4.14 kernel = `scripts/mainline/display/live.dts` (refs `live.dts:N`);
vendor kernel `~/code/kernel-gta8` (WSL, refs relative to it); vendor config `~/code/kexec-build/KERNEL_OBJ/.config`;
UBports boot log `logs/test106/ut-dmesg-after-test106.txt` (refs `ut:N`). Mainline = `~/code/mainline` (7.3.9).
Nothing was run on the tablet, nothing downloaded, mainline tree untouched.

## 1. Audio hardware

| Block | What | Evidence |
|---|---|---|
| Speakers | **4x Awinic AW88266A smart amps, chip ID 0x2013**, I2C3 (`i2c@70600000`, AP I2C3, GIC SPI 14) addr **0x34 0x35 0x36 0x37**, one shared reset = ap_gpio 51 (pulse low then high, `aw882xx.c:1627-1630`). sound-channel 0/1/1/0, spin-data "l l r r" etc. (rotation-dependent L/R swap) | `live.dts:1424-1505`; UBports probes them as `3-0034..3-0037` (`ut:258-262`, `ut:450-464`); ACF requested = `aw882xx_pid_2013_acf.bin` (`ut:455`) -> PID 0x2013 (`sound/soc/codecs/aw882xx/aw882xx.c:1669-1676`, `aw_pid_2013_reg.h:4`) |
| Amp data input | I2S from the **VBC** (DAI id 0x22, `BE_NORMAL_AP01_SMTPA`, `multi-codecs = 4`, dai-format i2s) | `live.dts:7098-7120` |
| Headphones, earpiece, analog mics | **SC2730 PMIC audio codec** (`sprd,sc2730-audio-codec` at ADI 0x1000, internal HP PA `hp-use-inter-pa = 1`, fixed 48 kHz), digital side = `sprd,audio-codec-dig-agcp` @0x33750000 in the audio subsystem (AGCP) | `live.dts:2561-2574`, `:2210-2215`; probes on UBports `ut:16-31` (ana_chip_id 0x2730) |
| Headset detect + buttons | `sprd,headset`: interrupt "aud_int_all" = **PMIC EIC (sc2730-eic @0x280) line 6**, mic ADC = **sc27xx-adc channel 20** (headmic_in_little), 3 buttons by ADC window (KEY_MEDIA 0xe2, VOLUMEUP 0x73, VOLUMEDOWN 0x72), efuse calib cells | `live.dts:5850-5885`, EIC `:2392-2402`, ADC `:2499-2509`; works on UBports `ut:336-441`. No USB-C analog headset (`ut:344`) |
| Mics | routing names: HP Mic Jack, Mic Jack (MIC), Aux Mic (MIC2), DMIC/DMIC1 - all on the SC2730 / VBC side | `live.dts:5891` |
| Not populated | `akm,ak4376` "ak4377" HiFi DAC on I2C2 @0x10 (vendor tries to insmod akm4377.ko, file absent: `ut:4547`; `CONFIG_SND_SOC_AK4377_HIFI` not set). `sprd,ucp1301-spk` on I2C4 @0x58 is `status = "disabled"` (`live.dts:1614-1620`, `ut:565-568`) | |
| BT SCO | AP I2S0 `sprd,i2s` @0x70c00000 configured as PCM "i2s_bt_sco0" (+ card "all-i2s") | `live.dts:1766-1792`, `:7303-7330` |

## 2. Data path on UMS512 (sharkl5pro): DSP-mediated

- The audio subsystem (AGCP) holds VBC v4 (@0x33480000), MCDT (@0x33490000), its own DMA (@0x33580000), the codec
  digital part and the **AGDSP** (audio CP). `live.dts:2170-2230`.
- VBC v4 is **not** programmed by the AP. Every stream start sends `SND_VBC_DSP_FUNC_STARTUP` over SIPC/smsg to the
  DSP firmware: `scene_normal_startup -> dsp_startup -> agdsp_access_enable + vbc_dsp_func_startup -> aud_send_cmd(...)`
  (`sound/soc/sprd/dai/vbc/v4/vbc-dai.c:1826-1860`, `:1034-1058`; `vbc-phy-v4.c:1454-1468`). All mixer/mux/gain/IIS
  controls are also `aud_send_cmd(AMSG_CH_VBC_CTL, ...)` (`vbc-phy-v4.c:623-1340`). Even AP register access needs
  `agdsp_access_enable()`, which sets ap_access_ena and **mails the DSP to wake it** (`drivers/misc/sprd_audio/agdsp_access/agdsp_access.c:390-445`).
- The AP only feeds PCM into VBC FIFOs with the AGCP DMA (`sprd-pcm-audio` 20 channels, `live.dts:4344-4350`) via a
  DPCM card: 18 FE links (`sprd-fe-dai`) -> BE links per sink (CODEC / USB / A2DP / BTSCO / SMTPA) (`live.dts:5887-7300`).
- DSP firmware boot: `sprd,sharkl5pro-audcp-boot` exposes sysfs `agdsp` (write image into reserved
  `audiodsp-mem@89000000` via audio-mem-mgr) + `start` (clear shutdown/deep-sleep, boot-protect key 0x9620, boot vector,
  release resets) (`drivers/misc/sprd_audio/audiocpboot/sprd_audcp_boot.c:145-205`, `:293-330`, `:354-420`). The
  image is written by vendor userspace, and trusty verifies `chain_partition[l_agdsp]` (`ut:10278`).
- Vendor stack to port for the native path (4.14, lines): `sound/soc/sprd` VBC v4 dai/codec/phy/fe-dai 15k, sc2730
  codec+power+headset 9k, platform (2-stage dmaengine pcm, compress, routing) ~5k, card utils;
  `drivers/misc/sprd_audio/` (agdsp_access, audiosipc/smsg, audiomem, audcp boot, dvfs, mcdt, dsp dump) 11.5k;
  plus the Unisoc SIPC/smsg core and mailbox v3. Mainline 7.3.9 has none of VBC/AGDSP/SIPC/sc27xx-codec.
- What mainline does have: `sound/soc/sprd/sprd-pcm-dma.c` ("sprd,pcm-platform", sg DMA through sprd-dma),
  `sprd-mcdt.c` ("sprd,sc9860-mcdt"), `sprd-pcm-compress.c`. These are the sc9860 pieces; MCDT/pcm-dma could be reused
  but the VBC/DSP part is the blocker. `drivers/mailbox/sprd-mailbox.c` (sc9860/sc9863a/ums9230, not sharkl5pro v3),
  `drivers/dma/sprd-dma.c` ("sprd,sc9860-dma"; the vendor uses the same driver for sharkl5pro, `drivers/dma/sprd-dma.c:1351-1358`).
- Awinic in mainline: aw88261 (ID 0x2113), aw88395 (0x2049), aw88399, aw88081/83 (0x2116/0x2407), aw88166 (0x2066).
  **No driver for 0x2013.** Register map of 0x2013 (`aw_pid_2013_reg.h:8-67`: 0x04 SYSCTRL, 0x05 SYSCTRL2, 0x06/07
  I2SCTRL, 0x0C DACCFG..., 0x53-55 PLL, 0x60-65 boost) is the same family layout as aw88261/aw88395, and the ACF
  container is the format `aw88395_dev_load_acf_check` parses -> an aw88261-derived variant is realistic.

### A DSP-free option for the speakers (needs one on-device check)
The I2S pads are muxed by pinctrl "global" fields: `IIS_INF0..4_SYS_SEL` = reg 3 of the AON pinctrl
(`drivers/pinctrl/sprd/pinctrl-sprd-sharkl5Pro.c:45-52`, addr = 0x32450000 + 4*3 = **0x3245000C**; INF0 bits 3:0,
INF1 9:6, INF2 14:11, INF3 18:15, INF4 22:19) and `VBC_IIS_INF_SYS_SEL` = 0x32450030 bit 20 (`:99`). Field values used
by the vendor DT (`live.dts:3595-3655`): 0x0b..0x0e = vbc_iis0..3, 0x0f = vbc_iism0, **0x00 = ap_iis0**.
The DT offers ap_iis0 only for INF3 (BT SCO), the amp pad probably is INF0 (only vbc_iis3/iism0 states exist for it).
If INF0 accepts 0x00 as well, the **AP's own I2S0 controller (AP DMA, no DSP, no firmware)** can clock the four amps.
Unverified - see step 0 below. Headphones/mics cannot use this: the SC2730 codec is fed only through VBC/AGCP.
**Step 0 result (Dec 18 night, UT, A440 playing on the speakers):** 0x3245000C = 0x004393c0 -> INF0 = 0x0, **INF1 = 0xf
(vbc_iism0)**, INF2 = 0x2, INF3 = 0x7, INF4 = 0x8; 0x32450030 = 0x00104b00 (bit 20 = 1). Same when idle. The vendor
HAL selects `soc iis1 -> vbc_iism0_1` every time speaker playback starts (`logs/last_kmsg-kexec-test1.txt:9055-9056`,
`vbc-codec.c:2936-2985` sys_iis_sel_put; no other sys_iis_sel ever appears in that log) and enables the VBC I2S master
at 16 bit (`:9081-9093`). => **the amp pad is INF1, not INF0.** Route AP I2S0 there = write INF1 (bits 9:6) = 0x0
(ap_iis0 encoding from `live.dts:3655`, defined there only for INF3 - same encoding on INF1 is an assumption).
0x32450030 bit 20 (VBC_IIS_INF_SYS_SEL) only steers VBC iis2 to pad vs AON USB (`vbc-codec.c:3356-3376`), the HAL
never touched it in that log -> leave it alone.

## 3. Routes ranked by effort

1. **USB audio dongle (quick win, ~1 build)**. USB host + hub already work. Kernel: SOUND, SND, SND_USB, SND_USB_AUDIO.
   Needs a dongle **with a DAC** (USB-C->3.5 mm with chip, or any USB headset / USB sound card behind the hub);
   passive analog USB-C adapters will not work (no Type-C analog audio accessory support, `ut:344`).
   Risks: musb is PIO-only here; isochronous full-speed through the hub's TT is untested (HID worked = interrupt splits only).
2. **Bluetooth A2DP (low-medium)**. Kernel side is already in BT=1 builds; L2CAP/A2DP needs no extra symbol. Blocker:
   needs a BlueZ-usable hci0 = the VHCI bridge (`bt/NOTES.md`, not yet run on the tablet). Userspace: bluez + bluez-alsa
   (or pipewire + wireplumber + pipewire-spa-bluez). ACL rate for SBC (~350 kbit/s) is fine over tty-sdio. HFP/SCO not
   targeted (SCO normally goes through the VBC PCM to the WCN, not over HCI).
3. **Speakers via AP I2S0 -> 4x AW88266A, DSP-free (medium-high, ~1-2 weeks)**. New: i2c3 DT node, AP DMA node,
   small sprd AP-I2S DAI driver (vendor `sound/soc/sprd/dai/i2s/i2s.c` 1517 lines -> ~400), aw88261-derived 0x2013
   codec (or minimal register-poke codec), simple-audio-card with 4 codecs, one pin-mux poke. Depends on step 0.
   Volume/protection tuning without the ACF profile and calibration will be conservative.
4. **Full native vendor stack (VBC v4 + AGDSP + SC2730 codec + headset) (very high, months)**. Only route for
   headphones, earpiece and mics. Needs AGDSP firmware from `l_agdsp`, SIPC/smsg + audio-mem + audcp-boot ports, a
   sharkl5pro mailbox variant, and may hit trusty verification of the DSP image. Headset *detection* alone is cheaper
   (EIC + ADC are mainline), but the HDT block must be enabled in the SC2730 codec registers first.

## 4. Firmware / proprietary data (do not copy; locations)
- AGDSP firmware: partition **`l_agdsp`** (bootloader log: `_check_image_pbs : (l_agdsp)is RBS bin`,
  `logs/test106/last_kmsg-kexec-test106.txt:6655`; trusty verify `ut:10278`). Loaded by vendor userspace into
  `audiodsp-mem@89000000` (6 MiB, `live.dts:7563-7565`).
- AW88266A profile: `aw882xx_pid_2013_acf.bin` (+ `aw882xx_pid_2013_monitor.bin`), requested via request_firmware;
  expected in the vendor partition's firmware dir (`/vendor/firmware/`, not verified; UBports' search path misses it,
  `ut:455`). Per-device calibration: `/mnt/vendor/persist/factory/audio/aw_cali.bin` (absent under UBports, default Re
  used, `ut:452`).
- DSP/VBC tuning (audio_param) lives in vendor userspace; only needed for route 4.

## 5. Kernel config symbols
`ml-build.sh` currently passes `-d SOUND` (line 66) - drop it for any sound build.
- USB audio: `-e SOUND -e SND -e SND_USB -e SND_USB_AUDIO` (selects SND_PCM, SND_TIMER, SND_HWDEP, SND_RAWMIDI;
  needs USBHOST=1: USB, USB_MUSB_DUAL_ROLE). Recommended `-d SND_SOC -d SND_DRIVERS` to keep the build small. With
  MODULES=n any `=m` sound default becomes built-in, so be explicit.
- Bluetooth audio (A2DP): already present with BT=1: `RFKILL BT BT_BREDR BT_LE BT_HCIVHCI CRYPTO_USER_API_HASH
  CRYPTO_USER_API_SKCIPHER` (BT selects CRYPTO_ECDH/AES/CMAC). Optional `-e BT_RFCOMM` (HFP/HSP and some
  pipewire profiles; ml-build disables it today), `-e INPUT_UINPUT` (AVRCP keys). No kernel sound card needed for
  bluez-alsa / pipewire output. Userspace (Alpine): `bluez bluez-alsa bluez-alsa-utils alsa-utils` (or pipewire set).
- Native route 3 (later): `SND_SOC SND_SOC_SPRD` (sprd-pcm-dma), `SPRD_DMA`, `I2C_SPRD`, `SND_SIMPLE_CARD`, new
  `SND_SOC_GTA8_AP_I2S` + `SND_SOC_AW88266` (to write).

## 6. First tests

### Quick win (USB audio)
Build USBHOST=1 CHG=1 + the symbols above; boot with `gta8_musb.mode=host` + OTG VBUS as for keyboard/mouse.
Expected: `usb 1-1.N: new full-speed USB device ...`, `usbcore: registered new interface driver snd-usb-audio`,
`cat /proc/asound/cards` -> ` 0 [A ]: USB-Audio - <dongle name>`. In Alpine: `speaker-test -D plughw:0,0 -c 2 -t sine -f 440 -l 1`
or `aplay -D plughw:0,0 /usr/share/sounds/alsa/Front_Center.wav`. Failure modes: `cannot submit urb` / `-EXDEV` /
underruns = musb ISO-through-TT problem -> try the dongle directly on the port without the hub (then no keyboard).

### Native route 3, step list
0. **On UBports (read-only)** while playing to the speakers: regdump 0x3245000C (INF0..4 SYS_SEL), 0x32450030, and
   AP I2S0 0x70c00000..0x70c00040. Expect INF0 field 0x0e/0x0f (VBC) on the amp pad. If the amp pad is INF3 (shared with
   BT SCO), adjust. Also `i2cget -y 3 0x34 0x00 w` = 0x1320 (byte-swapped 0x2013) confirms the bus number.
1. **Amp probe only (mainline)**: add `i2c3: i2c@600000` under `/soc/apb@70000000` copying the i2c4 node pattern
   (`ums512-gta8-test.dts` ~line 521): reg 0x600000, GIC_SPI 14, clocks CLK_I2C3_EB / CLK_AP_I2C3 / ext_26m, 400 kHz.
   Debug init: pulse ap_gpio 51 low->high, read reg 0x00 at 0x34..0x37. Expected log: `gta8-snd: amp 3-0034 id 0x2013`
   x4. Zero risk to the speakers (amps stay powered down: SYSCTRL PWDN default).
2. **AP DMA + AP I2S0**: DT `dma-controller@20000000` ("sprd,sc9860-dma", GIC SPI 24, 28 channels,
   clocks `<&apahb_gate CLK_DMA_PUB_EB>`), I2S0 @0x70c00000 with `<&ap_dma 5>`/`<&ap_dma 6>` ("iis0_tx/rx",
   `live.dts:7308-7310`), clock CLK_IIS0_EB + CLK_AP_IIS0. Driver: I2S master, 48 kHz, 16-bit stereo; set INF1
   SYS_SEL = 0x00 (INF1, see step 0 result) by register poke. Check with a scope-free test: I2S FIFO drains (no DMA timeout) and amp SYSST
   shows PLL lock (I2S clock present) once BCLK runs.
3. **Codec**: aw88261 fork for 0x2013 (or minimal: SYSCTRL clear PWDN, wait SYSST PLL lock, set I2S slave/48k/16-bit,
   clear AMPPD + HMUTE, low volume). Per-amp channel from sound-channel.
4. **Card**: simple-audio-card, one link, cpu = AP I2S0, codecs = 4 amps. Test:
   `speaker-test -D hw:0,0 -c 2 -r 48000 -F S16_LE -t sine -f 440 -l 1` at low volume. Expected log:
   `asoc-simple-card sound: aw88266-aif <-> 70c00000.i2s mapping ok`, amp SYSST lock bits set during playback.

## Risks
- Route 3 hinges on INF0 accepting ap_iis0 (not proven); if not, speakers need route 4.
- Driving the amps without the ACF profile / calibration: keep volume low, no boost tuning; speaker protection is off.
- AGDSP may already be running after kexec from UBports (if its userspace loaded it) and could still own VBC/IIS
  pins; a mainline DSP-free path should not touch VBC registers.
- musb PIO + ISO + hub TT for USB audio; VHCI bridge maturity for A2DP.

## 7. Route 3 drafts (Dec 18 night, compile-only, nothing run on the tablet)

Files (all in `scripts/mainline/`):
- `sound/gta8-aw88266.c` - codec for the AW88266A (0x2013), compatible `samsung,gta8-aw88266`. No ACF/firmware.
  Vendor minimal sequence with file:line refs: soft reset + powered-down at probe; on unmute a delayed work does
  I2SCTRL1 (CHSEL from `sound-channel`, 16 bit, 32fs, 48 kHz, TXEN off) + SYSCTRL I2SEN, PWDN=0, PLL check (CLKS+PLLS),
  AMPPD=0, SYSST check, HMUTE=0, fade-in to the target; retried 5x. Stop/remove/shutdown: fade-out, HMUTE, AMPPD, PWDN.
  Speaker safety: volume = attenuation, default **30 dB down, hard floor 12 dB**; analog gain + boost left at chip
  reset defaults (no forced boost); 500 ms SYSST poll powers an amp down on OC/OT/UVLO/boost-OC/no-clock.
  Skipped (documented in the file): Awinic DSP speaker protection, Re calibration, vbat/temp monitor table, HAGC, profile tuning.
- `sound/gta8-ap-i2s.c` - AP I2S0 CPU DAI + PCM, compatible `samsung,gta8-ap-i2s`. Master, 48 kHz S16_LE stereo
  (CLKD 49 from twpll 153.6 MHz), one sprd-dma channel with link-list sg (mainline sprd-pcm-dma.c splits per channel
  for the VBC, unusable for interleaved I2S). Pad mux: logs 0x3245000C / 0x32450030 at probe; writes only if
  `pad_sel>=0` (default -1), field `pad_inf` (default 1 = amp pad), restores the old value on remove/shutdown.
- `sound/sound-dt-snippet.dtsi` - AP DMA node (`sprd,sc9860-dma` @0x20000000, SPI 24, 28 ch, CLK_DMA_PUB_EB),
  I2S0 @0x70c00000 (`dmas = <&ap_dma 4>` - live.dts says 5 but the vendor overrides slave_id to DMA_REQ_IIS0_TX = 4),
  the four amps under &i2c3, and an **audio-graph-card2** semi-multi card (simple-audio-card can't do 1 CPU : 4 codecs).
  dtc-checked against the current ums512-gta8-test.dts: no warnings from the new nodes.
- `ml-add-sound.sh` - copies both drivers into the tree (+ Makefile lines), NOT in ml-build.sh. Config for a
  sound build: `-e SND_SOC -e SND_SOC_SPRD -e SPRD_DMA -e DMADEVICES -e SND_AUDIO_GRAPH_CARD2` (instead of `-d SND_SOC`).

Compile check: both objects build with W=1, 0 warnings, in a scratch clean copy of the tree (git archive HEAD +
copy of .config with SND_SOC/SND_SOC_SPRD/SPRD_DMA/SND_SIMPLE_CARD) - ~/code/mainline was not modified.

Params / bootargs:
- `gta8_aw88266.atten_db=30` (12..90, applied at next start), `.allow_start=0` (never power the amps),
  `.stage_a=1` (probe-time PWDN-only test), `.swap_lr=1`, `.start_delay_ms=30`, `.monitor_ms=500`.
- `gta8_ap_i2s.pad_sel=0` (writes ap_iis0 into INF1), `.pad_inf=1`, `.bus_mode=-1|0|1`, `.lrck_inv=1`.

Test plan (each stage only if the previous passed; hold <= 140 s, read results live with ml-shell.py):
- **A - amp core without clocks** (SND=1 + drivers, no pad write, no playback): `gta8_aw88266.stage_a=1`.
  Expect 4x `gta8-aw88266 3-003N: AW88266A id 0x2013, sound-channel C, atten 30 dB (floor 12)`, a `probe:` reg line
  (SYSCTRL 0xd303-ish = PWDN/AMPPD/HMUTE set) and `stage A: SYSST xxxx ... (PLLS 0 CLKS 0 NOCLKS 1 ...) - powered down again`.
  Output stage never enabled (AMPPD=1 throughout). Also `gta8-ap-i2s 70c00000.i2s: pinmux 0x3245000c = ...`
  (compare with UT 0x004393c0) and `AP I2S0 at 0x70c00000`; card: `ls /proc/asound/cards` -> gta8-speakers.
- **B - I2S0 + DMA, amps OFF**: `gta8_aw88266.allow_start=0`, still no pad write; `aplay -D hw:0,0 -f S16_LE -r 48000
  -c 2 -d 3 /dev/zero`. Expect `startup: CTRL0 ...`, `hw_params 48000 Hz: bclk 1536000 Hz, CLKD 49`, `pcm: N periods x ...`,
  4x `allow_start=0: amp kept powered down`, aplay exits after 3 s without "write error: Input/output error" (= DMA
  period interrupts arrive). If it times out: try `<&ap_dma 5>`, check `cat /proc/interrupts | grep dma`.
  Then repeat with `gta8_ap_i2s.pad_sel=0` + `gta8_aw88266.stage_a=1` is NOT enough (stage A runs at probe, before
  playback) - instead play zeros with `allow_start=1 atten_db=90`: the PLL check result shows whether BCLK reaches
  the amps (`amp up: SYSST ...` = clocks arrive; `no I2S clock / PLL lock` = pad mux wrong).
- **C - low sine**: `pad_sel=0`, `atten_db=40` first, `speaker-test -D hw:0,0 -c 2 -r 48000 -F S16_LE -t sine -f 440 -l 1`;
  expect 4x `amp up: SYSST 03xx, -40.0 dB`, no `FAULT` lines; Jake listens. Then 30 dB. Never below 12 dB (driver floor).

Must be confirmed before stage C: INF1 = 0x0 really routes AP I2S0 to the amp pads (stage B second half);
DMA request id 4 vs 5; L/R order inside the 32-bit FIFO word (swap_lr / lrck_inv); whether the chip-default boost
mode (BSTCTRL2 reset 0x6B3B, BST_MODE 3) is safe without the profile - stage A/B log BSTCTRL2 for the record.
