# Auto-boot into mainline Alpine without flashing (plan, Dec 19)

Goal: power on -> Ubuntu Touch kernel starts (boot partition unchanged) -> early systemd unit jumps (kexec)
into mainline Alpine, unless Jake asks for Ubuntu Touch. Any reset or crash lands back in Ubuntu Touch.
Nothing is written to boot/recovery/vbmeta. Undo = disable one systemd unit.

## Pieces
1. **Launcher unit on Ubuntu Touch** (`gta8-autoboot.service`, after local-fs + userdata mounted, before lightdm):
   - skip if `/home/phablet/.no-autoboot` exists, or Volume Up is held (read gpio-keys state with EVIOCGKEY,
     tiny python3 helper), or the boot-try counter says the last 2 tries never reported success
   - send `watchdog rstoff` to /dev/sctl_pm (PMIC reset off; mainline can't hand it to the CM4 yet)
   - kexec -l the newest proven Image + dtb from /home/phablet/mainline/, then systemctl kexec
2. **Mainline side** (bootargs): `gta8.distro=alpine gta8.hold=0 gta8_failsafe=300 gta8_failsafe_feed=30`
   = runs until shut down; a hard kernel hang still resets within 5 min (feed mode, test 120+).
3. **Success marker** (needs eMMC writes, test 120 first): Alpine writes `boot-ok <time>` into a small
   status file on userdata (or pad2 while writes are new); the launcher resets the try counter when it sees it.
4. **Persistence**: Alpine's overlay upper on an ext4 image file in userdata (`/home/phablet/alpine-home.img`),
   e2fsck before every mount; until proven, tmpfs (forget on reboot) as today.
5. **Getting back to Ubuntu Touch**: `reboot` in Alpine -> watchdog restart -> bootloader -> UT kernel ->
   launcher sees Volume Up / .no-autoboot / a one-shot `stay-ut` flag file.

## Still needed before Jake uses it daily
- eMMC write proven (test 120: pad2), then rw mount of userdata with journaling + e2fsck
- feed-mode long run (30 min, then hours)
- battery/charging status in Alpine (charger read-only driver works; charging itself is done by the chip)
- power off from Alpine (PMIC power-off path) - today only restart works
- a real BD_ADDR for Bluetooth, Wi-Fi data path stability
