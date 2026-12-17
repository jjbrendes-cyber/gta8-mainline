#!/bin/bash
# PC test of the whole path in qemu-system-aarch64 (from build-distro.sh's hosttools, nothing installed):
#  generic Alpine linux-virt kernel + a test initramfs that holds the TABLET's busybox and the real
#  switch-to-alpine.sh  ->  finds a GPT partition named "userdata" (ext4 with user-data/phablet/alpine.sqfs),
#  mounts it ro,noload, overlays, switch_root  ->  Alpine boot.sh/session.sh  ->  sway on virtio-gpu.
# Output: ~/code/ml-distro/qemu/{serial.log,screen.png}. Run after build-distro.sh:
#   tr -d '\r' < test-qemu.sh | wsl -d gta8-build -- bash -s
# Env: WAIT=seconds to wait for the compositor (default 420), WM=sway|weston, ROT=0|90.
set -euo pipefail
ALP=${ALP:-v3.25}; WAIT=${WAIT:-420}; WM=${WM:-sway}; ROT=${ROT:-0}
W=~/code/ml-distro; Q=$W/qemu; BS=$W/bootstrap; HT=$W/hosttools
WIN=/path/to/gta8-mainline/mainline/distro
BB=~/code/bb-arm64/root/usr/bin/busybox          # the busybox that is in the tablet's initramfs
APK=$BS/ex/sbin/apk.static
[ -s $W/alpine.sqfs ] || { echo "run build-distro.sh first"; exit 1; }
mkdir -p $Q; cd $Q

# 1. kernel: Alpine linux-virt (aarch64), signature-checked by apk
if [ ! -d kroot/boot ]; then
  rm -rf kroot; mkdir -p kroot/etc/apk; cp -r $BS/keys kroot/etc/apk/keys
  mkdir -p $W/apkcache-aarch64
  $APK --root kroot --arch aarch64 --usermode --no-scripts --cache-dir $W/apkcache-aarch64 --keys-dir $BS/keys \
       --repositories-file $BS/repositories --initdb add linux-virt >/dev/null
fi
KV=$(ls kroot/lib/modules | head -n1); KI=vmlinuz-virt
echo "kernel $KV"

# 2. test initramfs: tablet busybox + switch-to-alpine.sh + the virtio/fs modules this generic kernel needs
rm -rf ird; mkdir -p ird/bin ird/dev ird/proc ird/sys ird/lib/mod
cp $BB ird/bin/busybox
tr -d '\r' < $WIN/switch-to-alpine.sh > ird/bin/switch-to-alpine.sh
python3 -I - kroot/lib/modules/$KV ird/lib/mod <<'PY'
import os, sys, gzip, lzma, subprocess
md, out = sys.argv[1], sys.argv[2]
want = ['virtio_pci', 'virtio_blk', 'virtio_gpu', 'virtio_input', 'virtio_net', 'evdev', 'ext4', 'squashfs',
        'overlay', 'loop', 'configfs', 'efi_partition', 'af_packet']
builtin = {os.path.basename(l.strip()).split('.')[0].replace('-', '_') for l in open(os.path.join(md, 'modules.builtin'))}
dep = {}
for l in open(os.path.join(md, 'modules.dep')):
    k, v = l.split(':', 1)
    dep[os.path.basename(k).split('.')[0].replace('-', '_')] = (k, v.split())
order = []
def add(n):
    if n in builtin or n in [o[0] for o in order]: return
    if n not in dep: print('  (not found as module, assuming built-in):', n); return
    path, deps = dep[n]
    for d in deps: add(os.path.basename(d).split('.')[0].replace('-', '_'))
    order.append((n, path))
for n in want: add(n)
with open(os.path.join(out, 'order'), 'w') as f:
    for n, p in order:
        src = os.path.join(md, p); data = open(src, 'rb').read()
        if p.endswith('.gz'): data = gzip.decompress(data)
        elif p.endswith('.xz'): data = lzma.decompress(data)
        elif p.endswith('.zst'): data = subprocess.run(['zstd', '-dc', src], capture_output=True, check=True).stdout
        open(os.path.join(out, n + '.ko'), 'wb').write(data); f.write(n + '\n')
print('  modules:', ' '.join(n for n, _ in order))
PY
cat > ird/init <<'EOF'
#!/bin/busybox sh
# qemu test init: same first steps as mlinit/init.sh, then the real switch-to-alpine.sh
/bin/busybox mkdir -p /bin /sbin /usr/bin /usr/sbin /proc /sys /dev /tmp
/bin/busybox --install -s
mount -t devtmpfs dev /dev; mount -t proc proc /proc; mount -t sysfs sys /sys
mount -t configfs none /sys/kernel/config 2>/dev/null
mkdir -p /dev/pts; mount -t devpts devpts /dev/pts
for m in $(cat /lib/mod/order); do insmod /lib/mod/$m.ko 2>/dev/null || echo "insmod $m failed"; done
mount -t configfs none /sys/kernel/config 2>/dev/null
echo "gta8-ml: qemu test init, modules loaded" > /dev/kmsg
[ -f /bin/switch-to-alpine.sh ] && . /bin/switch-to-alpine.sh
echo "TEST: FALLBACK - still in the initramfs" > /dev/kmsg
sleep 5; poweroff -f
EOF
chmod 755 ird/init ird/bin/busybox
(cd ird && find . | cpio -o -H newc --quiet) | gzip -1 > initrd.gz

