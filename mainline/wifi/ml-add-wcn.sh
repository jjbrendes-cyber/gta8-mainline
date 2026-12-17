#!/bin/bash
# Mainline: Wi-Fi milestone 2 - minimal Unisoc WCN (marlin3) SDIO CP2 boot, built in (drivers/misc/unisoc-wcn) - see wifi/MILESTONE2.md.
# Undo: cd ~/code/mainline && rm -rf drivers/misc/unisoc-wcn && sed -i '/unisoc-wcn/d' drivers/misc/Makefile
set -e
G=/path/to/gta8-mainline/mainline/wifi
cd ~/code/mainline
mkdir -p drivers/misc/unisoc-wcn
for f in wcn.h wcn_sdio.c wcn_boot.c Makefile; do
	tr -d '\r' < $G/unisoc-wcn/$f > drivers/misc/unisoc-wcn/$f
done
grep -q 'unisoc-wcn/' drivers/misc/Makefile || echo 'obj-y += unisoc-wcn/' >> drivers/misc/Makefile
echo WCN_ADDED
