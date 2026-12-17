#!/bin/bash
# Compile-only check of the DRM patch + DT snippet, then revert ~/code/mainline exactly.
# .config is NOT changed: the two new symbols are passed on the make command line
# (obj-$(CONFIG_...) only; no C code tests them), directory targets skip modpost/linking.
set -uo pipefail
D=$(cd "$(dirname "$(readlink -f "$0")")" && pwd)
ML=$HOME/code/mainline
LOG=$D/compile-check.log
cd "$ML" || exit 1
git status --short > /tmp/drm-st-before.txt
BK=$(mktemp -d)
cp -a drivers/gpu/drm/panel/. "$BK/" 2>/dev/null   # restore panel build artifacts afterwards
ls drivers/gpu/drm/sprd/*.o 2>/dev/null && echo "WARN: sprd objects existed before"

{
echo "== apply (twice, idempotence)"
bash "$D/ml-add-drm.sh" && bash "$D/ml-add-drm.sh"
echo "== make"
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- -j8 W=1 \
	CONFIG_DRM_SPRD=y CONFIG_DRM_PANEL_GTA8_HX83102E=y \
	drivers/gpu/drm/sprd/ drivers/gpu/drm/panel/
echo "MAKE_RC=$?"
ls -la drivers/gpu/drm/sprd/*.o drivers/gpu/drm/panel/panel-gta8-hx83102e.o

echo "== dtc"
T=/tmp/drm-dtc; rm -rf $T; mkdir -p $T
cp arch/arm64/boot/dts/sprd/ums512-gta8-test.dts $T/test.dts
tr -d '\r' < "$D/dt-snippet.dtsi" >> $T/test.dts
aarch64-linux-gnu-cpp -nostdinc -I include -I arch/arm64/boot/dts -I arch/arm64/boot/dts/sprd \
	-I scripts/dtc/include-prefixes -undef -D__DTS__ -x assembler-with-cpp \
	-o $T/test.pp $T/test.dts
scripts/dtc/dtc -I dts -O dtb -W no-unit_address_vs_reg -o $T/test.dtb $T/test.pp 2> $T/dtc.err
echo "DTC_RC=$?"
grep -i "dpu\|dsi\|panel\|display\|graph\|error" $T/dtc.err | head -30
echo "dtc warnings total: $(wc -l < $T/dtc.err)"
scripts/dtc/dtc -I dtb -O dts $T/test.dtb 2>/dev/null | grep -c "gta8-disp" | sed 's/^/gta8-disp nodes left: /'
scripts/dtc/dtc -I dtb -O dts $T/test.dtb 2>/dev/null | grep -A3 "dsi@20400000 {" | head -5
} > "$LOG" 2>&1

echo "== revert" >> "$LOG"
git apply -R "$D/0001-drm-sprd-ums512-gta8.patch" >> "$LOG" 2>&1
rm -f drivers/gpu/drm/sprd/*.o drivers/gpu/drm/sprd/.*.cmd drivers/gpu/drm/sprd/*.a \
      drivers/gpu/drm/sprd/modules.order drivers/gpu/drm/sprd/.*.d
rm -f drivers/gpu/drm/panel/panel-gta8-hx83102e.o drivers/gpu/drm/panel/.panel-gta8-hx83102e.o.cmd
cp -a "$BK/." drivers/gpu/drm/panel/
rm -rf "$BK"
git status --short > /tmp/drm-st-after.txt
if diff /tmp/drm-st-before.txt /tmp/drm-st-after.txt >> "$LOG"; then
	echo "TREE_RESTORED_OK" >> "$LOG"
else
	echo "TREE_DIFFERS" >> "$LOG"
fi
grep -E "MAKE_RC|DTC_RC|warning:|error:|TREE_|already applied|applied" "$LOG" | head -60
