#!/bin/bash
# Tablet side (root): jump.sh N SHA256 "label" -> kexec into ~/kexec-work/Image-testN (RAM only, nothing written to boot partitions).
set -e
N=$1; SHA=$2; LABEL=$3
W=/home/phablet/kexec-work; K=/home/phablet/opt/kexec-tools/sbin/kexec
[ "$(sha256sum $W/Image-test$N | cut -d' ' -f1)" = "$SHA" ] || { echo "ABORT: image sha"; exit 1; }
# mainline tests: touch $W/no-initrd-testN (kernel has its own built-in initramfs) and $W/keep-pmic-wdt-testN
INITRD="--initrd=$W/ramdisk.img"; [ -f $W/no-initrd-test$N ] && INITRD=""
[ -z "$INITRD" ] || [ "$(sha256sum $W/ramdisk.img | cut -d' ' -f1)" = da1073d025e3ffca88b70463841509260e364771ce0733ed76a0b6eaf7eedc8e ] || { echo "ABORT: ramdisk sha"; exit 1; }
DTBARG=""; [ -f $W/dtb-test$N.dtb ] && DTBARG="--dtb=$W/dtb-test$N.dtb"
$K -l $W/Image-test$N $INITRD $DTBARG 2>/dev/null
echo "loaded with ${DTBARG:-live fdt} ${INITRD:-no external initrd}"
[ "$(cat /sys/kernel/kexec_loaded)" = 1 ] || { echo "ABORT: not loaded"; exit 1; }
cat /proc/sys/kernel/random/boot_id > $W/bootid-before-test$N
# test 22+: tell the PM_SYS co-processor to stop the PMIC watchdog reset before jumping (the jumped kernel
# can't reach PM_SYS, so the PMIC used to reset it at 160-480 s). The next normal boot re-arms it
# (gta8-pmic-wdt sends "watchdog on"). Hang safety in the jumped kernel = AP watchdog + gta8_kexec_wdt_secs timer.
if [ -f $W/keep-pmic-wdt-test$N ]; then echo "PMIC wdt: left ON (safety net)"; elif timeout 5 sh -c "printf 'watchdog rstoff\0' > /dev/sctl_pm" 2>/dev/null; then echo "PMIC wdt: rstoff sent"; else echo "PMIC wdt: rstoff NOT sent"; fi
echo "- $(date '+%Y-%m-%d %H:%M') desktop Claude: kexec test $N ($LABEL) - RAM-only jump, nothing flashed. Undo: none needed (any reboot = normal kernel). If hung: hold Power+VolDown ~7 s." >> /home/phablet/CHANGELOG.md
systemd-run --unit=kexec-test$N --on-active=5s /bin/systemctl kexec
echo KEXEC_SCHEDULED
