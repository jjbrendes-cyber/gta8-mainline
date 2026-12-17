# First real distro on mainline: Alpine Linux (aarch64) from a squashfs on userdata

Boot chain: mainline 7.3.9 + built-in busybox initramfs -> `/init` sources `switch-to-alpine.sh` (only with bootarg
`gta8.distro=alpine`) -> userdata mounted READ-ONLY -> `alpine.sqfs` loop-mounted -> overlayfs (tmpfs upper) ->
`switch_root` -> Alpine busybox init -> `boot.sh` (USB net, ssh, udev, seatd) -> `session.sh` (touch desktop).
Nothing is ever written to the eMMC: the block devices are set read-only before the mount, ext4 is mounted
`ro,noload` (no journal replay), and every write inside Alpine goes to RAM (lost at reboot).

## Files
- `build-distro.sh` (WSL, no root): bootstraps apk-tools-static exactly like `gpu/userspace/build-gpu-user.sh`
  (Alpine v3.25; signed APKINDEX + every package checked against the Alpine keys; the bootstrap .apks are re-fetched
  through apk and compared), installs 152 aarch64 packages with `--no-scripts` into `~/code/ml-distro/root`, redoes
  what the skipped scripts would have done, adds `rootfs/`, packs `~/code/ml-distro/alpine.sqfs` (+ `.sha256`).
  `REUSE=1` keeps the installed tree and only redoes our files + image. `COMP=xz|zstd` needs the kernel options below.
- `mktar.py`: packs the tree as a tar stream for `sqfstar` with the owners/modes apk would have set as root
  (from `lib/apk/db/installed`: e.g. doas 4755, bbsuid 4111; everything root:root; /home/jake 1000:1000;
  /etc/shadow root:shadow 0640). User-mode apk drops setuid bits and owners on disk; this restores them in the image.
- `switch-to-alpine.sh`: the busybox side (sourced by PID 1). Falls back on ANY error (logs `distro: ...`, undoes
  its mounts, returns -> the normal initramfs continues with USB gadget + telnet).
- `rootfs/etc/inittab`, `rootfs/etc/distro/{common,boot,session}.sh`, `rootfs/etc/doas.d/distro.conf`.
- `test-qemu.sh`: PC test of the whole chain (see "Tested on the PC").

## What is in the image
alpine-base (busybox init is used, OpenRC is installed but not run), busybox-extras (udhcpd, telnetd), dropbear
(+scp, sftp-server), doas, eudev, seatd, libinput, sway + swaybar + swaybg, foot, wvkbd (on-screen keyboard),
weston 16 (drm backend, desktop shell, weston-terminal, weston-keyboard), mesa-dri-gallium/egl/gbm/gles 26.x
(panfrost + llvmpipe, real libLLVM 170 MB), font-dejavu, evtest, drm_info.
Size: tree 319 MB, **alpine.sqfs 113 MiB (118,202,368 bytes) with gzip**. With xz it would be ~20% smaller.

Why sway + wvkbd as the default instead of weston: the tablet has no keyboard. weston-keyboard only types into
text-input-v1 clients, and neither weston-terminal nor foot is one. wvkbd uses virtual-keyboard-v1, which sway
supports, so on sway a finger can type into foot. Weston is kept as an automatic fallback (`gta8.wm=weston`).
Both use the pixman (CPU) renderer, which is right for simpledrm. panfrost can't scan out to simpledrm, so GL
compositing waits for the real DRM driver (DISP=drm). GPU clients can still use renderD128 offscreen.

Users: `root` and `jake` (uid 1000, groups wheel, video, input, seat, audio, render). Both have password `*`
(no password works; `*` rather than `!`, because dropbear treats `!` as locked and would refuse keys too).
Both have the PC's PUBLIC key `gta8_ed25519.pub` in `~/.ssh/authorized_keys`. No private key was read or copied.
`doas` without a password for wheel. Dropbear host keys are created at the first connection (`-R`) and
are new on every boot, because everything is in RAM. So use `-o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null`.

Install scripts that were skipped (`--no-scripts`) and how they were replaced:
- busybox / busybox-extras `--install -s`: applet symlinks are created from `--list-full` (run with qemu-aarch64).
- addgroup/adduser in pre-install scripts (seat, weston-launch, klogd, shadow, render): parsed from the
  scripts db and added to passwd/group.
- alpine-baselayout `chown root:shadow /etc/shadow`: done in mktar.py.
- fontconfig trigger: `fc-cache --sysroot` via qemu-aarch64. eudev: `udevadm hwdb --update --root`.
  gdk-pixbuf: loaders.cache via qemu-aarch64.
