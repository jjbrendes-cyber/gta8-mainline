#!/bin/sh
# Alpine on the Tab A8 mainline kernel: runs once at boot (inittab sysinit).
# Root is overlayfs (squashfs from userdata + tmpfs upper): everything written here is RAM-only, or saved when /run/persist exists (gta8.persist=1).
mountpoint -q /run || mount -t tmpfs -o mode=755,nosuid,nodev tmpfs /run
. /etc/distro/common.sh
log "boot.sh start, kernel $(uname -r), wm=$WM user=$DUSER rotate=$ROTATE scale=$SCALE hold=$HOLD"
mountpoint -q /proc || mount -t proc proc /proc
mountpoint -q /sys  || mount -t sysfs sys /sys
mountpoint -q /dev  || mount -t devtmpfs dev /dev
mkdir -p /dev/pts /dev/shm
mountpoint -q /dev/pts || mount -t devpts -o gid=5,mode=620 devpts /dev/pts
mountpoint -q /dev/shm || mount -t tmpfs -o mode=1777,nosuid,nodev shm /dev/shm
mountpoint -q /tmp     || mount -t tmpfs -o mode=1777,nosuid,nodev tmp /tmp
mountpoint -q /sys/kernel/config || mount -t configfs none /sys/kernel/config 2>/dev/null
mkdir -p /run/user /var/log /var/run /var/empty
hostname gta8-alpine
ifconfig lo 127.0.0.1 up
[ -s /etc/clock ] && [ "$(date +%s)" -lt "$(cat /etc/clock)" ] && date -s "@$(cat /etc/clock)" >/dev/null   # no RTC driver yet: last known time
if [ -f /run/persist ]; then log "saving files: ON ($(cat /run/persist))"; else log "saving files: OFF $(cat /run/persist.off 2>/dev/null)"; fi
log "mounts: $(grep -E ' (/|/media/[a-z-]+) ' /proc/mounts | cut -d' ' -f1-3 | tr '\n' ';')"

# --- USB network: same gadget, MACs and addresses as mlinit/init.sh (RNDIS 10.15.19.82, DHCP .100-.110)
G=/sys/kernel/config/usb_gadget/g1
if [ -d $G ] && [ -n "$(cat $G/UDC 2>/dev/null)" ]; then
  log "usb gadget already bound to $(cat $G/UDC)"
elif mkdir -p $G 2>/dev/null && [ -d $G ]; then
  echo 0x1d6b > $G/idVendor; echo 0x0104 > $G/idProduct
  mkdir -p $G/strings/0x409
  echo gta8-mainline > $G/strings/0x409/serialnumber
  echo "Linux mainline" > $G/strings/0x409/manufacturer
  echo "Galaxy Tab A8 Alpine" > $G/strings/0x409/product
  mkdir -p $G/configs/c.1/strings/0x409
  echo "RNDIS" > $G/configs/c.1/strings/0x409/configuration
  mkdir -p $G/functions/rndis.usb0
  echo 02:00:00:a8:00:01 > $G/functions/rndis.usb0/dev_addr
  echo 02:00:00:a8:00:02 > $G/functions/rndis.usb0/host_addr
  echo 1 > $G/os_desc/use; echo 0xcd > $G/os_desc/b_vendor_code; echo MSFT100 > $G/os_desc/qw_sign
  echo RNDIS > $G/functions/rndis.usb0/os_desc/interface.rndis/compatible_id
  echo 5162001 > $G/functions/rndis.usb0/os_desc/interface.rndis/sub_compatible_id
  ln -s $G/functions/rndis.usb0 $G/configs/c.1/ 2>/dev/null
  ln -s $G/configs/c.1 $G/os_desc/ 2>/dev/null
  U=$(ls /sys/class/udc 2>/dev/null | head -n1)
  if [ -n "$U" ]; then echo "$U" > $G/UDC && log "gadget bound to $U" || log "gadget bind FAILED ($U)"
  else log "no UDC (no USB gadget controller)"; fi
else
  log "configfs usb_gadget missing"
fi
for i in 1 2 3 4 5; do [ -e /sys/class/net/usb0 ] && break; sleep 1; done
if ifconfig usb0 10.15.19.82 netmask 255.255.255.0 up 2>/dev/null; then
  log "usb0 up 10.15.19.82"
  cat > /etc/udhcpd.conf <<EOF
