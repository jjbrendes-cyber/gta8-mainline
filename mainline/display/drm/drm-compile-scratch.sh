#!/bin/bash
# Compile check of the DRM patch in a SCRATCH copy (git archive HEAD -> $T); ~/code/mainline is only read.
# Regenerates the patch from src/ first (mkpatch.sh, read-only for ~/code/mainline). Usage: [--fresh]
P=/path/to/gta8-mainline/mainline/display/drm
T=${T:-$HOME/ml-drm-scratch}
export ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu-
tr -d '\r' < $P/mkpatch.sh > /tmp/drm-mkpatch.sh
sed -i "s#^D=.*#D=$P#" /tmp/drm-mkpatch.sh
bash /tmp/drm-mkpatch.sh
if [ "$1" = "--fresh" ] || [ ! -f $T/Makefile ]; then
	rm -rf $T; mkdir -p $T
	git -C ~/code/mainline archive HEAD | tar -x -C $T
	cp ~/code/mainline/.config $T/.config
	(cd $T && scripts/config -e DRM -e DRM_KMS_HELPER -e DRM_MIPI_DSI -e DRM_PANEL -e BACKLIGHT_CLASS_DEVICE \
		-e DRM_FBDEV_EMULATION -e ARCH_SPRD --set-str INITRAMFS_SOURCE "" && make -s olddefconfig)
else
	# restore pristine sprd/panel files, then re-apply
	(cd $T && git -C ~/code/mainline archive HEAD drivers/gpu/drm/sprd drivers/gpu/drm/panel | tar -x -C $T)
	rm -f $T/drivers/gpu/drm/sprd/sprd_ums512_glue.[ch] $T/drivers/gpu/drm/panel/panel-gta8-hx83102e*
fi
echo "== apply twice (idempotence)"
tr -d '\r' < $P/ml-add-drm.sh > /tmp/drm-add.sh
sed -i "s#^D=.*#D=$P#" /tmp/drm-add.sh
ML=$T bash /tmp/drm-add.sh && ML=$T bash /tmp/drm-add.sh
cd $T
make -j8 W=1 CONFIG_DRM_SPRD=y CONFIG_DRM_PANEL_GTA8_HX83102E=y \
	drivers/gpu/drm/sprd/ drivers/gpu/drm/panel/panel-gta8-hx83102e.o > /tmp/drm-scratch.log 2>&1
echo "MAKE_RC=$?"
grep -E 'warning:|error:' /tmp/drm-scratch.log | grep -E 'sprd|gta8' | head -30
echo "ERRORS=$(grep -c 'error:' /tmp/drm-scratch.log)"
ls -la drivers/gpu/drm/sprd/*.o drivers/gpu/drm/panel/panel-gta8-hx83102e.o 2>&1 | awk '{print $5, $NF}'