- Skipped on purpose: glib-compile-schemas/gio-querymodules, shared-mime-info, mkfontscale (only GTK/X apps
  need them), openrc runlevel migration (not used), eudev `udevadm control --reload` (nothing running).

## Inside Alpine (boot.sh / session.sh, logs: `dmesg | grep distro:`, /run/distro.log, /run/<wm>-<user>.log)
1. Mounts /run, /tmp, /dev/pts, /dev/shm and configfs. Sets the hostname to gta8-alpine.
2. USB: the same configfs RNDIS gadget, MACs and addresses as `mlinit/init.sh` (10.15.19.82, udhcpd .100-.110).
   telnetd stays as a fallback (no password, USB link only, as before); `gta8.telnet=0` turns it off.
3. dropbear on :22, key only (`-s`). `ssh -i ~/.ssh/gta8_ed25519 root@10.15.19.82` (or `jake@`).
4. eudev (udevd + trigger + settle). libinput needs udev's properties, or it won't see the touchscreen.
5. seatd (`-g seat`), then session.sh: sway as jake on /dev/dri/card0, with `WLR_RENDERER=pixman`, foot,
   wvkbd-mobintl, and swaybar with a clock. Defaults are portrait and scale 2.
   Fallbacks: two fast exits -> retry as root; two more -> weston + weston-terminal; 6 fast exits in total -> give up
   (fbcon stays, ssh/telnet stay up). Each exit puts the compositor's last 12 log lines in dmesg.
6. After `gta8.hold` seconds (default 540, like the initramfs) it runs `sync; reboot -f`; 0 = never. It logs `alive` every 60 s.
Bootargs: `gta8.wm=sway|weston gta8.user=jake|root gta8.rotate=0|90|180|270 gta8.scale=N gta8.hold=S gta8.telnet=0|1`.
Rotation sets the sway/weston output transform. On sway it also sets a libinput calibration matrix for touch.
If touch is mirrored after rotating, swap the 90/270 matrices in session.sh (not tested on the device).
Read-only userdata is visible at /media/userdata (UT home = /media/userdata/user-data/phablet).

## Integration (not applied: ml-build.sh, mlinit/init.sh and ~/code/mainline were left untouched)
ml-build.sh, right after the line `tr -d '\r' < $G/mlinit/init.sh > $R/init; ...`:
```
tr -d '\r' < $G/distro/switch-to-alpine.sh > $R/bin/switch-to-alpine.sh
```
ml-build.sh, add to the `$S ...` config line. All of these are already `=y` in today's ~/code/mainline/.config
(checked). Listing them pins them against defconfig drift:
```
$S -e BLK_DEV_LOOP -e SQUASHFS -e SQUASHFS_ZLIB -e OVERLAY_FS -e EXT4_FS -e TMPFS -e DEVTMPFS -e EFI_PARTITION \
   -e INPUT_EVDEV -e UNIX -e INET -e PACKET -e VT -e UNIX98_PTYS -e INOTIFY_USER -e EPOLL -e SIGNALFD -e TIMERFD \
   -e EVENTFD -e MEMFD_CREATE -e FHANDLE -e SHMEM -e SYSVIPC -e FILE_LOCKING -e BINFMT_SCRIPT -e SYNC_FILE \
   -e DRM_SIMPLEDRM -e DRM_FBDEV_EMULATION -e CONFIGFS_FS -e USB_CONFIGFS_RNDIS
# optional, for a ~20% smaller image (then build with COMP=xz or COMP=zstd):
$S -e SQUASHFS_XZ -e SQUASHFS_ZSTD
```
(XZ and ZSTD are the only ones missing today, so the default image uses gzip = SQUASHFS_ZLIB, which is already there.)

mlinit/init.sh, right after `log "udc: $(ls /sys/class/udc 2>&1)"` and BEFORE the `G=/sys/kernel/config/usb_gadget/g1`
block. That way, when the switch works, the initramfs hasn't started udhcpd, telnetd or the background loops that would
otherwise survive switch_root; when it fails, everything below runs as today:
```
[ -f /bin/switch-to-alpine.sh ] && . /bin/switch-to-alpine.sh
```
Must be `.` (sourced): switch_root only works from PID 1. Without the bootarg it returns at once (no delay).

Bootarg: add `gta8.distro=alpine` to the jump bootargs (make-kexec-dtb.sh `EXTRA="gta8.distro=alpine"`).
Also raise the failsafe, or the AP watchdog resets Alpine at 600 s: e.g. `gta8_failsafe=1800 gta8.hold=1700`.

