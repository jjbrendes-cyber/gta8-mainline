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
# Dec 18: test length from the bootarg gta8.hold=N (same name as the distro) (seconds, 60-1800); default stays 540
for a in $(cat /proc/cmdline); do case "$a" in gta8.hold=*) h=${a#gta8.hold=}; [ "$h" -ge 60 ] 2>/dev/null && [ "$h" -le 1800 ] && HOLD=$h;; esac; done
echo "gta8-ml: hold ${HOLD}s" > /dev/kmsg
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
  for b in /sys/class/block/mmcblk0p*; do [ -e "$b" ] && grep -h PARTNAME $b/uevent; done | tr '\n' ' ' | head -c 900 | while read -r l; do log "parts: $l"; done
  # Dec 19 (Jake OK'd): FIRST eMMC WRITE TEST, only with bootarg gta8.emmcwrite=pad2 and only on the 6 MiB all-zero
  # "pad2" partition: check zeros, write 4 MiB random, drop caches, read back, compare sha256, set ro again.
  # Ubuntu Touch then compares the logged sha and writes the zeros back.
  if grep -q 'gta8.emmcwrite=pad2' /proc/cmdline; then
    W=""; for b in /sys/class/block/mmcblk0p*; do grep -q '^PARTNAME=pad2$' $b/uevent && W=$(basename $b); done
    SZ=$(cat /sys/class/block/$W/size 2>/dev/null)
    if [ -z "$W" ] || [ "$SZ" != 12288 ]; then log "emmcwrite: ABORT pad2 not found or size '$SZ' != 12288"
    elif ! cmp -s -n 6291456 /dev/$W /dev/zero; then log "emmcwrite: ABORT /dev/$W ($W) is not all zeros"
    else
      dd if=/dev/urandom of=/tmp/pat bs=1048576 count=4 2>/dev/null; P=$(sha256sum /tmp/pat | cut -c1-64)
      blockdev --setrw /dev/mmcblk0; blockdev --setrw /dev/$W; log "emmcwrite: (disk ro lifted only around this write; test 120: 7.3 refuses partition writes while the disk is ro)  /dev/$W pad2 zeros OK, writing 4 MiB pattern sha $P"
      t0=$(cut -d' ' -f1 /proc/uptime); dd if=/tmp/pat of=/dev/$W bs=1048576 count=4 conv=fsync 2>&1 | tail -3 | while read -r l; do log "emmcwrite: dd: $l"; done
      sync; blockdev --flushbufs /dev/$W; echo 3 > /proc/sys/vm/drop_caches; t1=$(cut -d' ' -f1 /proc/uptime)
      R=$(dd if=/dev/$W bs=1048576 count=4 2>/dev/null | sha256sum | cut -c1-64)
      T=$(dd if=/dev/$W bs=1048576 skip=4 count=2 2>/dev/null | sha256sum | cut -c1-64); Z=$(dd if=/dev/zero bs=1048576 count=2 2>/dev/null | sha256sum | cut -c1-64)
      blockdev --setro /dev/$W; blockdev --setro /dev/mmcblk0
      [ "$R" = "$P" ] && log "emmcwrite: READBACK MATCH ($t0 -> $t1 s)" || log "emmcwrite: READBACK MISMATCH got $R"
      [ "$T" = "$Z" ] && log "emmcwrite: tail 2 MiB still zeros" || log "emmcwrite: tail 2 MiB CHANGED"
      log "emmcwrite: ro again: $(cat /sys/class/block/$W/ro); other ro: $(cat /sys/class/block/mmcblk0/ro)/$(cat /sys/class/block/mmcblk0p37/ro)"
    fi
  fi ) &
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
# SND=1 amp probe (read-only): AW88266A id reg 0x00 should read 0x2013 (i2cget w = byte-swapped 0x1320)
[ -e /dev/i2c-3 ] && for a in 0x34 0x35 0x36 0x37; do log "amp $a id $(/bin/busybox i2cget -y 3 $a 0x00 w 2>&1)"; done
[ -e /dev/i2c-3 ] || log "amp probe: no /dev/i2c-3"
grep -q gta8-hall /proc/bus/input/devices && log "hall: $(grep -A4 gta8-hall /proc/bus/input/devices | grep -o "event[0-9]*")"
[ -d /proc/asound ] && log "sound: $(cat /proc/asound/cards 2>/dev/null | head -2 | tr -s " \n" " ") (usb audio driver: $(ls /sys/bus/usb/drivers 2>/dev/null | grep -c snd-usb-audio))"
[ -x /bin/bt-test.sh ] && { /bin/bt-test.sh & log "bt-test started"; }
# USB host test (bootarg gta8_musb.mode=host, USBHOST=1 build): no USB shell, so log everything to the kernel log
# (shows on screen via fbcon, and in last_kmsg after the restart). VBUS = PMIC ADC ch14 (mV), every 10 s.
if grep -q 'gta8_musb.mode=host' /proc/cmdline; then
  ( seen=" "; t=0
    while [ $t -lt $HOLD ]; do
      v=""; for a in /sys/bus/iio/devices/iio:device*; do [ -e $a/in_voltage14_input ] && v="$(cat $a/in_voltage14_input 2>/dev/null)"; [ -z "$v" ] && [ -e $a/in_voltage14_raw ] && v="raw $(cat $a/in_voltage14_raw 2>/dev/null)"; done
      d=""; for u in /sys/bus/usb/devices/[0-9]*; do [ -e $u/idVendor ] && d="$d $(basename $u)=$(cat $u/idVendor):$(cat $u/idProduct)"; done
      log "host t=${t}s vbus_adc14=$v chg=$(cat /sys/class/power_supply/sgm4154x-charger/status 2>/dev/null) usb:${d:- none}"
      for e in /dev/input/event*; do [ -e "$e" ] || continue; case "$seen" in *" $e "*) continue;; esac
        seen="$seen$e "; n=$(cat /sys/class/input/$(basename $e)/device/name 2>/dev/null)
        log "input $e: $n"
        case "$n" in *gpio-keys*|*Himax*) ;; *) ( hexdump -v -e '24/1 "%02x " "\n"' $e | while read -r l; do log "key $e $l"; done ) & ;; esac
      done
      sleep 10; t=$((t + 10))
    done ) &
  log "usb host monitor started"
