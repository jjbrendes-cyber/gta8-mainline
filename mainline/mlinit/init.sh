#!/bin/busybox sh
# /init for mainline USB tests on the Tab A8 (busybox-static from Ubuntu noble).
# Sets up a USB RNDIS gadget at 10.15.19.82 (same address the normal system uses), a DHCP server for the PC,
# and telnetd (no password, bound to the USB link only - RAM-only test system). Logs to /dev/kmsg.
# Reboots itself at HOLD seconds; the kernel failsafe (gta8_failsafe=) resets the chip a bit later anyway.
HOLD=540
/bin/busybox mkdir -p /bin /sbin /usr/bin /usr/sbin /proc /sys /dev /tmp /etc /var/run
/bin/busybox --install -s
mount -t devtmpfs dev /dev
mount -t proc proc /proc
mount -t sysfs sys /sys
mount -t configfs none /sys/kernel/config 2>/dev/null
mkdir -p /dev/pts; mount -t devpts devpts /dev/pts
log() { echo "gta8-ml: $*" > /dev/kmsg; }
log "busybox init start, kernel $(uname -r)"
log "udc: $(ls /sys/class/udc 2>&1)"

# DISTRO: switch into Alpine (only with bootarg gta8.distro=alpine; returns on failure)
[ -f /bin/switch-to-alpine.sh ] && . /bin/switch-to-alpine.sh
G=/sys/kernel/config/usb_gadget/g1
if mkdir $G 2>/dev/null; then
  echo 0x1d6b > $G/idVendor; echo 0x0104 > $G/idProduct
  mkdir -p $G/strings/0x409
  echo gta8-mainline > $G/strings/0x409/serialnumber
  echo "Linux mainline" > $G/strings/0x409/manufacturer
  echo "Galaxy Tab A8 mainline" > $G/strings/0x409/product
  mkdir -p $G/configs/c.1/strings/0x409
  echo "RNDIS" > $G/configs/c.1/strings/0x409/configuration
  mkdir -p $G/functions/rndis.usb0
  echo 02:00:00:a8:00:01 > $G/functions/rndis.usb0/dev_addr
  echo 02:00:00:a8:00:02 > $G/functions/rndis.usb0/host_addr
  # Windows: match the built-in RNDIS driver via Microsoft OS descriptors
  echo 1 > $G/os_desc/use; echo 0xcd > $G/os_desc/b_vendor_code; echo MSFT100 > $G/os_desc/qw_sign
  echo RNDIS > $G/functions/rndis.usb0/os_desc/interface.rndis/compatible_id
  echo 5162001 > $G/functions/rndis.usb0/os_desc/interface.rndis/sub_compatible_id
  ln -s $G/functions/rndis.usb0 $G/configs/c.1/
  ln -s $G/configs/c.1 $G/os_desc/
  U=$(ls /sys/class/udc | head -n1)
  echo "$U" > $G/UDC && log "gadget bound to $U" || log "gadget bind FAILED ($U)"
else
  log "configfs usb_gadget missing"
fi
# eMMC: make every mmc block device read-only as soon as it shows up, never mount anything
( for i in $(seq 1 20); do
    for b in /sys/class/block/mmcblk*; do [ -e "$b" ] || continue; n=$(basename $b); [ -e /tmp/ro.$n ] && continue
      blockdev --setro /dev/$n 2>/dev/null && touch /tmp/ro.$n; done
    sleep 1; done
  log "mmc: $(ls /sys/class/block | grep mmc | wc -l) block devices, ro flags: $(cat /sys/class/block/mmcblk0/ro 2>/dev/null)/$(cat /sys/class/block/mmcblk0p37/ro 2>/dev/null)"
  log "mmc card: $(cat /sys/class/block/mmcblk0/device/name 2>/dev/null) size $(cat /sys/class/block/mmcblk0/size 2>/dev/null) sectors, timing $(cat /sys/kernel/debug/mmc0/ios 2>/dev/null | grep -i timing)"
  for b in /sys/class/block/mmcblk0p*; do [ -e "$b" ] && grep -h PARTNAME $b/uevent; done | tr '\n' ' ' | head -c 900 | while read -r l; do log "parts: $l"; done ) &
sleep 1
ifconfig usb0 10.15.19.82 netmask 255.255.255.0 up && log "usb0 up" || log "usb0 missing"
cat > /etc/udhcpd.conf <<EOF
start 10.15.19.100
end 10.15.19.110
interface usb0
max_leases 4
option subnet 255.255.255.0
option lease 600
EOF
touch /var/udhcpd.leases
udhcpd /etc/udhcpd.conf && log "udhcpd started"
telnetd -l /bin/sh -b 10.15.19.82 && log "telnetd on 10.15.19.82:23"
# proof of life on the screen: color bars + white dots under fingers (demo/touchpaint.c)
echo 0 > /sys/class/graphics/fbcon/cursor_blink 2>/dev/null
[ -x /bin/touchpaint ] && { /bin/touchpaint & log "touchpaint started"; }
[ -x /alpine/run-gpu-proof.sh ] && { /alpine/run-gpu-proof.sh & log "gpu-proof started"; }

t=0
while [ $t -lt $HOLD ]; do
  sleep 30; t=$((t + 30))
  [ $t -eq 90 ] && for f in /sys/class/net/usb0/statistics/*; do v=$(cat $f); [ "$v" != 0 ] && log "stat $(basename $f)=$v"; done
  [ $t -eq 60 ] && log "leases: $(cat /var/udhcpd.leases 2>/dev/null | wc -c) bytes; arp: $(cat /proc/net/arp | tail -n +2 | tr '\n' ' ')"
  N=/sys/class/net/usb0/statistics
  log "net rx $(cat $N/rx_packets 2>/dev/null)/$(cat $N/rx_errors 2>/dev/null)err tx $(cat $N/tx_packets 2>/dev/null)/$(cat $N/tx_errors 2>/dev/null)err; irq $(grep -i musb /proc/interrupts | tr -s ' ' | cut -c1-80)"
  log "alive ${t}s; usb0 $(cat /sys/class/net/usb0/operstate 2>/dev/null); udc state $(cat /sys/class/udc/*/state 2>/dev/null)"
done
log "reboot now"
sync; reboot -f &
sleep 15; log "reboot -f still not done after 15 s, using sysrq b"; echo b > /proc/sysrq-trigger
