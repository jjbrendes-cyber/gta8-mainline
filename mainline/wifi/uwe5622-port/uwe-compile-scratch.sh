#!/bin/bash
# Compile check of the uwe5622 port in a SCRATCH copy of the mainline tree (git archive HEAD -> /tmp/ml-uwe),
# so ~/code/mainline is only read (HEAD + .config), never written. Note: uncommitted mainline changes are not in
# the copy (fine for this driver). Usage: uwe-compile-scratch.sh [--fresh]
P=/path/to/gta8-mainline/mainline/wifi/uwe5622-port
T=${T:-/tmp/ml-uwe}	# T=~/ml-uwe if WSL restarts wipe /tmp
export ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu-
if [ "$1" = "--fresh" ] || [ ! -f $T/Makefile ]; then
	rm -rf $T; mkdir -p $T
	git -C ~/code/mainline archive HEAD | tar -x -C $T
fi
cp ~/code/mainline/.config $T/.config
tr -d '\r' < $P/ml-add-uwe5622.sh | ML=$T bash
cd $T
scripts/config -e WLAN -e SPARD_WLAN_SUPPORT -e GTA8_WIFI_DEVICE_UWE5622 -e WCN_BSP_DRIVER_BUILDIN \
   -e WLAN_UWE5622 -e TTY_OVERY_SDIO -e TTY_OVERY_SDIO_BT_VENDOR_INIT -e BT --set-str INITRAMFS_SOURCE ""
make -s olddefconfig
make -j8 W=1 drivers/net/wireless/uwe5622/ > /tmp/uwe-scratch.log 2>&1
echo "MAKE_RC=$?"
grep -E 'warning:|error:' /tmp/uwe-scratch.log | grep -E 'gta8|uwe5622' | grep -E 'gta8_board|wl_core|wcn_boot|sdiohal_main|error' | sed 's#.*/uwe5622/##' | head -40
echo "warnings total (W=1, whole vendor tree): $(grep -c 'warning:' /tmp/uwe-scratch.log)"
grep -c 'error:' /tmp/uwe-scratch.log | sed 's/^/ERRORS=/'
# test 68 check: one board flavor only, no RK/AW flags in the bsp objects
grep -E '^CONFIG_(RK_WIFI_DEVICE_UWE562[12]|AW_WIFI_DEVICE_UWE5622|AW_BIND_VERIFY|GTA8_WIFI_DEVICE_UWE5622)=' .config | sed 's/^/FLAVOR: /'
echo "BSP_FLAGS: $(tr ' ' '\n' < drivers/net/wireless/uwe5622/unisocwcn/platform/.wcn_boot.o.cmd | grep -oE '^-DCONFIG_(WCN_PARSE_DTS|RK_BOARD|AW_BOARD|SDIO_INBAND_INT|CHECK_DRIVER_BY_CHIPID|BT_WAKE_HOST_EN|WL_WAKE_HOST_EN|MEM_PD|SDIO_RX_ADMA_MODE)' | sort -u | tr '\n' ' ')"