fi

t=0
while [ $t -lt $HOLD ]; do
  sleep 30; t=$((t + 30))
  [ $t -eq 90 ] && for f in /sys/class/net/usb0/statistics/*; do v=$(cat $f); [ "$v" != 0 ] && log "stat $(basename $f)=$v"; done
  [ $t -eq 60 ] && log "leases: $(cat /var/udhcpd.leases 2>/dev/null | wc -c) bytes; arp: $(cat /proc/net/arp | tail -n +2 | tr '\n' ' ')"
  N=/sys/class/net/usb0/statistics
  log "net rx $(cat $N/rx_packets 2>/dev/null)/$(cat $N/rx_errors 2>/dev/null)err tx $(cat $N/tx_packets 2>/dev/null)/$(cat $N/tx_errors 2>/dev/null)err; irq $(grep -i musb /proc/interrupts | tr -s ' ' | cut -c1-80)"
  log "alive ${t}s; usb0 $(cat /sys/class/net/usb0/operstate 2>/dev/null); udc state $(cat /sys/class/udc/*/state 2>/dev/null)"
done
P=/sys/module/sgm41542_charger/parameters/gta8_otg_stop
[ -e $P ] && { echo 1 > $P; log "boost stop requested before restart"; sleep 1; }
log "reboot now"
sync; reboot -f &
sleep 15; log "reboot -f still not done after 15 s, using sysrq b"; echo b > /proc/sysrq-trigger