# 3. disk: GPT with one partition named "userdata", ext4 holding user-data/phablet/alpine.sqfs (like the tablet)
SZ=$(( $(stat -c %s $W/alpine.sqfs) / 1048576 + 64 ))
rm -rf udstage; mkdir -p udstage/user-data/phablet; ln $W/alpine.sqfs udstage/user-data/phablet/alpine.sqfs 2>/dev/null || cp $W/alpine.sqfs udstage/user-data/phablet/
rm -f ud.ext4 disk.img
mke2fs -q -t ext4 -L userdata -d udstage ud.ext4 ${SZ}M
truncate -s $(( SZ + 2 ))M disk.img
sgdisk -o -n 1:2048:0 -c 1:userdata disk.img >/dev/null; sgdisk -p disk.img | tail -n 1
dd if=ud.ext4 of=disk.img bs=1M seek=1 conv=notrunc status=none

# 4. boot it
QS="$HT/usr/bin/qemu-system-aarch64"
run_qemu() { QEMU_MODULE_DIR=$HT/usr/lib/qemu "$HT/lib/ld-musl-x86_64.so.1" --library-path "$HT/lib:$HT/usr/lib" "$QS" "$@"; }
rm -f serial.log mon.sock screen.ppm screen.png
run_qemu -L $HT/usr/share/qemu -M virt -cpu max -smp 4 -m 2048 -accel tcg,thread=multi \
  -kernel kroot/boot/$KI -initrd initrd.gz \
  -append "console=ttyAMA0 loglevel=6 gta8.distro=alpine gta8.distro_test=1 gta8.hold=0 gta8.wm=$WM gta8.rotate=$ROT rdinit=/init" \
  -drive file=disk.img,format=raw,if=none,id=d0,readonly=on -device virtio-blk-pci,drive=d0 \
  -device virtio-gpu-pci,xres=600,yres=960 -device virtio-keyboard-pci -device virtio-tablet-pci \
  -netdev user,id=n0,hostfwd=tcp:127.0.0.1:2222-:22 -device virtio-net-pci,netdev=n0,romfile= \
  -display none -serial file:serial.log -monitor unix:mon.sock,server,nowait &
QP=$!
mon() { python3 -I -c 'import socket,sys,time; s=socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); time.sleep(0.3); s.recv(4096); s.send((sys.argv[2]+"\n").encode()); time.sleep(2); s.close()' mon.sock "$1"; }
t=0; up=""
while [ $t -lt $WAIT ]; do
  sleep 10; t=$((t+10))
  kill -0 $QP 2>/dev/null || { echo "qemu exited"; break; }
  grep -q "TEST: FALLBACK" serial.log && { echo "switch FAILED (fallback)"; break; }
  if grep -qE "distro: (sway|weston) up" serial.log; then up=1; sleep 30; break; fi
done
echo "== after ${t}s"
grep -E "distro:|TEST:|Kernel panic|insmod .* failed" serial.log | sed 's/^\[[ 0-9.]*\] //' | head -n 80 || true
if kill -0 $QP 2>/dev/null; then
  B=$(timeout 5 bash -c 'exec 3<>/dev/tcp/127.0.0.1/2222; head -c 40 <&3' 2>/dev/null | tr -d '\r\n' || true)
  echo "ssh banner via hostfwd: ${B:-none}"
  mon "screendump $Q/screen.ppm" || true
  sleep 2; mon "quit" || true
fi
wait $QP 2>/dev/null || true
if [ -s screen.ppm ]; then
  python3 -I - screen.ppm screen.png <<'PY'
import sys, zlib, struct
d = open(sys.argv[1], 'rb').read()
parts = d.split(b'\n', 3); w, h = map(int, parts[1].split()); px = parts[3]
raw = b''.join(b'\0' + px[y*w*3:(y+1)*w*3] for y in range(h))
def ch(t, b): return struct.pack('>I', len(b)) + t + b + struct.pack('>I', zlib.crc32(t + b) & 0xffffffff)
open(sys.argv[2], 'wb').write(b'\x89PNG\r\n\x1a\n' + ch(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 2, 0, 0, 0)) + ch(b'IDAT', zlib.compress(raw)) + ch(b'IEND', b''))
print('screen.png', w, 'x', h)
PY
fi
[ -n "$up" ] && echo QEMU_TEST_COMPOSITOR_UP || echo QEMU_TEST_NO_COMPOSITOR