Put the image on the tablet (normal kernel, over ssh), then sync before the jump:
```
scp -i ~/.ssh/gta8_ed25519 alpine.sqfs phablet@10.15.19.82:/home/phablet/alpine.sqfs
ssh ... 'sha256sum /home/phablet/alpine.sqfs; sync; findmnt -no SOURCE,TARGET /home /userdata'
```
switch-to-alpine.sh looks in the userdata filesystem for `user-data/phablet/alpine.sqfs`, then `phablet/alpine.sqfs`, then
`alpine.sqfs` (UT bind-mounts /userdata/user-data to /home). If findmnt shows something else, pass
`gta8.distro_img=<path inside userdata>`. The partition is found by GPT name (`PARTNAME=userdata` in
/sys/class/block/*/uevent, waits up to 25 s for mmc). Its mmcblk0pN number wasn't in the repo notes; to pin it,
use `gta8.distro_dev=mmcblk0pNN`.
Expected dmesg on success: `distro: userdata = /dev/mmcblk0pNN ... ro=1`, `distro: image ... mounted, switching root`,
then `distro: boot.sh start`, `usb0 up`, `dropbear on :22`, `input event0: Himax HX83102E Touchscreen`, `sway up: wayland-1`.

## Tested on the PC (test-qemu.sh)
qemu-system-aarch64 10.x (Alpine x86_64 package in ~/code/ml-distro/hosttools, run through its own musl loader,
nothing installed on the system) + Alpine linux-virt 7.3.9 kernel + a test initramfs with the TABLET's busybox
(~/code/bb-arm64) and the real switch-to-alpine.sh. The disk is a GPT image with a partition named "userdata" (ext4,
user-data/phablet/alpine.sqfs), attached read-only. Results (Dec 17, sway run + weston run, ~20 s to desktop under TCG):
- switch-to-alpine.sh found the partition by PARTNAME, set it ro=1, mounted ext4 ro,noload + the squashfs + overlay,
  then `exec switch_root`. The mounts in Alpine are /media/userdata (ext4), /media/alpine-lower (squashfs),
  /media/alpine-rw (tmpfs), / (overlay).
- Fallback checked: with no matching partition it logged `distro: no userdata partition after 25s`, returned, and
  the initramfs carried on.
- boot.sh: dropbear answered through a port forward (`SSH-2.0-dropbear_2026.94`), udev classified the virtio input
  devices, seatd ran, and DHCP worked in test mode. The USB gadget is absent in qemu ("configfs usb_gadget missing", expected).
- sway as jake: `sway up: wayland-1`. Screendump shows foot at the top, wvkbd at the bottom and swaybar with the clock.
  weston as jake: desktop shell, panel with clock, weston-terminal.
- Harmless log noise: "Unable to clone DRM fd" (wlroots), "Fontconfig: No writable cache directories" (weston-terminal).
- Not testable in qemu: simpledrm, the Himax touch, the musb gadget. Key login wasn't tried: the private key was
  deliberately not used.

## Risks
- Untested on the device: simpledrm + sway/wlroots pixman (should work, since simpledrm is a normal KMS
  driver). Also untested: touch through libinput/udev (our Himax driver must report INPUT_PROP_DIRECT + ABS_MT, or
  libinput will treat it as a touchpad), wvkbd on a 1200x1920 panel at scale 2.
- `exec switch_root` is the one step with no way back. If it fails after the exec (e.g. a broken /sbin/init in
  the image), PID 1 dies -> kernel panic -> the failsafe watchdog resets to the normal kernel (as with any bad test
  kernel). The script checks the image (bin/busybox, etc/distro/boot.sh) before that point.
- ext4 `ro,noload` on a filesystem the normal kernel didn't unmount cleanly (kexec jump) shows the last
  committed state. A freshly copied alpine.sqfs may be incomplete without `sync` before the jump -> always sync.
  The squashfs then fails to mount -> fallback.
- Every write to / goes to RAM (tmpfs is at most 40% of RAM, ~1.3 GB). Nothing persists.
- telnetd without a password and doas nopass: same exposure as the current initramfs (USB link only, RAM-only).
  Turn telnet off with `gta8.telnet=0` once ssh is proven.
- Alpine's `reboot -f` uses the same kernel restart path as the initramfs (gta8-failsafe restart handler).
- The image holds the real libLLVM (170 MB of the 319 MB). The LLVM stub from gpu/userspace could shrink it if needed.
