#!/bin/sh
# inittab ::shutdown - runs once before a restart or power off: stop everything, then make the disks clean.
. /etc/distro/common.sh
trap '' TERM HUP INT
log "shutdown: start"
echo 1 > /sys/module/sgm41542_charger/parameters/gta8_otg_stop 2>/dev/null   # hub power off first
[ -f /run/persist ] && [ "$(date +%Y)" -ge 2026 ] && date +%s > /etc/clock
pkill -TERM sway 2>/dev/null; sleep 1
kill -TERM -1 2>/dev/null; sleep 2; kill -KILL -1 2>/dev/null
if [ -f /run/persist ]; then
  rm -f /etc/gta8-cpu.running   # cpu-speed: this run ended cleanly
  rm -f /media/alpine-rw/.boot-tries          # an orderly shutdown is not a failed start
  sync
  mount -o remount,ro / 2>/dev/null; mount -o remount,ro /media/alpine-rw 2>/dev/null; sync
  echo 1 > /proc/sys/kernel/sysrq; echo u > /proc/sysrq-trigger; sleep 2   # rest (userdata under the loop file) read-only
  log "shutdown: $(grep -E ' /media/(\.ud/rw|alpine-rw) ' /proc/mounts | cut -d' ' -f2,4 | cut -d, -f1 | tr '\n' ';')"
fi
log "shutdown: disks done"
