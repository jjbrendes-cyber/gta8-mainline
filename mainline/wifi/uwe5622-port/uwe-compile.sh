#!/bin/bash
# Compile check for the uwe5622 port (drivers/net/wireless/uwe5622) against ~/code/mainline.
# Usage: uwe-compile.sh [--keep]   (default: undo everything afterwards and verify git status + .config)
# Expects ml-add-uwe5622.sh to have been run (or runs it if the dir is missing).
P=/path/to/gta8-mainline/mainline/wifi/uwe5622-port
cd ~/code/mainline
git status --short > /tmp/uwe-before.txt
cp .config /tmp/uwe-config-orig
[ -d drivers/net/wireless/uwe5622 ] || tr -d '\r' < $P/ml-add-uwe5622.sh | bash
S=scripts/config
$S -e WLAN -e SPARD_WLAN_SUPPORT -e GTA8_WIFI_DEVICE_UWE5622 -e WCN_BSP_DRIVER_BUILDIN \
   -e WLAN_UWE5622 -e TTY_OVERY_SDIO -e TTY_OVERY_SDIO_BT_VENDOR_INIT -e BT
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- -s olddefconfig
grep -E '^CONFIG_(WLAN|SPARD_WLAN_SUPPORT|GTA8_WIFI_DEVICE_UWE5622|WCN_BSP_DRIVER_BUILDIN|WLAN_UWE5622|TTY_OVERY_SDIO.*|CFG80211|BT|MODULES)=' .config
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- -j8 drivers/net/wireless/uwe5622/ > /tmp/uwe-make.log 2>&1
RC=$?
echo "MAKE_RC=$RC"
grep -E 'warning:|error:' /tmp/uwe-make.log | sed 's#.*/uwe5622/##' | sort | uniq -c | sort -rn | head -60
grep -c 'warning:' /tmp/uwe-make.log | sed 's/^/WARNINGS=/'
grep -c 'error:' /tmp/uwe-make.log | sed 's/^/ERRORS=/'
ls -la drivers/net/wireless/uwe5622/*/built-in.a 2>/dev/null
[ "$1" = "--keep" ] && exit $RC
# undo
rm -rf drivers/net/wireless/uwe5622
sed -i '/uwe5622/d' drivers/net/wireless/Makefile drivers/net/wireless/Kconfig
cp /tmp/uwe-config-orig .config
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- -s syncconfig   # resync include/config/auto.conf + autoconf.h
cmp -s .config /tmp/uwe-config-orig && echo CONFIG_RESTORED
git status --short > /tmp/uwe-after.txt
diff /tmp/uwe-before.txt /tmp/uwe-after.txt && echo STATUS_UNCHANGED
exit $RC
