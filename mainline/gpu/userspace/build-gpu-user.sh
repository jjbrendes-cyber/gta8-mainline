#!/bin/bash
# Build an Alpine aarch64 Mesa/panfrost userspace tree for the Tab A8 mainline initramfs.
# Output: ~/code/ml-gpu-user/root  (copy to $R/alpine in the initramfs)
set -euo pipefail
ALP=${ALP:-v3.25}
MIRROR=https://dl-cdn.alpinelinux.org/alpine
W=~/code/ml-gpu-user
ROOT=$W/root
BS=$W/bootstrap
HERE=$(cd "$(dirname "$0")" 2>/dev/null && pwd || echo .)
mkdir -p "$BS"
cd "$BS"

# 1. bootstrap apk.static (x86_64) + alpine-keys
curl -fsSL "$MIRROR/$ALP/main/x86_64/APKINDEX.tar.gz" -o idx.tgz
tar -xzOf idx.tgz APKINDEX > APKINDEX.x86_64
ver() { awk -v p="$2" '$0=="P:"p{f=1} f&&/^V:/{print substr($0,3); exit}' APKINDEX.$1; }
AT=apk-tools-static-$(ver x86_64 apk-tools-static).apk
AK=alpine-keys-$(ver x86_64 alpine-keys).apk
for f in $AT $AK; do [ -f "$f" ] || curl -fsSLO "$MIRROR/$ALP/main/x86_64/$f"; done
mkdir -p ex keys
tar -xzf "$AT" -C ex 2>/dev/null || true
tar -xzf "$AK" -C ex 2>/dev/null || true
cp ex/usr/share/apk/keys/*.pub keys/ 2>/dev/null || cp ex/etc/apk/keys/*.pub keys/
APK=$BS/ex/sbin/apk.static
$APK --version
# Verify the bootstrap packages with the extracted keys (signed index + package signatures)
rm -rf vfy; mkdir vfy
$APK --keys-dir "$BS/keys" --arch x86_64 -X "$MIRROR/$ALP/main" --no-cache fetch -o vfy apk-tools-static alpine-keys
for f in $AT $AK; do cmp "$f" "vfy/$f" && echo "verified $f"; done

# 2. install target tree (signatures verified by apk against Alpine keys; no scripts run)
rm -rf "$ROOT"; mkdir -p "$ROOT/etc/apk"
cp -r "$BS/keys" "$ROOT/etc/apk/keys"
printf '%s\n' "$MIRROR/$ALP/main" "$MIRROR/$ALP/community" > "$ROOT/etc/apk/repositories"
PKGS="musl mesa-dri-gallium mesa-egl mesa-gbm mesa-gles libdrm kmscube mesa-utils mesa-demos"
$APK --root "$ROOT" --arch aarch64 --initdb --usermode --no-scripts --no-cache \
     --keys-dir "$BS/keys" --repositories-file "$ROOT/etc/apk/repositories" \
     add $PKGS || {
  echo "retry without mesa-demos"; 
  $APK --root "$ROOT" --arch aarch64 --initdb --usermode --no-scripts --no-cache \
     --keys-dir "$BS/keys" --repositories-file "$ROOT/etc/apk/repositories" add ${PKGS% mesa-demos}; }
# 3. musl-dev (headers + crt) only into a separate sysroot for compiling gpu-proof
SR=$W/sysroot
rm -rf "$SR"; mkdir -p "$SR/etc/apk"; cp -r "$BS/keys" "$SR/etc/apk/keys"
cp "$ROOT/etc/apk/repositories" "$SR/etc/apk/"
$APK --root "$SR" --arch aarch64 --initdb --usermode --no-scripts --no-cache --keys-dir "$BS/keys" \
     --repositories-file "$SR/etc/apk/repositories" add musl-dev mesa-dev libdrm-dev linux-headers >/dev/null
echo "== installed in root:"; $APK --root "$ROOT" --arch aarch64 info -v 2>/dev/null | sort
du -sh "$ROOT"

# 4. compile gpu-proof + LLVM stub and assemble the slim tree (~/code/ml-gpu-user/slim)
WIN=/path/to/gta8-mainline/mainline/gpu/userspace
mkdir -p $W/src
for f in gpu-proof.c run-gpu-proof.sh make-slim.sh; do tr -d '\r' < $WIN/$f > $W/src/$f; done
SRC=$W/src bash $W/src/make-slim.sh
echo GPU_USER_OK
