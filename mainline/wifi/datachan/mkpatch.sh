#!/bin/bash
# Regenerate patches/0001-unisoc-wcn-datachan.patch from a pristine copy ($1, = wifi/unisoc-wcn files)
# and a modified copy ($2). Paths in the patch: a/drivers/misc/unisoc-wcn/<file> (apply with -p1 at the tree root).
set -e
O=$1; N=$2
D=/path/to/gta8-mainline/mainline/wifi/datachan
T=$(mktemp -d)
mkdir -p $T/a/drivers/misc/unisoc-wcn $T/b/drivers/misc/unisoc-wcn
for f in "$O"/*; do tr -d '\r' < "$f" > $T/a/drivers/misc/unisoc-wcn/$(basename "$f"); done
for f in "$N"/*; do tr -d '\r' < "$f" > $T/b/drivers/misc/unisoc-wcn/$(basename "$f"); done
cd $T
diff -ruN a b > $D/patches/0001-unisoc-wcn-datachan.patch || true
rm -rf $T
grep -c '^+++ ' $D/patches/0001-unisoc-wcn-datachan.patch | sed 's/^/files in patch: /'
