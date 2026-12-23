#!/bin/bash
# PC rehearsal of gta8.persist=1 in qemu (reuses test-qemu.sh's kernel/initramfs dir ~/code/ml-distro/qemu).
#   prep            build initramfs + disk      run NAME SECONDS [kill]   one start with the qtest script on stdin
#   check           full fsck (read-only) of userdata and of the data file inside it
set -euo pipefail
W=~/code/ml-distro; Q=$W/qemu; T=${TD:-$W/qpersist}; HT=$W/hosttools
D=/path/to/gta8-mainline/mainline/distro
mkdir -p $T; cd $T
case "$1" in
prep)
  rm -rf ird; cp -a $Q/ird ird; tr -d '\r' < $D/switch-to-alpine.sh > ird/bin/switch-to-alpine.sh
  tr -d '\r' < $D/persist/add-to-initramfs.sh > add.sh; BIG=${BIG:-512} SMALL=${SMALL:-256} bash add.sh $PWD/ird $D
  echo '::once:/bin/sh /etc/distro/qtest.sh' >> ird/distro-files/etc/inittab
  rm -rf ud; mkdir -p ud/user-data/phablet; cp $W/alpine.sqfs ud/user-data/phablet/; echo ubuntu-file > ud/user-data/phablet/keep.txt
  rm -f ud.ext4 disk.img; mke2fs -q -t ext4 -O ^orphan_file,^metadata_csum_seed -L userdata -d ud ud.ext4 ${UD:-3400}M
  truncate -s $(( ${UD:-3400} + 20 ))M disk.img; sgdisk -o -n 1:2048:+8M -c 1:boot -n 2:20480:0 -c 2:userdata disk.img > /dev/null
  dd if=ud.ext4 of=disk.img bs=1M seek=10 conv=notrunc,sparse status=none; rm ud.ext4; echo PREP_OK ;;
run)
  N=$2; S=$3; cat > ird/distro-files/etc/distro/qtest.sh; (cd ird && find . | cpio -o -H newc --quiet) | gzip -1 > i-$N.gz; rm -f $N.log
  timeout -s KILL $S env QEMU_MODULE_DIR=$HT/usr/lib/qemu $HT/lib/ld-musl-x86_64.so.1 --library-path $HT/lib:$HT/usr/lib $HT/usr/bin/qemu-system-aarch64 \
    -L $HT/usr/share/qemu -M virt -cpu max -smp 4 -m 1536 -accel tcg,thread=multi -no-reboot -kernel $Q/kroot/boot/vmlinuz-virt -initrd i-$N.gz \
    -append "console=ttyAMA0 loglevel=6 printk.devkmsg=on gta8.distro=alpine gta8.persist=1 gta8.hold=0 rdinit=/init" \
    -drive file=disk.img,format=raw,if=none,id=d0,cache=writeback -device virtio-blk-pci,drive=d0 -display none -serial file:$N.log -monitor none \
    && echo "qemu ended by itself" || echo "qemu killed/failed rc=$?"
  grep -aE "persist|QT:|mkdata|saving files|start OK|shutdown|updated|FALLBACK|panic|I/O error|EXT4-fs (error|warning)|power|Restarting" $N.log | sed 's/^\[ *//' | cut -c1-190 | head -${LINES_:-45} ;;
check)
  dd if=disk.img of=p.ext4 bs=1M skip=10 count=${UD:-3400} conv=sparse status=none
  e2fsck -fn p.ext4 2>&1 | tail -4; echo "userdata fsck rc=${PIPESTATUS[0]}"; dumpe2fs -h p.ext4 2>/dev/null | grep -E "features|state"
  rm -f in.img; debugfs -R "dump user-data/phablet/gta8-data.img in.img" p.ext4 2>/dev/null; [ -s in.img ] && { e2fsck -fn in.img 2>&1 | tail -3; echo "data fsck rc=${PIPESTATUS[0]}"; dumpe2fs -h in.img 2>/dev/null | grep -E "features|state"; }; rm -f p.ext4 in.img ;;
esac
