set -e
D=~/code/ubports-build/downloads
export ARCH=arm64 CROSS_COMPILE=aarch64-linux-android- CROSS_COMPILE_ARM32=arm-linux-androideabi-
export CLANG_TRIPLE=aarch64-linux-gnu-
export PATH="$D/linux-x86/clang-r383902/bin:$D/aarch64-linux-android-4.9/bin:$D/arm-linux-androideabi-4.9/bin:$PATH"
rm -rf ~/code/pmicdump; cp -r /path/to/gta8-mainline/mainline/pmicdump ~/code/pmicdump
cd ~/code/kernel-gta8
make -s O=~/code/kexec-build/KERNEL_OBJ CC=clang M=~/code/pmicdump modules 2>&1 | tail -5
modinfo ~/code/pmicdump/gta8_pmicdump.ko | grep vermagic
cp ~/code/pmicdump/gta8_pmicdump.ko /path/to/push/
