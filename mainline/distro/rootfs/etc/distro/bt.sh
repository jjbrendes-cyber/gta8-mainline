#!/bin/sh
# Bluetooth in the Alpine session (BT=1 kernel: uwe5622 tty-sdio /dev/ttyBT0 + rfkill "bluetooth", CONFIG_BT_HCIVHCI).
# Started in the background by boot.sh. Standard stack: btvhci bridge (/dev/ttyBT0 <-> /dev/vhci -> kernel hci0),
# dbus + bluetoothd, then a timed `bluetoothctl scan`. Summary in dmesg as "gta8-distro-bt: ..." lines,
# ending with "RESULT: PASS N devices" or "RESULT: FAIL <why>". Full logs: /run/bt*.log.
# Bootargs: gta8.bt=0 (off; default on when /dev/vhci + rfkill "bluetooth" exist), gta8.btwait=N (wait for wlan0, def. 60),
#           gta8.btscan=N (scan seconds, def. 20), gta8.btvhci=stop (stop the bridge after the scan).
# Order mirrors bt/bt-test.sh (test 102): CP2 up via Wi-Fi first, then rfkill unblock -> in-kernel vendor init.
. /etc/distro/common.sh
blog() { echo "gta8-distro-bt: $*" > /dev/kmsg 2>/dev/null; echo "$(cut -d' ' -f1 /proc/uptime) $*" >> /run/bt.log; }
fail() { blog "cp2 asserts in dmesg: $(dmesg | grep -ci 'assert')"; blog "RESULT: FAIL $*"; exit 0; }
BT=auto; WAIT=60; SCAN=20
for w in $(cat /proc/cmdline); do case "$w" in
  gta8.bt=*) BT=${w#*=};; gta8.btwait=*) WAIT=${w#*=};; gta8.btscan=*) SCAN=${w#*=};; esac; done
[ "$BT" = 0 ] && { blog "skipped (gta8.bt=0)"; exit 0; }
btrf() { for r in /sys/class/rfkill/rfkill*; do [ "$(cat $r/name 2>/dev/null)" = bluetooth ] && { echo $r; return; }; done; }
R=$(btrf)
if [ ! -e /dev/vhci ] || [ -z "$R" ]; then
  blog "no BT in this kernel (vhci: $([ -e /dev/vhci ] && echo yes || echo no), rfkill: $(cat /sys/class/rfkill/*/name 2>/dev/null | tr '\n' ' ')) - BT=1 build needed"
  [ "$BT" = auto ] && exit 0; fail "no /dev/vhci or bt rfkill"
fi
BV=$(command -v btvhci); [ -n "$BV" ] || fail "no btvhci in the image"
BD=$(ls /usr/lib/bluetooth/bluetoothd /usr/libexec/bluetooth/bluetoothd 2>/dev/null | head -n1)
[ -n "$BD" ] && command -v bluetoothctl >/dev/null || fail "bluez missing (bluetoothd/bluetoothctl)"

# 1. CP2 first (Wi-Fi boots it); let boot.sh's Wi-Fi scan finish so BT power-up does not overlap it
t=0; while [ $t -lt "$WAIT" ] && [ ! -e /sys/class/net/wlan0 ]; do sleep 1; t=$((t+1)); done
if [ -e /sys/class/net/wlan0 ]; then blog "wlan0 present after ${t}s (CP2 booted)"
else blog "no wlan0 after ${WAIT}s - starting BT anyway"; fi
t=0; while [ $t -lt 45 ] && [ -e /sys/class/net/wlan0 ] && [ ! -e /run/wifi-scan.done ]; do sleep 1; t=$((t+1)); done
[ -e /run/wifi-scan.done ] && blog "wifi scan finished (waited ${t}s)"
sleep 2

# 2. vendor rfkill -> start_marlin(BT) + PSKEY/RF/enable from /lib/firmware/bt_configure_*.ini (kernel)
ls /lib/firmware/bt_configure_pskey.ini >/dev/null 2>&1 || blog "no /lib/firmware/bt_configure_pskey.ini (raw core)"
blog "unblocking $R (soft=$(cat $R/soft) hard=$(cat $R/hard))"
echo 0 > $R/soft 2>/dev/null || blog "write $R/soft failed (see 'bluetooth_set_power' lines)"
blog "rfkill now soft=$(cat $R/soft) state=$(cat $R/state)"
t=0; while [ $t -lt 10 ] && [ ! -e /dev/ttyBT0 ]; do sleep 1; t=$((t+1)); done
[ -e /dev/ttyBT0 ] || fail "no /dev/ttyBT0"
if dmesg | grep -q 'WITHOUT vendor init'; then
  blog "no vendor init (no ini): raw core enable pass"
  command -v btscan >/dev/null && { btscan -m raw -e -i 0 -l 0 > /run/btscan-enable.log 2>&1; blog "core enable pass exit $?"; }
else dmesg | grep -q 'vendor init done' && blog "kernel vendor init done (PSKEY/RF/enable)"; fi

# 3. btvhci bridge -> hciN
rm -f /tmp/btvhci.idx
$BV -o /tmp/btvhci.idx > /run/btvhci.log 2>&1 &
VP=$!; blog "btvhci started (pid $VP)"
t=0; while [ $t -lt 10 ] && [ ! -s /tmp/btvhci.idx ]; do sleep 1; t=$((t+1)); done
[ -s /tmp/btvhci.idx ] || { kill $VP 2>/dev/null; fail "btvhci made no hci device in 10 s"; }
HI=$(cat /tmp/btvhci.idx); blog "vhci bridge up: hci$HI"
# the new hci rfkill inherits the blocked boot state of the bluetooth type (test 101) -> unblock it
for i in 1 2 3 4 5; do
  n=0; for r in /sys/class/rfkill/rfkill*; do [ "$(cat $r/type 2>/dev/null)" = bluetooth ] || continue
    [ "$(cat $r/soft)" = 1 ] && { echo 0 > $r/soft; blog "unblocked $(cat $r/name) ($r)"; }; n=$((n+1)); done
  [ $n -ge 2 ] && break; sleep 1
done

# 4. dbus (system bus) + bluetoothd
if [ ! -S /run/dbus/system_bus_socket ]; then
  mkdir -p /run/dbus /var/lib/dbus; dbus-uuidgen --ensure 2>/dev/null
  dbus-daemon --system --syslog-only > /run/dbus.log 2>&1 || blog "dbus-daemon start failed: $(head -c 150 /run/dbus.log)"
  t=0; while [ $t -lt 10 ] && [ ! -S /run/dbus/system_bus_socket ]; do sleep 1; t=$((t+1)); done
fi
[ -S /run/dbus/system_bus_socket ] || fail "no dbus system bus"
blog "dbus system bus up"
mkdir -p /var/lib/bluetooth
$BD -n > /run/bluetoothd.log 2>&1 &
BP=$!; blog "bluetoothd started (pid $BP, $BD)"
t=0; while [ $t -lt 15 ]; do bluetoothctl list 2>/dev/null | grep -q '^Controller' && break; sleep 1; t=$((t+1)); done
C=$(bluetoothctl list 2>/dev/null | grep '^Controller' | head -n1)
[ -n "$C" ] || { tail -n 5 /run/bluetoothd.log | while read -r l; do blog "  bluetoothd: $(echo "$l" | cut -c1-160)"; done
  kill -0 $BP 2>/dev/null || fail "bluetoothd exited"; fail "bluetoothd sees no controller"; }
blog "bluez: $(echo "$C" | cut -c1-80) (after ${t}s)"

# 5. power on + timed scan
bluetoothctl power on > /run/bt-power.log 2>&1
P=$(bluetoothctl show 2>/dev/null | grep -m1 'Powered:' | tr -d '\t')
blog "power on: $(grep -m1 -iE 'succeeded|failed|error' /run/bt-power.log | cut -c1-100); $P"
echo "$P" | grep -q yes || { tail -n 5 /run/bluetoothd.log | while read -r l; do blog "  bluetoothd: $(echo "$l" | cut -c1-160)"; done; fail "adapter not powered"; }
blog "scanning ${SCAN}s (bluetoothctl --timeout $SCAN scan on)"
timeout $((SCAN + 15)) bluetoothctl --timeout "$SCAN" scan on > /run/bt-scan.log 2>&1
blog "scan exit $?; scan log: $(grep -c 'NEW.*Device' /run/bt-scan.log) NEW lines, $(grep -ci 'discovery started' /run/bt-scan.log) 'Discovery started'"
N=$(bluetoothctl devices 2>/dev/null | grep -c '^Device ')
kill -0 $BP 2>/dev/null || blog "bluetoothd died during the scan"
blog "cp2 asserts in dmesg: $(dmesg | grep -ci 'assert')"
grep -q 'gta8.btvhci=stop' /proc/cmdline && { kill $BP $VP 2>/dev/null; blog "bluetoothd + btvhci stopped"; }
# 6. Bluetooth audio daemon (Dec 18): bluez-alsa as A2DP source; pair/play with /usr/local/bin/bt-audio
BA=$(command -v bluealsad || command -v bluealsa)
if [ -n "$BA" ] && kill -0 $BP 2>/dev/null; then $BA -p a2dp-source > /run/bluealsa.log 2>&1 & sleep 2
  if kill -0 $! 2>/dev/null; then blog "bluealsa up ($BA, a2dp-source)"; else blog "bluealsa exited: $(tail -n1 /run/bluealsa.log | cut -c1-120)"; fi
else blog "bluealsa not started (missing or bluetoothd down)"; fi
if [ "$N" -gt 0 ]; then blog "RESULT: PASS $N devices"
else blog "RESULT: FAIL controller powered, 0 devices heard (scan log: $(grep -m1 -iE 'fail|error|not ' /run/bt-scan.log | cut -c1-80))"; fi
