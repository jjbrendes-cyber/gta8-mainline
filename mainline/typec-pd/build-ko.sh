#!/bin/bash
# Build gta8-pd.ko against the kernel that ml-build.sh built last, WITHOUT touching ~/code/mainline:
# copies the tree to ~/code/mainline-pd (about 4 GB, later runs only the differences) and builds there with 4 jobs.
# Run: MSYS_NO_PATHCONV=1 wsl -d gta8-build -- bash -s < build-ko.sh
# Waits for a running ml-build.sh (same lock file), so the copy is never half of two builds.
# The .ko only fits an image with the same config and version string (no MODVERSIONS = no other check!): rebuild it after
# every new image.
set -e
G=${G:-/path/to/gta8-mainline/mainline}
OUT=${OUT:-$HOME/code/mainline-pd-out}
T=$HOME/code/mainline-pd
mkdir -p "$T" "$OUT"
flock /tmp/ml-build.lock rsync -a --delete --exclude /.git "$HOME/code/mainline/" "$T/"
export ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu-
cd "$T"
cat include/config/kernel.release > /tmp/pd-rel.txt
TREE=$T G=$G PDBUILD=m bash "$G/typec-pd/ml-add-pd.sh"
make -s -j4 KERNELRELEASE="$(cat /tmp/pd-rel.txt)" modules_prepare
cp vmlinux.symvers Module.symvers
make -s -j4 KERNELRELEASE="$(cat /tmp/pd-rel.txt)" W=1 drivers/usb/typec/tcpm/gta8-pd.ko
cp drivers/usb/typec/tcpm/gta8-pd.ko "$OUT/"
modinfo "$OUT/gta8-pd.ko" | grep -E "vermagic|depends|parm"
ls -l "$OUT/gta8-pd.ko"
echo PD_KO_OK
