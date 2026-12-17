#!/bin/bash
# Compile-check gta8-gpu.c in ~/code/mainline, then restore the tree exactly.
set -u
M=~/code/mainline
SRC=/path/to/gta8-mainline/mainline/gpu/gta8-gpu.c
cd $M || exit 1
git status --short > /tmp/gta8gpu-status-before
cp drivers/misc/Makefile /tmp/gta8gpu-Makefile.bak
cp $SRC drivers/misc/gta8-gpu.c
echo 'obj-y += gta8-gpu.o' >> drivers/misc/Makefile
make -C $M ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- W=1 drivers/misc/gta8-gpu.o 2>&1 | tail -25
echo "RC=${PIPESTATUS[0]}"
ls -l drivers/misc/gta8-gpu.o 2>&1
cp /tmp/gta8gpu-Makefile.bak drivers/misc/Makefile
rm -f drivers/misc/gta8-gpu.c drivers/misc/gta8-gpu.o drivers/misc/.gta8-gpu.o.cmd drivers/misc/.gta8-gpu.o.d
git status --short > /tmp/gta8gpu-status-after
diff /tmp/gta8gpu-status-before /tmp/gta8gpu-status-after && echo TREE_RESTORED_IDENTICAL
