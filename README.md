# Galaxy Tab A8 (SM-X200) on mainline Linux

![Alpine Linux with a sway touch desktop running on the Tab A8, mainline kernel](docs/alpine-on-mainline.jpg)

The Samsung Galaxy Tab A8 (Wi-Fi model, SM-X200, Unisoc T618 / UMS512) was only ever meant to run Android.
This project gets it running **mainline Linux 7.3.9 with its own drivers**, and on Dec 17, 2026 it booted
**Alpine Linux with a sway touch desktop**: on-screen keyboard, terminal, and a status bar fed by our own
battery and USB drivers. The same evening the desktop was rendering on the Mali GPU through panfrost and the
tablet was on home Wi-Fi with its own Wi-Fi driver. On Dec 18 our own display driver took over the screen and
touch started working in every rotation. On Dec 19 mainline ran for 30 minutes and restarted the tablet cleanly
back to stock with nobody touching it.

**Work in progress, roughly 80% of the way to a daily-usable tablet** (updated Dec 19, 2026).

The home network this was all built and tested on is written up in my [homelab repo](https://github.com/jjbrendes-cyber/homelab).

![The mainline kernel's boot log printed on the panel over the display driver's color-bar test pattern](docs/boot-console.jpg)

*Boot console on the panel: the kernel's log drawn over the display driver's color-bar test pattern. Our own drivers show up in it (`gta8-usb`, `marlin_init`, the Himax touch firmware load), all the way to `Run /init`.*

## Status

| Part | State |
|---|---|
| Getting into mainline (kexec "jump" from the Ubuntu Touch kernel) | works |
| USB (gadget mode: network + shell over the cable) | works |
| eMMC storage | works, kept **read-only on purpose** while testing; a guarded write test on one spare partition passes |
| Battery / fuel gauge | works (reads `current_avg`; `current_now` reports bogus values on this PMIC) |
| Charger (SGM41542) | status reads work; charging is done by the chip itself |
| Buttons (power, volume) | work |
| Display (MIPI DSI panel) | works: our DRM driver (DPU/DSI) drives the desktop |
| Touch (Himax HX83102E over SPI) | works in portrait and landscape |
| GPU (Mali-G52, panfrost + Mesa) | works: OpenGL ES 3.1, and sway renders the desktop on it |
| Wi-Fi (Unisoc Marlin3, port of Armbian's uwe5622 driver) | works: scans, joins a WPA network on 5 GHz, gets an address, internet. A `wifi` command in Alpine sets it up (password kept in RAM only) |
| Restart from mainline back to stock | works: proven 4 times, plus a 30-minute run that restarted cleanly on its own |
| USB host (hub + keyboard) | in progress: a hub and keyboard came up once (test 90); USB-C role switching is being added (`typec/`, `charger/`) |
| Bluetooth (same chip as Wi-Fi) | in progress: scan test and driver patch written (`bt/`), not yet passing on the tablet |
| Sound (AW88266 speaker amp over I2S) | in progress (`sound/`) |
| Sensors (accelerometer, light, via the sensor hub) | started (`sensors/`) |
| Alpine Linux + sway desktop | runs entirely from RAM, GPU-rendered, online over Wi-Fi |
| Booting mainline straight from power-on (no kexec) | not yet: planned in `autoboot/` |

## How it works

- **Starting point.** The tablet runs Ubuntu Touch (UBports, on Halium) with a rebuilt Samsung 4.14 kernel that
  has `CONFIG_KEXEC=y`. That kernel was flashed once; nothing else gets flashed during testing.
- **Jump tests.** Each mainline build is compiled in WSL, copied to the tablet over the USB cable (or Tailscale),
  and started with kexec. It's fast to iterate on, and if a test goes wrong the tablet just comes back to Ubuntu Touch.
- **Failsafe.** Mainline arms the SoC's watchdog early in boot, so a hung test resets the tablet back into
  Ubuntu Touch by itself. `rescue/` adds a timer on the Ubuntu Touch side that restarts the tablet if it stays
  unreachable for 15 minutes. Together they let tests run with nobody watching.
- **Shell over USB.** `mainline/ml-shell.py` talks to the shell that the mainline initramfs runs on the USB gadget.
- **Network fallbacks.** After a rough boot, Windows often gets no IPv4 address from the tablet's USB link and
  falls back to 169.254.x.x. `jump-test.sh` then reaches the tablet over IPv6 link-local instead, which needs no
  DHCP server. A 75 MB upload takes under a minute over the cable that way, and the script won't upload over
  Tailscale unless told to.
  `rescue/gta8-net-rescue.sh` pings the default gateway and checks Tailscale every minute.
- **Is the screen actually lit?** `mainline/lightmeter.sh` toggles the backlight and averages the battery
  fuel-gauge current: about +1 mA dark vs. about -270 mA at full backlight. A clean, repeatable step means the
  panel is really on, without anyone looking at it.
- **Storage stays safe.** Every block device is set read-only before anything mounts; Alpine runs from a
  squashfs image with all writes going to RAM.

## Layout

- `mainline/`: build and test scripts plus the drivers
  - `ml-build.sh`, `ml-make-dts.sh`, `jump-test.sh`, `jump-collect.sh`, `ml-shell.py`, `lightmeter.sh`
  - `ml-usb/`: MUSB glue for USB gadget mode (`gta8_musb.c`)
  - `display/`: panel init, sprd DRM port (DPU r4p0 / DSI) and porting notes (`PORT-DIFF.md`)
  - `touch/`: Himax HX83102E SPI driver + device tree snippet
  - `gpu/`: Mali-G52 power-on for panfrost + userspace test
  - `wifi/`: Marlin3 boot driver (`unisoc-wcn`), the uwe5622 port and the data channel, with plans and notes
  - `bt/`: Bluetooth bring-up and a scan test (work in progress)
  - `charger/`, `typec/`: SGM41542 charger, USB host mode and the USB-C role notes (work in progress)
  - `sound/`: AW88266 speaker amp and I2S (work in progress)
  - `sensors/`: sensor hub driver for the accelerometer and light sensor (work in progress)
  - `autoboot/`: plan for booting mainline straight from power-on
  - `distro/`: builds the Alpine image (sway, wvkbd on-screen keyboard, foot terminal)
  - `mlinit/`: the initramfs `init`
  - `fix-*.sh`: fixes for hardware state the vendor kernel leaves behind across kexec (clocks, power domains, PMIC watchdog, Wi-Fi reset)
  - `regdump/`, `rdump/`, `pmicdump/`, `wdtdump/`, `regpoke/`, `mlogdump/`: small debug modules
- `rescue/`: self-restart service for the Ubuntu Touch side

## What's not included

- **Samsung firmware, boot images and the Wi-Fi/BT firmware** (`wcnmodem`). They're Samsung's and Unisoc's, not ours
  to share. Pull them from your own tablet: the Wi-Fi firmware lives in the `wcnmodem` partition, the Wi-Fi
  board config is `/vendor/etc/wifi_board_config.ini`, and the touch firmware comes from the vendor partition too.
- **A device tree dump of the live device.** It contains the tablet's serial number. Make your own from
  `/sys/firmware/fdt` or `/sys/firmware/devicetree/base` on your tablet.
- **Personal setup.** Paths and addresses in the scripts are placeholders (`/path/to/gta8-mainline`,
  `/path/to/push`, `TABLET_TAILSCALE_IP`). `10.15.19.82` is the standard UBports USB address.

## Warnings

- Experimental. Unlocking the bootloader wipes the tablet.
- On this model, **never flash a blank vbmeta**: it bricks the device. Back up your partitions before flashing anything.
- The test systems allow passwordless root on the USB link (RAM-only, for testing). Not for daily use.

## License

GPL-2.0. This is Linux kernel code, partly ported from Samsung's GPL kernel source release for the SM-X200 and
from the Armbian `uwe5622` Wi-Fi driver.

## Credits

Built by Jake using Claude Code.

Thanks to the UBports, postmarketOS (now Nura) and Armbian communities, and to Samsung for publishing the kernel source.
