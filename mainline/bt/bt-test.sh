#!/bin/busybox sh
# Bluetooth proof for mainline (BT=1 builds): power the uwe5622 BT core via rfkill, then /bin/btscan scans
# (BR/EDR inquiry + LE scan) and logs every device to the kernel log as "gta8-bt: dev ...".
# Called from mlinit/init.sh in the background:  [ -x /bin/bt-test.sh ] && { /bin/bt-test.sh & log "bt-test started"; }
# Bootargs: gta8.bt=0 (skip), gta8.bt=hci (kernel HCI UART ldisc + hci0 instead of raw H4), gta8.bt=both (raw, then hci),
#           gta8.bt=vhci (btvhci bridge /dev/ttyBT0 <-> /dev/vhci -> hci0 = normal kernel BT device, then btscan -m vhci),
#           gta8.btwait=N (seconds to wait for Wi-Fi/CP2 first, default 60).
log() { echo "gta8-bt: $*" > /dev/kmsg; }
MODE=raw; WAIT=60
for a in $(cat /proc/cmdline); do case "$a" in
	gta8.bt=*) MODE=${a#gta8.bt=};; gta8.btwait=*) WAIT=${a#gta8.btwait=};; gta8.btdelay=*) DELAY=${a#gta8.btdelay=};; esac; done
# gta8.btdelay=N: wait N s before starting (lets the PC attach a live dmesg -w over USB first; Dec 18 tests 97/99 lost their logs)
[ -n "$DELAY" ] && { log "delay ${DELAY}s"; sleep "$DELAY"; }
[ "$MODE" = 0 ] && { log "skipped (gta8.bt=0)"; exit 0; }
[ -x /bin/btscan ] || { log "no /bin/btscan"; exit 0; }

# 1. CP2 first: Wi-Fi (sprdwl) boots CP2 ~3 s after boot; BT must not race that first power-on.
t=0; while [ $t -lt $WAIT ] && [ ! -e /sys/class/net/wlan0 ]; do sleep 1; t=$((t+1)); done
if [ -e /sys/class/net/wlan0 ]; then log "wlan0 present after ${t}s (CP2 booted), starting BT"
else log "no wlan0 after ${WAIT}s - starting BT anyway (start_marlin(BT) boots CP2 itself)"; fi
sleep 2

# 2. rfkill "bluetooth" (sprdbt_tty) -> unblock = start_marlin(MARLIN_BLUETOOTH) + in-kernel PSKEY/RF/enable
R=""
for r in /sys/class/rfkill/rfkill*; do [ "$(cat $r/name 2>/dev/null)" = bluetooth ] && R=$r; done
if [ -z "$R" ]; then
	log "no rfkill 'bluetooth' (sprdbt_tty not probed? CONFIG_TTY_OVERY_SDIO/RFKILL) - rfkill: $(cat /sys/class/rfkill/*/name 2>/dev/null | tr '\n' ' ')"
	log "RESULT: FAIL no bt rfkill"; exit 0
fi
log "unblocking $R (soft=$(cat $R/soft) hard=$(cat $R/hard))"
echo 0 > $R/soft 2>/dev/null || log "write $R/soft failed (power-on or vendor init error, see 'bluetooth_set_power' lines)"
log "rfkill now soft=$(cat $R/soft) state=$(cat $R/state)"
t=0; while [ $t -lt 10 ] && [ ! -e /dev/ttyBT0 ]; do sleep 1; t=$((t+1)); done
[ -e /dev/ttyBT0 ] || { log "RESULT: FAIL no /dev/ttyBT0"; exit 0; }
if dmesg | grep -q 'WITHOUT vendor init'; then EN=-e; log "no PSKEY/RF ini: raw core, btscan sends core enable itself"
else EN=""; dmesg | grep -q 'vendor init done' && log "kernel vendor init done (PSKEY/RF/enable)"; fi

# 3. scan
run() { /bin/btscan -m $1 $2 > /tmp/btscan-$1.log 2>&1; rc=$?; log "btscan -m $1 $2 exit $rc"; return $rc; }
vhci() {
	[ -x /bin/btvhci ] && [ -e /dev/vhci ] || { log "no /bin/btvhci or /dev/vhci (CONFIG_BT_HCIVHCI?)"; log "RESULT: FAIL no vhci"; return 2; }
	# without the ini the core enable must come before the kernel's own HCI init: one short raw pass (no scan)
	[ -n "$EN" ] && { /bin/btscan -m raw -e -i 0 -l 0 > /tmp/btscan-enable.log 2>&1; log "raw core enable pass exit $?"; }
	rm -f /tmp/btvhci.idx
	/bin/btvhci > /tmp/btvhci.log 2>&1 &
	VP=$!; log "btvhci started (pid $VP)"
	t=0; while [ $t -lt 10 ] && [ ! -s /tmp/btvhci.idx ]; do sleep 1; t=$((t+1)); done
	[ -s /tmp/btvhci.idx ] || { log "btvhci made no hci device in 10 s"; kill $VP 2>/dev/null; log "RESULT: FAIL btvhci"; return 2; }
	HI=$(cat /tmp/btvhci.idx); log "vhci bridge up: hci$HI"
	# Dec 18 test 101: the new hci rfkill inherits the "bluetooth" type's blocked boot state -> HCIDEVUP gave ERFKILL
	sleep 1; for r in /sys/class/rfkill/rfkill*; do [ "$(cat $r/type 2>/dev/null)" = bluetooth ] && [ "$(cat $r/soft)" = 1 ] && { echo 0 > $r/soft; log "unblocked $(cat $r/name) ($r)"; }; done
	run vhci "-x $HI"; rc=$?
	# leave hci$HI up and the bridge running (BlueZ/bluetoothctl can use it); gta8.btvhci=stop ends it
	grep -q 'gta8.btvhci=stop' /proc/cmdline && { kill $VP; log "btvhci stopped"; }
	return $rc
}
case "$MODE" in
	hci) run hci "$EN";;
	vhci) vhci;;
	both) run raw "$EN"; run hci "$EN";;
	*) run raw "$EN"; [ $? = 2 ] && [ -z "$EN" ] && { log "controller silent - retry with core enable (-e)"; run raw -e; };;
esac
log "cp2 asserts in dmesg: $(dmesg | grep -ci 'assert')"
true
