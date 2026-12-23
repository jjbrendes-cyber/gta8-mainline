#!/bin/bash
# Package the kexec kernel for Odin's AP slot. Only boot.img; ramdisk/dtb/cmdline are the original
# UBports Sep 20 boot.img byte-for-byte, and the unsigned AVB hash footer is regenerated with the
# original's settings + salt. Also writes an UNDO tar with the untouched original boot.img.
set -e
W=~/code/kexec-build/bootimg; OUT=/path/to/gta8-port/flash
SW=/path/to/gta8-mainline/mainline/swap-kernel.py
AVB=~/code/ubports-build/downloads/avb/avbtool.py
SALT=46c54a087906c8b2dca85f728f764c0e37b9ad081ef06a896ed7e2abaa2ba1b9   # same as the original footer
footer() { python3 $AVB add_hash_footer --image "$1" --partition_size 67108864 --partition_name boot \
           --hash_algorithm sha256 --algorithm NONE --salt $SALT; }
cd $W
rm -f "$OUT/gta8-kexec-kernel-AP.tar"
python3 - <<'PY'
import struct
b=open('boot.img','rb').read(); ks=struct.unpack_from('<I',b,8)[0]
open('orig-kernel','wb').write(b[2048:2048+ks])
PY
# round-trip test: original kernel back in -> must equal the original except the 20-byte header id + the 32-byte AVB digest over it
python3 $SW boot.img orig-kernel rt.img; footer rt.img
N=$(cmp -l boot.img rt.img | awk '($1<577 || $1>596) && ($1<28262825 || $1>28262856)' | wc -l)
[ "$N" = 0 ] || { echo "ROUND-TRIP FAILED: $N bytes differ outside the id"; exit 1; }
echo "repacker round-trip: identical except header id + its AVB digest"
rm -rf new undo; mkdir -p new undo
python3 $SW boot.img ~/code/kexec-build/KERNEL_OBJ/arch/arm64/boot/Image new/boot.img; footer new/boot.img
python3 $AVB info_image --image new/boot.img | grep -E '^Image size|Original image size|Digest'
strings new/boot.img | grep -m1 '^Linux version' | cut -c1-60
cp boot.img undo/boot.img
(cd new && tar --format=ustar -cf $OUT/gta8-kexec-kernel-AP.tar boot.img)
(cd undo && tar --format=ustar -cf $OUT/gta8-UNDO-original-boot-AP.tar boot.img)
ls -la $OUT/gta8-kexec-kernel-AP.tar $OUT/gta8-UNDO-original-boot-AP.tar
sha256sum new/boot.img undo/boot.img
echo PACKAGE_OK
