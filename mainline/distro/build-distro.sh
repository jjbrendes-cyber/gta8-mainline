#!/bin/bash
# Build an Alpine Linux aarch64 rootfs with a small touch desktop (sway + foot + wvkbd, weston fallback)
# for the Tab A8 mainline kernel, and pack it as ~/code/ml-distro/alpine.sqfs.
# Run in WSL (gta8-build) as the normal user. No root, no system packages, no tablet access.
#   tr -d '\r' < build-distro.sh | wsl -d gta8-build -- bash -s
# Env: ALP=v3.25  COMP=gzip|xz|zstd (gzip works with the current mainline .config; xz/zstd need
#      CONFIG_SQUASHFS_XZ / CONFIG_SQUASHFS_ZSTD)
set -euo pipefail
ALP=${ALP:-v3.25}
COMP=${COMP:-gzip}
MIRROR=https://dl-cdn.alpinelinux.org/alpine
W=~/code/ml-distro
ROOT=$W/root
BS=$W/bootstrap
HT=$W/hosttools            # x86_64 Alpine tree with qemu-aarch64 (+ qemu-system-aarch64 for tests)
WIN=/path/to/gta8-mainline/mainline/distro
PUB=~/.ssh/gta8_ed25519.pub   # public key only
mkdir -p "$BS" "$W"
cd "$BS"

