#!/bin/bash
# DRAFT (Dec 19) - NOT INSTALLED. Ubuntu Touch side of "boot into mainline Alpine without flashing".
# Runs once per boot from gta8-autoboot.service. Skips (stays in Ubuntu Touch) when ANY of:
#   - ~/.no-autoboot exists (permanent off) or ~/.stay-ut exists (one boot only, deleted here)
#   - Volume Up is held during the first seconds of boot
#   - the last 2 tries never reported success (~/mainline/boot-ok missing) = boot-count guard
# Undo: touch ~/.no-autoboot, or: sudo systemctl disable gta8-autoboot.service
set -u
H=/home/phablet; D=$H/mainline; LOG=$H/autoboot.log
log() { echo "$(date '+%F %T') $*" >> $LOG; }
[ -e $H/.no-autoboot ] && { log "skip: .no-autoboot"; exit 0; }
[ -e $H/.stay-ut ] && { rm -f $H/.stay-ut; log "skip: .stay-ut (one boot)"; exit 0; }

# Volume Up = gpio-keys KEY_VOLUMEUP (115). EVIOCGKEY reads the held-keys bitmap without waiting for an event.
volup_held() {
  python3 - <<'PY'
import fcntl, glob, sys
for ev in glob.glob('/sys/class/input/event*/device/name'):
    if open(ev).read().strip() != 'gpio-keys': continue
    dev = '/dev/input/' + ev.split('/')[4]
    buf = bytearray(96)
    try:
        fcntl.ioctl(open(dev, 'rb'), 0x80604518, buf)   # EVIOCGKEY(96)
    except Exception:
        sys.exit(2)   # an uncaught error would exit 1 = "not held" = fail OPEN
    sys.exit(0 if buf[115 // 8] >> (115 % 8) & 1 else 1)
sys.exit(2)   # no gpio-keys device = can't tell
PY
}
# Review (Dec 19): FAIL CLOSED - if the key can't be read (no python3, no gpio-keys, ioctl error), stay in UT.
# Note: hold Volume Up only AFTER the Samsung logo (Power+VolUp at power-on = Samsung recovery combo).
for i in 1 2 3 4 5; do
  volup_held; r=$?
  [ $r = 0 ] && { log "skip: Volume Up held"; exit 0; }
  [ $r != 1 ] && { log "skip: could not read Volume Up (rc $r) - failing closed"; exit 0; }
  sleep 1
done

# boot-count guard: Alpine writes $D/boot-ok after its desktop is up (needs the userdata write path)
T=$(cat $D/tries 2>/dev/null || echo 0)
case "$T" in ""|*[!0-9]*) T=2 ;; esac   # review: corrupt/empty counter counts as "too many tries"
if [ -e $D/boot-ok ]; then T=0; rm -f $D/boot-ok; fi
[ "$T" -ge 2 ] && { log "skip: $T tries without boot-ok - staying in Ubuntu Touch until $D/tries is removed"; exit 0; }
echo $((T + 1)) > $D/tries; sync

K=$D/Image; B=$D/dtb; [ -s $K ] && [ -s $B ] || { log "skip: no kernel/dtb in $D"; exit 0; }
# Review: same order as the proven tablet-jump.sh - sha check, load, confirm loaded, THEN PMIC rstoff, then a
# detached kexec (a synchronous systemctl kexec inside this oneshot, before lightdm, could deadlock/time out).
[ -s $K.sha256 ] && ! (cd $D && sha256sum -c --status $(basename $K).sha256) && { log "skip: Image sha mismatch"; exit 0; }
$H/opt/kexec-tools/sbin/kexec -l $K --dtb=$B || { log "skip: kexec -l failed"; exit 0; }
[ "$(cat /sys/kernel/kexec_loaded)" = 1 ] || { log "skip: kexec_loaded is not 1"; exit 0; }
if timeout 5 sh -c "printf 'watchdog rstoff\0' > /dev/sctl_pm"; then log "PMIC rstoff sent"
else $H/opt/kexec-tools/sbin/kexec -u; log "skip: rstoff failed - unloaded, staying in UT"; exit 0; fi
log "jumping to mainline (try $((T + 1)))"
systemd-run --on-active=5s --unit=gta8-autoboot-kexec systemctl kexec
