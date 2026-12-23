#!/bin/bash
# Compile check in a private source copy (~/code/ml-cpufreq-check): built in, module, exports, dtb with the snippet.
# Only reads ~/code/mainline. Run: MSYS_NO_PATHCONV=1 wsl -d gta8-build -- bash -s < check-compile.sh
set -e
T=$HOME/code/ml-cpufreq-check
C=/path/to/gta8-mainline/mainline/cpufreq
if [ ! -d $T ]; then
	mkdir $T
	tar -C $HOME/code/mainline --exclude=.git --exclude='*.o' --exclude='*.a' --exclude='*.cmd' \
	    --exclude=./vmlinux --exclude=./vmlinux.o --exclude=./vmlinux.unstripped --exclude=arch/arm64/boot/Image --exclude='*.ko' -cf - . | tar -C $T -xf - || true
fi
cd $T
# insmod compares this string with the running kernel: take it from the real tree
REL=$(cat $HOME/code/mainline/include/config/kernel.release)
export ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- ML_TREE=$T
scripts/config -e MODULES -e MODULE_UNLOAD -d MODVERSIONS --set-str INITRAMFS_SOURCE ""
make -s olddefconfig < /dev/null
grep -E '^CONFIG_(MODULES|CPU_FREQ|CPU_THERMAL|CPU_FREQ_THERMAL|THERMAL|SPI_SPRD_ADI|MFD_SC27XX_PMIC|CPU_FREQ_GOV_SCHEDUTIL)=' .config
CPUFREQ=y bash $C/ml-add-cpufreq.sh < /dev/null
make -s -j3 KERNELRELEASE=$REL W=1 drivers/cpufreq/gta8-cpufreq.o < /dev/null > /tmp/cpufreq-check.log 2>&1 || { tail -40 /tmp/cpufreq-check.log; exit 1; }
echo "--- built in, messages:"; grep -A6 "gta8-cpufreq" /tmp/cpufreq-check.log || echo none
ls -l drivers/cpufreq/gta8-cpufreq.o
rm -f drivers/cpufreq/gta8-cpufreq.o
bash $C/ml-add-cpufreq.sh < /dev/null
make -s -j3 KERNELRELEASE=$REL KBUILD_MODPOST_WARN=1 drivers/cpufreq/gta8-cpufreq.ko < /dev/null > /tmp/cpufreq-check.log 2>&1 || { tail -40 /tmp/cpufreq-check.log; exit 1; }
ls -l drivers/cpufreq/gta8-cpufreq.ko
modinfo drivers/cpufreq/gta8-cpufreq.ko | grep -E "vermagic|parm|depends"
echo "--- symbols not found as exported (param_ops_int is fine: exported through a macro):"
grep -rhoE "EXPORT_[A-Z_]*SYMBOL[A-Z_]*\(\w+|EXPORT_SYMBOL[A-Z_]*\(\w+" --include=*.c --include=*.S --include=*.h kernel lib drivers arch/arm64 mm | sed 's/.*(//' | sort -u > /tmp/cpufreq-exports
for s in $(aarch64-linux-gnu-nm -u drivers/cpufreq/gta8-cpufreq.ko | awk '{print $2}'); do
	grep -qx "$s" /tmp/cpufreq-exports || echo "  $s"
done
S=arch/arm64/boot/dts/sprd
grep -q gta8_efuse $S/ums512-gta8-test.dts || { echo "base dts has no thermal snippet yet"; exit 1; }
grep -q cpu0_dvfs_bin $S/ums512-gta8-test.dts || tr -d '\r' < $C/dt-snippet.dtsi | grep -v '^#include' >> $S/ums512-gta8-test.dts
make -s sprd/ums512-gta8-test.dtb < /dev/null > /tmp/cpufreq-check.log 2>&1 || { tail -20 /tmp/cpufreq-check.log; exit 1; }
grep -iE "warn|error" /tmp/cpufreq-check.log || echo "dtb: no warnings"
ls -l $S/ums512-gta8-test.dtb
echo CHECK_DONE