# 1. bootstrap apk.static (x86_64) + alpine-keys, then re-fetch both through apk with the keys and compare
curl -fsSL "$MIRROR/$ALP/main/x86_64/APKINDEX.tar.gz" -o idx.tgz
tar -xzOf idx.tgz APKINDEX > APKINDEX.x86_64
ver() { awk -v p="$2" '$0=="P:"p{f=1} f&&/^V:/{print substr($0,3); exit}' APKINDEX.$1; }
AT=apk-tools-static-$(ver x86_64 apk-tools-static).apk
AK=alpine-keys-$(ver x86_64 alpine-keys).apk
for f in $AT $AK; do [ -f "$f" ] || curl -fsSLO "$MIRROR/$ALP/main/x86_64/$f"; done
rm -rf ex keys; mkdir -p ex keys
tar -xzf "$AT" -C ex 2>/dev/null || true
tar -xzf "$AK" -C ex 2>/dev/null || true
cp ex/usr/share/apk/keys/*.pub keys/ 2>/dev/null || cp ex/etc/apk/keys/*.pub keys/
APK=$BS/ex/sbin/apk.static
$APK --version
rm -rf vfy; mkdir vfy
$APK --keys-dir "$BS/keys" --arch x86_64 -X "$MIRROR/$ALP/main" --no-cache fetch -o vfy apk-tools-static alpine-keys
for f in $AT $AK; do cmp "$f" "vfy/$f" && echo "verified $f"; done
printf '%s\n' "$MIRROR/$ALP/main" "$MIRROR/$ALP/community" > "$BS/repositories"
apkr() { local r=$1 a=$2; shift 2
  mkdir -p "$W/apkcache-$a"
  $APK --root "$r" --arch "$a" --usermode --no-scripts --cache-dir "$W/apkcache-$a" --keys-dir "$BS/keys" \
       --repositories-file "$BS/repositories" "$@"; }
newroot() { rm -rf "$1"; mkdir -p "$1/etc/apk"; cp -r "$BS/keys" "$1/etc/apk/keys"; cp "$BS/repositories" "$1/etc/apk/"; }

# 2. host tools (x86_64): qemu-aarch64 (static) to run target binaries for post-install steps,
#    qemu-system-aarch64 for the PC boot test (test-qemu.sh). Kept outside the system, nothing installed.
if [ ! -x "$HT/usr/bin/qemu-aarch64" ] || [ ! -x "$HT/usr/bin/qemu-system-aarch64" ] || ! ls "$HT"/usr/lib/qemu/hw-display-virtio-gpu-pci.so >/dev/null 2>&1; then
  newroot "$HT"
  apkr "$HT" x86_64 --initdb add qemu-aarch64 qemu-system-aarch64 qemu-hw-display-virtio-gpu qemu-hw-display-virtio-gpu-pci >/dev/null
fi
QA="$HT/usr/bin/qemu-aarch64"
file "$QA" | grep -q 'static' || echo "WARN: qemu-aarch64 not static"
run() { "$QA" -L "$ROOT" "$@"; }   # run an aarch64 binary of the target tree

# 3. target tree (signatures checked by apk against the Alpine keys; scripts not run, see step 4)
PKGS="alpine-base busybox-extras dropbear dropbear-scp openssh-sftp-server doas
 eudev seatd libinput xkeyboard-config
 sway swaybg foot wvkbd font-dejavu
 weston weston-backend-drm weston-shell-desktop weston-terminal weston-clients
 mesa-dri-gallium mesa-egl mesa-gbm mesa-gles
 iw wireless-regdb wpa_supplicant
 dbus bluez bluez-alsa bluez-alsa-utils alsa-utils
 evtest drm_info kexec-tools"
if [ "${REUSE:-0}" = 1 ] && [ -f "$ROOT/lib/apk/db/installed" ]; then echo "REUSE=1: keeping $ROOT"; else
newroot "$ROOT"
apkr "$ROOT" aarch64 --initdb add $PKGS
echo "== $(grep -c '^P:' "$ROOT/lib/apk/db/installed") packages installed"

# 4. what the skipped install scripts would have done
#  a) busybox / busybox-extras applet links (busybox trigger: busybox --install -s)
for bb in bin/busybox bin/busybox-extras; do
  [ -x "$ROOT/$bb" ] || continue
  run "$ROOT/$bb" --list-full 2>/dev/null | while read -r p; do
    [ -e "$ROOT/$p" ] || [ -L "$ROOT/$p" ] || { mkdir -p "$ROOT/$(dirname "$p")"; ln -s "/$bb" "$ROOT/$p"; }
  done
done
[ -L "$ROOT/sbin/init" ] || [ -e "$ROOT/sbin/init" ] || ln -s /bin/busybox "$ROOT/sbin/init"
#  b) users/groups the pre-install scripts add (addgroup -S / adduser -S), parsed from the scripts db
SDB=$(ls "$ROOT"/lib/apk/db/scripts.tar* 2>/dev/null | head -n1 || true)
mkdir -p $W/scripts-db; rm -rf $W/scripts-db/*
[ -n "$SDB" ] && tar -xf "$SDB" -C $W/scripts-db 2>/dev/null || true
echo "== packages with install scripts (not run):"; ls $W/scripts-db | sed 's/^/   /'
python3 -I - "$ROOT" $W/scripts-db <<'PY'
import os, re, sys
root, sd = sys.argv[1], sys.argv[2]
P, G = os.path.join(root,'etc/passwd'), os.path.join(root,'etc/group')
pw = [l.rstrip('\n') for l in open(P)]; gr = [l.rstrip('\n') for l in open(G)]
def has(lines, n): return any(l.split(':')[0] == n for l in lines)
def gid(n): return next(l.split(':')[2] for l in gr if l.split(':')[0] == n)
def free(lines, idx, lo=100, hi=999):
    used = {int(l.split(':')[idx]) for l in lines if l.split(':')[idx].isdigit()}
    return next(i for i in range(lo, hi) if i not in used)
def addg(n, g=None):
    if has(gr, n): return
    gr.append(f"{n}:x:{g if g else free(gr, 2)}:")
def addm(g, u):
    for i, l in enumerate(gr):
        f = l.split(':')
        if f[0] == g and u not in f[3].split(','):
            f[3] = ','.join([x for x in f[3].split(',') if x] + [u]); gr[i] = ':'.join(f)
for fn in sorted(os.listdir(sd)):
    t = open(os.path.join(sd, fn), errors='replace').read()
    for m in re.finditer(r'addgroup\s+(.*)', t):
        a = m.group(1).split(); g = None
        if '-g' in a: g = a[a.index('-g') + 1]
        names = [x for x in a if not x.startswith('-') and x != g and re.match(r'^[a-z_][\w-]*$', x)]
        if len(names) == 1: addg(names[0], g)
        elif len(names) == 2 and not '-S' in a[:1]:    # addgroup USER GROUP = add member
            addg(names[1]);
    for m in re.finditer(r'adduser\s+(.*)', t):
        a = m.group(1).replace('2>/dev/null', '').split()
        opt = {}; rest = []; i = 0
        while i < len(a):
            if a[i] in ('-h', '-s', '-G', '-g', '-u'): opt[a[i]] = a[i+1]; i += 2
            elif a[i].startswith('-'): i += 1
            else: rest.append(a[i]); i += 1
        if not rest or not re.match(r'^[a-z_][\w-]*$', rest[0]): continue
        u = rest[0]
        if has(pw, u): continue
        grp = opt.get('-G', u); addg(grp)
        uid = opt.get('-u') or str(free(pw, 2))
        pw.append(f"{u}:x:{uid}:{gid(grp)}:{u}:{opt.get('-h', '/var/empty')}:{opt.get('-s', '/sbin/nologin')}")
        print('   user', u)
# our users: root (no password, key-only ssh), jake (uid 1000)
for g in ('seat', 'input', 'video', 'audio', 'wheel', 'render'): addg(g)
if not has(gr, 'jake'): gr.append('jake:x:1000:')
if not has(pw, 'jake'): pw.append('jake:x:1000:1000:Jake:/home/jake:/bin/ash')
for g in ('wheel', 'video', 'input', 'seat', 'audio', 'render'): addm(g, 'jake')
open(P, 'w').write('\n'.join(pw) + '\n'); open(G, 'w').write('\n'.join(gr) + '\n')
# shadow: '*' = no valid password (not '!' - dropbear treats '!' as a locked account and refuses keys too)
S = os.path.join(root, 'etc/shadow')
sh = [l.rstrip('\n') for l in open(S)] if os.path.exists(S) else []
names = {l.split(':')[0] for l in sh}
for l in pw:
    n = l.split(':')[0]
    if n not in names: sh.append(f"{n}:*:20000:0:99999:7:::")
sh = [(l.split(':')[0] + ':*:' + ':'.join(l.split(':')[2:])) if l.split(':')[0] in ('root', 'jake') else l for l in sh]
open(S, 'w').write('\n'.join(sh) + '\n'); os.chmod(S, 0o640)
print('   passwd:', len(pw), 'group:', len(gr))
PY
#  c) caches the triggers would build
run "$ROOT/usr/bin/fc-cache" --sysroot="$ROOT" -s -f && echo "fc-cache ok" || echo "WARN fc-cache failed (fonts still work, first start slower)"
if [ -x "$ROOT/bin/udevadm" ] || [ -x "$ROOT/usr/bin/udevadm" ]; then
  UA=$(ls "$ROOT"/bin/udevadm "$ROOT"/usr/bin/udevadm 2>/dev/null | head -n1 || true)
  run "$UA" hwdb --update --root="$ROOT" && echo "udev hwdb ok" || echo "WARN udev hwdb not built (input still classified by input_id)"
fi
GQ=$(ls "$ROOT"/usr/bin/gdk-pixbuf-query-loaders 2>/dev/null || true)
if [ -n "$GQ" ]; then
  LD=$(ls -d "$ROOT"/usr/lib/gdk-pixbuf-2.0/*/loaders 2>/dev/null | head -n1 || true)
  [ -n "$LD" ] && run "$GQ" "$LD"/*.so 2>/dev/null | sed "s#$ROOT##g" > "$(dirname "$LD")/loaders.cache" && echo "gdk-pixbuf loaders ok" || true
fi
fi  # REUSE
# glib-compile-schemas / gio-querymodules / update-mime-database / mkfontdir triggers: skipped (only GTK/X apps use them)

# 5. our files: init, boot + session scripts, configs
for f in $(cd "$WIN/rootfs" && find . -type f); do
  mkdir -p "$ROOT/$(dirname "$f")"; tr -d '\r' < "$WIN/rootfs/$f" > "$ROOT/$f"
done
chmod 755 "$ROOT"/etc/distro/*.sh; chmod 755 "$ROOT"/usr/local/bin/wifi "$ROOT"/usr/local/bin/bt-audio "$ROOT"/usr/local/bin/ml-kexec-self "$ROOT"/usr/local/bin/power-menu "$ROOT"/usr/local/bin/storage
# Wi-Fi firmware for the uwe5622 kernel (proprietary: from the tablet, local only - lives in wifi/fw, never published)
F=$WIN/../wifi/fw
if [ -f $F/wcnmodem.bin ]; then mkdir -p "$ROOT/lib/firmware"; cp $F/wcnmodem.bin "$ROOT/lib/firmware/"
  [ -f $F/wifi_board_config.ini ] && for n in 1 2; do cp $F/wifi_board_config.ini "$ROOT/lib/firmware/wifi_2355b001_${n}ant.ini"; done; echo "== wifi firmware added"; fi
# Bluetooth (BT=1 kernels, /etc/distro/bt.sh): vendor PSKEY/RF ini (proprietary, local only - loaded by the kernel via
# request_firmware at rfkill unblock, i.e. from Alpine's /lib/firmware) + static btvhci/btscan built like ml-build.sh
for b in bt_configure_pskey.ini bt_configure_rf.ini; do [ -f $F/$b ] && { mkdir -p "$ROOT/lib/firmware"; cp $F/$b "$ROOT/lib/firmware/"; echo "== $b added"; }; done
BTS=$WIN/../bt; mkdir -p "$ROOT/usr/local/bin"
aarch64-linux-gnu-gcc -static -O2 -Wall -o "$ROOT/usr/local/bin/btvhci" $BTS/btvhci.c
aarch64-linux-gnu-gcc -static -O2 -Wall -o "$ROOT/usr/local/bin/btscan" $BTS/btscan.c
chmod 755 "$ROOT/usr/local/bin/btvhci" "$ROOT/usr/local/bin/btscan"; echo "== btvhci + btscan added"
# GPU proof binary (gpu/userspace/gpu-proof.c, built by build-gpu-user.sh); run via /lib/ld-musl (its interp points at /alpine)
[ -f ~/code/ml-gpu-user/slim/usr/bin/gpu-proof ] && { mkdir -p "$ROOT/usr/local/bin"; cp ~/code/ml-gpu-user/slim/usr/bin/gpu-proof "$ROOT/usr/local/bin/"; chmod 755 "$ROOT/usr/local/bin/gpu-proof"; echo "== gpu-proof added"; }
chmod 600 "$ROOT/etc/doas.d/distro.conf" 2>/dev/null || true
echo gta8-alpine > "$ROOT/etc/hostname"
printf '127.0.0.1 localhost gta8-alpine\n::1 localhost\n10.15.19.82 gta8-alpine-usb\n' > "$ROOT/etc/hosts"
mkdir -p "$ROOT/home/jake" "$ROOT/root" "$ROOT/media/userdata" "$ROOT/media/alpine-lower" "$ROOT/media/alpine-rw" "$ROOT/etc/dropbear"
for h in root home/jake; do
  mkdir -p "$ROOT/$h/.ssh"; chmod 700 "$ROOT/$h/.ssh"
  if [ -f "$PUB" ] && head -c 12 "$PUB" | grep -q '^ssh-'; then cp "$PUB" "$ROOT/$h/.ssh/authorized_keys"; chmod 600 "$ROOT/$h/.ssh/authorized_keys"; fi
done
echo "== authorized_keys: $(cat "$ROOT/root/.ssh/authorized_keys" 2>/dev/null | wc -l) key(s)"
# ownership/modes are set while packing (mktar.py: apk's recorded perms, root-owned, /home/jake 1000), not on disk

# 6. squashfs via tar stream (no root needed on the PC)
SQ=$W/alpine.sqfs; rm -f "$SQ"
tr -d '\r' < "$WIN/mktar.py" > $W/mktar.py
python3 -I $W/mktar.py "$ROOT" | sqfstar -comp "$COMP" -b 256K -no-progress -quiet "$SQ"
[ -s "$SQ" ] || { echo DISTRO_BUILD_FAILED; exit 1; }
echo "== check owners/modes in the image:"
unsquashfs -lln "$SQ" 2>/dev/null | grep -E ' squashfs-root/(home/jake(/\.ssh(/authorized_keys)?)?|etc/shadow|usr/bin/doas|bin/bbsuid|sbin/init|bin/sh|etc/distro/boot\.sh|root|tmp)$' || true
du -sh "$ROOT"; ls -l "$SQ"; sha256sum "$SQ" | tee "$SQ.sha256"
echo DISTRO_BUILD_OK
