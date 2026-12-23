#!/bin/sh
# Try a new kernel image from RAM out of our own running Linux (nothing is flashed; a restart = the flashed image).
#   sh test-new-image.sh DIR check   checks + dry load only
#   setsid sh test-new-image.sh DIR jump
# DIR (in /tmp): Image (the stub Image), k2.dtb, SHA256SUMS. Order from the Dec 22 review: the saved-files disks are
# read-only BEFORE the jump, else reboot instead.
D=$1; trap '' HUP INT TERM
log() { echo "test-new-image: $*"; echo "test-new-image: $*" > /dev/kmsg; }
die() { log "STOP: $*"; exit 1; }
giveup() { log "GIVING UP -> normal restart: $*"; sleep 1; echo b > /proc/sysrq-trigger; sleep 5; reboot -nf; }
cd "$D" && sha256sum -c SHA256SUMS >/dev/null 2>&1 || die "checksums"
echo 0 > /sys/devices/system/cpu/cpu7/online && sleep 1 && echo 1 > /sys/devices/system/cpu/cpu7/online || die "cpu7 off/on"
kexec -c -d -l "$D/Image" --dtb="$D/k2.dtb" > /tmp/kexec-dry.txt 2>&1 || { tail -3 /tmp/kexec-dry.txt; die "dry load"; }
kexec -u; log "checks OK"; [ "$2" = jump ] || exit 0
touch /run/session.gaveup
pkill sway; pkill wvkbd; pkill foot
for i in 1 2 3 4 5; do pgrep sway >/dev/null || break; sleep 1; done
pgrep sway >/dev/null && die "sway still running"
pkill udhcpc; pkill wpa_supplicant; pkill bluetoothd; pkill btvhci; sleep 1; ip link set wlan0 down
for g in /sys/bus/platform/drivers/panfrost/*.gpu; do [ -e "$g" ] && { echo "${g##*/}" > /sys/bus/platform/drivers/panfrost/unbind || die "panfrost"; }; done
kexec -c -l "$D/Image" --dtb="$D/k2.dtb" || die "load"
log "loaded; closing the disks"
cd /; kill -TERM -1; sleep 2; kill -KILL -1; sleep 1
rm -f /media/alpine-rw/.boot-tries; sync
mount -o remount,ro / 2>/dev/null; mount -o remount,ro /media/alpine-rw 2>/dev/null; sync
echo 1 > /proc/sys/kernel/sysrq; echo u > /proc/sysrq-trigger; sleep 2
for m in /media/.ud/rw /media/alpine-rw; do
  grep -qE " $m [a-z0-9]+ ro[, ]" /proc/mounts || giveup "$m is not read-only"
done
log "disks read-only; jumping"; sleep 1
kexec -e
giveup "kexec -e returned"
