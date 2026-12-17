#!/bin/bash
# Mainline Wi-Fi milestone 3: Armbian uwe5622 (unisocwcn + unisocwifi/sprdwl + tty-sdio) for the Galaxy Tab A8,
# copied pristine from ~/code/dl/uwe5622 (@5c07ece4) into drivers/net/wireless/uwe5622, then patches/*.patch.
# Idempotent (re-copies + re-patches every run). NOT hooked into ml-build.sh. See NOTES.md.
# Config to use it (ml-build.sh currently does -d WLAN -d BT, so change that there when switching):
#   scripts/config -e WLAN -e SPARD_WLAN_SUPPORT -e GTA8_WIFI_DEVICE_UWE5622 -e WCN_BSP_DRIVER_BUILDIN -e WLAN_UWE5622 [-e BT -e TTY_OVERY_SDIO]
# and do NOT build our drivers/misc/unisoc-wcn at the same time (both bind SDIO 0000:0000) - see NOTES.md "Switching".
# Undo: cd ~/code/mainline && rm -rf drivers/net/wireless/uwe5622 && sed -i '/uwe5622/d' drivers/net/wireless/Makefile drivers/net/wireless/Kconfig
set -e
P=/path/to/gta8-mainline/mainline/wifi/uwe5622-port
SRC=~/code/dl/uwe5622
cd "${ML:-$HOME/code/mainline}"	# ML=<other tree> for a scratch copy
D=drivers/net/wireless/uwe5622
[ -f $SRC/unisocwcn/platform/wcn_boot.c ] || { echo "missing $SRC"; exit 1; }
rm -rf $D
mkdir -p $D
cp -R $SRC/{tty-sdio,unisocwcn,unisocwifi,Kconfig,Makefile} $D/
for p in $P/patches/*.patch; do
	tr -d '\r' < $p | patch -p1 -d $D --no-backup-if-mismatch -s -f || { echo "PATCH FAILED: $p"; exit 1; }
done
# built-in link clash with arm64 lib/csum.c (do_csum is global in tx_msg.c)
sed -i 's/\bdo_csum\b/sprdwl_do_csum/g' $D/unisocwifi/tx_msg.c
grep -q 'uwe5622/' drivers/net/wireless/Makefile || echo 'obj-$(CONFIG_SPARD_WLAN_SUPPORT) += uwe5622/' >> drivers/net/wireless/Makefile
grep -q 'uwe5622/Kconfig' drivers/net/wireless/Kconfig || \
	sed -i '/source "drivers\/net\/wireless\/ti\/Kconfig"/a source "drivers/net/wireless/uwe5622/Kconfig"' drivers/net/wireless/Kconfig
if grep -q 'unisoc-wcn/' drivers/misc/Makefile 2>/dev/null; then
	echo "WARNING: our drivers/misc/unisoc-wcn is also built in - it will grab the SDIO card first. Build only one (NOTES.md)."
fi
echo UWE5622_ADDED
