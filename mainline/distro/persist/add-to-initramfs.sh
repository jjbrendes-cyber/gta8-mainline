#!/bin/bash
# add-to-initramfs.sh INITRAMFS_DIR DISTRO_DIR (WSL): what gta8.persist=1 needs, + /distro-files = current scripts
set -e
R=$1; D=$2; mkdir -p $R/persist $R/distro-files $R/bin
for f in gta8-mkdata.c make-template.py; do tr -d '\r' < $D/persist/$f > /tmp/$f; done
aarch64-linux-gnu-gcc -static -O2 -Wall -o $R/bin/gta8-mkdata /tmp/gta8-mkdata.c
python3 -I /tmp/make-template.py $R/persist/data-1-8g.tpl ${BIG:-8192}; python3 -I /tmp/make-template.py $R/persist/data-2-4g.tpl ${SMALL:-4096}
for f in etc/inittab etc/distro/boot.sh etc/distro/common.sh etc/distro/session.sh etc/distro/shutdown.sh etc/distro/status.sh etc/distro/usb-auto.sh etc/distro/heat-guard.sh usr/local/bin/wifi usr/local/bin/power-menu usr/local/bin/storage usr/local/bin/usb-mode etc/distro/cpu-speed.sh usr/local/bin/cpu-speed usr/local/bin/screen-off; do
  mkdir -p $R/distro-files/$(dirname $f); tr -d '\r' < $D/rootfs/$f > $R/distro-files/$f
  case $f in */inittab) chmod 644 $R/distro-files/$f;; *) chmod 755 $R/distro-files/$f;; esac
done
tr -d '\r' < $D/idle/gta8-idle.c > /tmp/gta8-idle.c; aarch64-linux-gnu-gcc -static -O2 -Wall -s -o $R/distro-files/usr/local/bin/gta8-idle /tmp/gta8-idle.c
# KODIR=<dir>: drivers built for exactly this kernel -> /lib/gta8/*.ko (nothing loads them unless switched on)
if [ -n "$KODIR" ]; then mkdir -p $R/distro-files/lib/gta8; cp $KODIR/*.ko $R/distro-files/lib/gta8/; chmod 644 $R/distro-files/lib/gta8/*.ko; echo "KODIR: $(ls $R/distro-files/lib/gta8 | tr '\n' ' ')"; fi
echo PERSIST_ADDED $(du -sk $R/persist | cut -f1) kB
