#!/bin/bash
# Step 1 of the any-Linux path: the running UBports 4.14 kernel, rebuilt from the same source
# with the tablet's LIVE config (/proc/config.gz) + CONFIG_KEXEC only. Separate output dir,
# the original KERNEL_OBJ is untouched. Usage (WSL gta8-build): bash build-kexec-kernel.sh <live-config.gz>
set -e
CFG=$1
SRC=~/code/kernel-gta8
D=~/code/ubports-build/downloads
OUT=~/code/kexec-build/KERNEL_OBJ
mkdir -p "$OUT"
export ARCH=arm64 CROSS_COMPILE=aarch64-linux-android- CROSS_COMPILE_ARM32=arm-linux-androideabi-
export CLANG_TRIPLE=aarch64-linux-gnu-
export PATH="$D/linux-x86/clang-r383902/bin:$D/aarch64-linux-android-4.9/bin:$D/arm-linux-androideabi-4.9/bin:$PATH"
cd "$SRC"
zcat "$CFG" > "$OUT/.config"
scripts/config --file "$OUT/.config" -e KEXEC
make O="$OUT" CC=clang olddefconfig
echo "== config diff vs live (should be KEXEC lines only)"
diff <(zcat "$CFG") "$OUT/.config" || true
make O="$OUT" CC=clang -j"$(nproc --all)" Image.gz
echo "== version string"
strings "$OUT/arch/arm64/boot/Image" | grep -m1 '^Linux version'
ls -la "$OUT/arch/arm64/boot/Image.gz"
echo BUILD_OK