start 10.15.19.100
end 10.15.19.110
interface usb0
max_leases 4
option subnet 255.255.255.0
option lease 600
EOF
  touch /var/lib/udhcpd.leases /var/udhcpd.leases 2>/dev/null
  (busybox-extras udhcpd /etc/udhcpd.conf || udhcpd /etc/udhcpd.conf) && log "udhcpd started"
  if [ "$TELNET" = 1 ] && [ ! -f /run/persist ]; then   # with saved files: ssh (key) only
    # fallback shell, same as the initramfs: no password, bound to the USB link only, RAM-only system
    (busybox-extras telnetd -l /bin/sh -b 10.15.19.82 || telnetd -l /bin/sh -b 10.15.19.82) && log "telnetd on 10.15.19.82:23 (fallback)"
  fi
else
  log "usb0 missing"
fi
if [ "$DTEST" = 1 ] && [ -e /sys/class/net/eth0 ]; then
  ifconfig eth0 up; ( udhcpc -i eth0 -q -n -t 10 >/dev/null 2>&1 && log "eth0 $(ip -4 -o addr show eth0 | awk '{print $4}')" || log "eth0 dhcp failed" ) &
fi

# --- ssh: dropbear, public-key only (-s), host keys made at first connection (-R; RAM-only, new every boot)
mkdir -p /etc/dropbear
if dropbear -R -s -p 22 -P /run/dropbear.pid; then log "dropbear on :22 (key only; keys for root,jake: $(cat /root/.ssh/authorized_keys 2>/dev/null | wc -l))"
else log "dropbear FAILED"
  [ -f /run/persist ] && busybox-extras telnetd -l /bin/sh -b 10.15.19.82 && log "telnetd on usb instead (ssh is down)"; fi

# --- devices: eudev gives libinput the udev properties (ID_INPUT_TOUCHSCREEN, seat) it needs
if command -v udevd >/dev/null || [ -x /sbin/udevd ]; then
  udevd --daemon --resolve-names=never 2>/dev/null || /sbin/udevd --daemon
  udevadm trigger --type=subsystems --action=add
  udevadm trigger --type=devices --action=add
  udevadm settle -t 15 || log "udevadm settle timeout"
  log "udev up"
else
  log "udevd missing"
fi
for e in /sys/class/input/event*; do [ -e "$e" ] && log "input $(basename $e): $(cat $e/device/name 2>/dev/null)"; done
log "drm: $(ls /dev/dri 2>/dev/null | tr '\n' ' ') fb: $(cat /sys/class/graphics/fb0/virtual_size 2>/dev/null)"
for c in /sys/class/drm/card*-*; do [ -e "$c/status" ] && log "connector $(basename $c): $(cat $c/status) $(head -n1 $c/modes 2>/dev/null)"; done

# --- seat daemon (libseat: the compositor gets DRM + input fds from it, no logind needed)
seatd -g seat > /run/seatd.log 2>&1 &
# Wi-Fi radio proof: if a wlan0 shows up (WIFI=uwe kernel), bring it up and log how many networks a scan sees (count only, no names)
( for i in $(seq 1 40); do [ -e /sys/class/net/wlan0 ] && break; sleep 1; done
  if [ -e /sys/class/net/wlan0 ]; then
    ip link set wlan0 up && log "wlan0 up"; sleep 3
    for t in 1 2 3; do n=$(iw dev wlan0 scan 2>/tmp/scan.err | grep -c '^BSS '); log "wifi scan $t: $n networks $(head -c 120 /tmp/scan.err)"; [ "$n" -gt 0 ] && break; sleep 5; done
    touch /run/wifi-scan.done   # Bluetooth start waits for the scan only
    # saved network (written by the "wifi" command after Jake typed the password): reconnect by itself
    if [ -s /etc/wifi.conf ]; then
      ip link set wlan0 down; ip link set wlan0 address 02:a8:00:00:00:01 2>/dev/null; ip link set wlan0 up
      wpa_supplicant -B -i wlan0 -c /etc/wifi.conf >/dev/null 2>&1 && log "wifi: saved network, connecting"
      udhcpc -i wlan0 -b -t 10 -T 3 -A 20 -p /run/udhcpc.wlan0.pid >/dev/null 2>&1
      for i in $(seq 1 30); do ip -4 addr show wlan0 | grep -q inet && { log "wifi: address OK"; timeout 30 busybox ntpd -n -q -p pool.ntp.org >/dev/null 2>&1 && log "clock set from the network"; break; }; sleep 2; done
    fi
  fi; touch /run/wifi-scan.done ) &
