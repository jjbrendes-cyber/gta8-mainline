#!/bin/bash
# Compile check of unisoc-wcn + datachan patch in a SCRATCH copy (git archive HEAD -> /tmp/ml-dc);
# ~/code/mainline is only read (HEAD + .config). Usage: datachan-compile-scratch.sh [--fresh]
G=/path/to/gta8-mainline/mainline/wifi
T=/tmp/ml-dc
export ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu-
if [ "$1" = "--fresh" ] || [ ! -f $T/Makefile ]; then
	rm -rf $T; mkdir -p $T
	git -C ~/code/mainline archive HEAD | tar -x -C $T
fi
cp ~/code/mainline/.config $T/.config
cd $T
# = wifi/ml-add-wcn.sh, but into $T
rm -rf drivers/misc/unisoc-wcn; mkdir -p drivers/misc/unisoc-wcn
for f in wcn.h wcn_sdio.c wcn_boot.c Makefile; do tr -d '\r' < $G/unisoc-wcn/$f > drivers/misc/unisoc-wcn/$f; done
grep -q 'unisoc-wcn/' drivers/misc/Makefile || echo 'obj-y += unisoc-wcn/' >> drivers/misc/Makefile
tr -d '\r' < $G/datachan/ml-add-datachan.sh | ML=$T bash
tr -d '\r' < $G/datachan/ml-add-datachan.sh | ML=$T bash	# idempotency check -> DATACHAN_ALREADY
scripts/config --set-str INITRAMFS_SOURCE ""
make -s olddefconfig
make -j8 W=1 drivers/misc/unisoc-wcn/ > /tmp/dc-scratch.log 2>&1
echo "MAKE_RC=$?"
grep -E 'warning:|error:' /tmp/dc-scratch.log | head -40
echo "WARNINGS=$(grep -c 'warning:' /tmp/dc-scratch.log) ERRORS=$(grep -c 'error:' /tmp/dc-scratch.log)"
ls -la drivers/misc/unisoc-wcn/*.o 2>/dev/null
