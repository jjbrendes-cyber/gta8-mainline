# Galaxy Tab A8 (SM-X200) on mainline Linux

![Debian 13 with the Chicago95 desktop and Claude Code, running on the Tab A8](docs/debian-chicago95-claude.png)

The Samsung Galaxy Tab A8 (Wi-Fi model, SM-X200, Unisoc T618 / UMS512) was only ever meant to run Android.
This project gets it running **mainline Linux 7.3.9 with its own drivers**. It now **starts by itself from
power-on** and opens a **Debian 13 desktop** (Xfce with the Windows 95 style Chicago95 theme), with touch, Wi-Fi,
GPU graphics, Firefox and Claude Code.

**Work in progress and experimental** (updated Dec 23, 2026).

| Date | Milestone |
|---|---|
| Dec 17 | First Alpine + sway desktop on mainline, started with kexec from Ubuntu Touch; GPU and Wi-Fi the same evening |
| Dec 18-19 | Own display driver, touch in every rotation, clean restarts |
| Dec 22 | Mainline flashed to the boot partition: power-on straight into it. Files are saved. USB hub, keyboard and mouse work. One run of almost 9 hours, mostly idle, with no errors |
| Dec 23 | Debian 13 desktop that starts by itself, with Claude Code on it |

The home network this was all built and tested on is written up in my [homelab repo](https://github.com/jjbrendes-cyber/homelab).

![Alpine Linux with a sway touch desktop running on the Tab A8, mainline kernel](docs/alpine-on-mainline.jpg)

*The first desktop, Dec 17: Alpine Linux with sway.*

![The mainline kernel's boot log printed on the panel over the display driver's color-bar test pattern](docs/boot-console.jpg)

*Boot console on the panel: the kernel's log drawn over the display driver's color-bar test pattern. Our own drivers show up in it (`gta8-usb`, `marlin_init`, the Himax touch firmware load), all the way to `Run /init`.*

## Status

| Part | State |
|---|---|
| Booting mainline straight from power-on | works: flashed to `boot`, no kexec needed |
| Restart and power off | work |
| Saving files | works: one 8 GB file on the data partition; everything else on the eMMC stays read-only |
| Debian 13 + Xfce + Chicago95 | works: a chroot on top of the small Alpine base, starts by itself |
| Display, touch (Himax HX83102E) | work; the screen turns off after 5 minutes and a tap wakes it |
| GPU (Mali-G52, panfrost) | works at 384 / 512 / 768 MHz |
| Wi-Fi (Unisoc Marlin3, port of Armbian's uwe5622 driver) | works, reconnects by itself after a start |
| USB network + shell over the cable | works, but heavy two-way traffic can stall the controller. A script reconnects it. The real fix (sending by DMA) is in `ml-usb/`, **built but not run on the tablet yet** |
| USB hub, keyboard, mouse | work; switching between computer and hub is automatic |
| Battery, charging | work; `current_now` can overflow around zero |
| Temperature sensors and limits | work (12 sensors) |
| Bluetooth audio | headphones worked in a test on Dec 19; not tried again on the Debian desktop |
| Speaker sound | in progress: included in the newest build, not run on the tablet yet |
| CPU speed control | in progress: the six small cores passed a 4-minute full load, the two big cores do not work yet. Off by default |
| Charging through a USB-C hub (USB-PD) | in progress (`typec-pd/`), not working yet |
| Sleep, auto-rotate, headphone jack, microphones | not yet |
| Cameras | not started |

## How it works

- **Layers.** The kernel holds the drivers. A small Alpine system starts first and looks after Wi-Fi, touch, the
  screen, power and the safety timer. Debian runs in a chroot on top of it and is what you actually use.
- **Boot image.** Samsung's bootloader insists on its own device tree table and loads the kernel at an address
  mainline can't use. `make-flash-boot2.py` and `lk-stub.S` keep the stock table, move the kernel to a 2 MiB
  boundary and hand it our device tree.
- **Safety timer.** The bootloader leaves the PMIC watchdog running, and nothing else feeds it. `ml-add-pmwdt.sh`
  does, so the tablet stays up, and still resets by itself if the kernel hangs.
- **Where it started.** Ubuntu Touch (UBports, on Halium) with a rebuilt Samsung 4.14 kernel that has
  `CONFIG_KEXEC=y`. Every driver was first tested from there without flashing. The next points describe that setup.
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
- **Storage stays safe.** Every block device is set read-only before anything mounts. The exception is one file on
  the data partition that holds everything you save.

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
  - `typec-pd/`: USB-C power delivery driver (work in progress)
  - `cpufreq/`, `thermal/`: CPU speed control (work in progress) and temperature sensors
  - `make-flash-boot2.py`, `lk-stub.S`: build the flashable boot image
  - `autoboot/`: an earlier plan for starting mainline through kexec, no longer needed
  - `distro/`: builds the Alpine image (sway, wvkbd on-screen keyboard, foot terminal)
    - `distro/debian/`: builds the Debian 13 + Xfce + Chicago95 desktop and adds Claude Code
    - `distro/persist/`: the file that keeps your changes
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
- The system allows passwordless root over the USB link and passwordless `sudo`. It is a test setup, not a secure one.
- Raising the big cores' speed has frozen the tablet.

## Similar projects

- [librehat/gta8-sm-x200-linux](https://github.com/librehat/gta8-sm-x200-linux): Nura (formerly postmarketOS) with
  Plasma Mobile on the same tablet. Its status list is further along on sound, sensors, fast charging, camera and sleep.
- [encipherdev/linux-7.1-ums512](https://github.com/encipherdev/linux-7.1-ums512): Linux 7.1 on the same tablet.

## License

GPL-2.0. This is Linux kernel code, partly ported from Samsung's GPL kernel source release for the SM-X200 and
from the Armbian `uwe5622` Wi-Fi driver.

## Credits

Built by Jake using Claude Code.

The desktop look is [Chicago95](https://github.com/grassmunk/Chicago95).

Thanks to the UBports, postmarketOS (now Nura) and Armbian communities, and to Samsung for publishing the kernel source.