# Bluetooth (BT=1 kernel): btvhci -> hci0, dbus + bluetoothd, timed scan; logs "gta8-distro-bt:" (bootarg gta8.bt=0 = off)
[ -x /etc/distro/bt.sh ] && { /etc/distro/bt.sh > /run/bt-sh.log 2>&1 & log "bt.sh started"; }
# GPU proof (Mali-G52 via panfrost): logs "distro: gpu-proof ..." lines to dmesg; frame goes to fb0 before the desktop takes over
if [ "$GPUPROOF" = 1 ] && [ -x /usr/local/bin/gpu-proof ]; then
  ( for i in $(seq 1 20); do [ -e /dev/dri/renderD128 ] && break; sleep 1; done
    MESA_SHADER_CACHE_DISABLE=true /lib/ld-musl-aarch64.so.1 /usr/local/bin/gpu-proof /dev/dri/renderD128 2>&1 | while IFS= read -r l; do log "gpu-proof: $l"; done ) &
fi
log "seatd started"

# --- heartbeat + end-of-run restart (Dec 19 review of tests 119/121).
# The beat comes from THIS loop, so if the loop (or the restart below) gets stuck, beats stop and the kernel
# failsafe resets (feed mode: no beat for 120 s = no feeding). HOLD=0 = run forever, still beating.
# Restart order: sysrq on, dump blocked tasks (sysrq w) into the log, 'stop' (kernel: emergency restart in 12 s,
# hardware reset in 30 s), arm a sysrq-b fallback, then reboot -nf (no sync: root is tmpfs overlay + ro squashfs,
# userdata is mounted ro,noload - nothing to flush; test 121 most likely hung in sync).
BEAT=/sys/module/gta8_failsafe/parameters/beat
case "$HOLD" in ""|*[!0-9]*) log "bad gta8.hold=$HOLD - using 540"; HOLD=540 ;; esac
( t=0; n=0
  while [ "$HOLD" -le 0 ] 2>/dev/null || [ $t -lt $HOLD ]; do
    [ -w $BEAT ] && echo 1 > $BEAT
    sleep 20; t=$((t+20)); n=$((n+1))
    [ $t -ge 120 ] && [ -f /media/alpine-rw/.boot-tries ] && ls /run/user/*/wayland-* >/dev/null 2>&1 && rm -f /media/alpine-rw/.boot-tries && sync && log "start OK (2 min, desktop up): counter cleared"
    [ $((n % 90)) = 0 ] && [ -f /run/persist ] && [ "$(date +%Y)" -ge 2026 ] && date +%s > /etc/clock
    [ $((n % 3)) = 0 ] && log "alive ${t}s; usb0 $(cat /sys/class/net/usb0/operstate 2>/dev/null); load $(cut -d' ' -f1-3 /proc/loadavg); mem free $(awk '/MemAvailable/{print $2}' /proc/meminfo) kB"
  done
  echo 1 > /proc/sys/kernel/sysrq; log "hold ${HOLD}s reached: restarting"
  [ -f /run/persist ] && timeout 10 sync
  echo w > /proc/sysrq-trigger; log "blocked tasks dumped (sysrq w)"
  [ -w $BEAT ] && echo stop > $BEAT; log "failsafe stop sent"
  ( sleep 15; echo b > /proc/sysrq-trigger ) &
  log "reboot -nf"; reboot -nf
  log "reboot -nf returned - waiting for the sysrq b fallback" ) &
[ -x /etc/distro/heat-guard.sh ] && { setsid /etc/distro/heat-guard.sh </dev/null >/dev/null 2>&1 & }
[ -x /usr/local/bin/gta8-idle ] && { setsid sh -c 'while :; do /usr/local/bin/gta8-idle; sleep 5; done' </dev/null >/dev/null 2>&1 & }   # dark screen after 5 min (screen-off)
[ -x /etc/distro/cpu-speed.sh ] && { setsid /etc/distro/cpu-speed.sh </dev/null >/dev/null 2>&1 & }
# compressed memory (zram, Dec 22): 1.5 GB swap in RAM, before the desktop needs it
if [ -e /sys/block/zram0/disksize ] && ! grep -q zram0 /proc/swaps; then
  echo zstd > /sys/block/zram0/comp_algorithm 2>/dev/null
  echo 1536M > /sys/block/zram0/disksize && mkswap /dev/zram0 >/dev/null 2>&1 && swapon -p 100 /dev/zram0 && echo 100 > /proc/sys/vm/swappiness && log "zram: on" || log "zram: FAILED"
fi
[ -x /etc/distro/usb-auto.sh ] && { setsid /etc/distro/usb-auto.sh </dev/null >/dev/null 2>&1 & }
log "boot.sh done"
