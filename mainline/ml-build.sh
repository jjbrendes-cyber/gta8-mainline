#!/bin/bash
# WSL: build the first mainline test kernel for the Tab A8 (Image with built-in tiny initramfs + test dtb).
# Output: scratchpad/push/Image-ml and ums512-gta8-test.dtb. Prints ML_BUILD_OK at the end.
# Wi-Fi driver choice: default (WIFI unset) = our wifi/unisoc-wcn (CP2 boot only), WLAN/BT off.
#   WIFI=uwe = Armbian uwe5622 port (wifi/uwe5622-port, sprdwl Wi-Fi -> wlan0); unisoc-wcn is removed from the tree
#   (both bind the same SDIO card). Each mode removes the other mode's leftovers, so switching back and forth is safe.
set -e
G=/path/to/gta8-mainline/mainline
P=/path/to/push
export ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu-
tr -d '\r' < $G/ml-add-seclog.sh | bash
tr -d "\r" < $G/ml-add-failsafe.sh | bash
tr -d "\r" < $G/ml-add-usb.sh | bash
tr -d "\r" < $G/ml-add-power.sh | bash
tr -d "\r" < $G/ml-add-fgu.sh | bash
# Display choice: default = gta8-disp bring-up + simpledrm; DISP=drm = real DRM/KMS (display/drm: sprd ums512 DPU/DSI + HX83102E panel)
if [ "$DISP" = drm ]; then
	echo "DISP=drm: real DRM driver instead of gta8-disp"
	(cd ~/code/mainline && rm -f drivers/misc/gta8-disp.c drivers/misc/gta8_panel_init.h && sed -i '/gta8-disp/d' drivers/misc/Makefile)
	cp $G/display/drm/0001-drm-sprd-ums512-gta8.patch /tmp/; tr -d "\r" < $G/display/drm/ml-add-drm.sh > /tmp/ml-add-drm.sh; ML=~/code/mainline bash /tmp/ml-add-drm.sh
else
	git -C ~/code/mainline apply --reverse --check $G/display/drm/0001-drm-sprd-ums512-gta8.patch 2>/dev/null && git -C ~/code/mainline apply -R $G/display/drm/0001-drm-sprd-ums512-gta8.patch && echo "removed DRM patch"
	tr -d "\r" < $G/ml-add-display.sh | bash
fi
tr -d "\r" < $G/ml-add-touch.sh | bash
tr -d "\r" < $G/ml-add-gpu.sh | bash
ML=~/code/mainline
if [ "$WIFI" = uwe ]; then
	echo "WIFI=uwe: uwe5622 instead of unisoc-wcn"
	rm -rf $ML/drivers/misc/unisoc-wcn; sed -i '/unisoc-wcn/d' $ML/drivers/misc/Makefile
	tr -d "\r" < $G/wifi/uwe5622-port/ml-add-uwe5622.sh | bash
else
	rm -rf $ML/drivers/net/wireless/uwe5622; sed -i '/uwe5622/d' $ML/drivers/net/wireless/Makefile $ML/drivers/net/wireless/Kconfig
	tr -d "\r" < $G/wifi/ml-add-wcn.sh | bash
	[ "$DATACHAN" = 1 ] && { cp $G/wifi/datachan/patches/0001-unisoc-wcn-datachan.patch /tmp/ 2>/dev/null; tr -d "\r" < $G/wifi/datachan/ml-add-datachan.sh > /tmp/ml-add-datachan.sh; bash /tmp/ml-add-datachan.sh; }
fi
tr -d '\r' < $G/ml-make-dts.sh | bash
# tiny initramfs
R=~/code/ml-initramfs; rm -rf $R; mkdir -p $R/dev $R/proc $R/sys $R/bin
cp ~/code/bb-arm64/root/usr/bin/busybox $R/bin/busybox
cp ~/code/touchpaint $R/bin/touchpaint; chmod 755 $R/bin/touchpaint
# GPU=1: Mesa GPU proof userspace (gpu/userspace, 52 MB) as /alpine; init.sh runs it if present
[ "$GPU" = 1 ] && cp -a ~/code/ml-gpu-user/slim $R/alpine && echo "GPU=1: /alpine added"
mkdir -p $R/lib/firmware; cp -r ~/code/ml-fw/himax $R/lib/firmware/; cp $G/wifi/fw/wcnmodem.bin $R/lib/firmware/
# sprdwl board/RF config for uwe5622 (= the tablet's /vendor/etc/wifi_board_config.ini), name by chipid + antenna count
if [ -f $G/wifi/fw/wifi_board_config.ini ]; then
	for n in 1 2; do cp $G/wifi/fw/wifi_board_config.ini $R/lib/firmware/wifi_2355b001_${n}ant.ini; done
fi
tr -d '\r' < $G/mlinit/init.sh > $R/init; chmod 755 $R/init $R/bin/busybox
tr -d '\r' < $G/distro/switch-to-alpine.sh > $R/bin/switch-to-alpine.sh; chmod 755 $R/bin/switch-to-alpine.sh
cd ~/code/mainline
[ -f .config ] || make -s defconfig
S=scripts/config
$S -d MODULES -e PRINTK_TIME -e DEVTMPFS -e BLK_DEV_INITRD \
   --set-str INITRAMFS_SOURCE "$R" -e INITRAMFS_COMPRESSION_NONE \
   -d SOUND -d WLAN -d BT -d MEDIA_SUPPORT -d VIRTUALIZATION \
   -e MMC_SDHCI_SPRD -e SPI_SPRD_ADI -e HWSPINLOCK_SPRD -e MFD_SC27XX_PMIC -e IIO -e SC27XX_ADC -e NVMEM -e NVMEM_SC27XX_EFUSE -e GPIOLIB -e GPIO_PMIC_EIC_SPRD -e GPIO_SPRD -e KEYBOARD_GPIO -e INPUT_EVDEV -e SPI -e SPI_SPRD -e GPIO_EIC_SPRD -e FW_LOADER -e INPUT_TOUCHSCREEN -e POWER_SUPPLY -e FUEL_GAUGE_SC27XX -e DRM -e DRM_SIMPLEDRM -e DRM_PANFROST -e PWRSEQ_SIMPLE -e REGULATOR_FIXED_VOLTAGE -e DRM_FBDEV_EMULATION -d FB_SIMPLE -e FRAMEBUFFER_CONSOLE -d DRM_SPRD -d DRM_LIMA -d DRM_NOUVEAU -d DRM_AMDGPU -d DRM_RADEON -d DRM_MSM -d DRM_TEGRA -d DRM_ROCKCHIP -d DRM_EXYNOS -d DRM_MESON -d DRM_SUN4I -d DRM_I2C_NXP_TDA998X -e USB_SUPPORT -e USB_GADGET -e USB_MUSB_HDRC -e USB_MUSB_GADGET -e MUSB_PIO_ONLY -e USB_PHY -e NOP_USB_XCEIV \
   -e CONFIGFS_FS -e USB_CONFIGFS -e USB_CONFIGFS_RNDIS -e USB_CONFIGFS_ECM -e USB_CONFIGFS_NCM -e USB_U_ETHER \
   -e WATCHDOG -d SPRD_WATCHDOG -e SPRD_ADI -e MFD_SC27XX_PMIC -e SC27XX_WATCHDOG
if [ "$WIFI" = uwe ]; then
	# Wi-Fi only for now (BT/tty-sdio later: -e BT -e TTY_OVERY_SDIO)
	$S -e WLAN -e SPARD_WLAN_SUPPORT -e GTA8_WIFI_DEVICE_UWE5622 -e WCN_BSP_DRIVER_BUILDIN -e WLAN_UWE5622 -d TTY_OVERY_SDIO \
	   -d RK_WIFI_DEVICE_UWE5622 -d RK_WIFI_DEVICE_UWE5621 -d AW_WIFI_DEVICE_UWE5622 -d AW_BIND_VERIFY	# test 68: GTA8 flavor only
fi
if [ "$DISP" = drm ]; then
	$S -e DRM_KMS_HELPER -e DRM_SPRD -e DRM_MIPI_DSI -e DRM_PANEL -e DRM_PANEL_GTA8_HX83102E -e BACKLIGHT_CLASS_DEVICE -e DMA_CMA --set-val CMA_SIZE_MBYTES 128
else
	$S -d DRM_SPRD -d DRM_PANEL_GTA8_HX83102E
fi
make -s olddefconfig
[ "$WIFI" = uwe ] && grep -E '^CONFIG_(WLAN|CFG80211|SPARD_WLAN_SUPPORT|GTA8_WIFI_DEVICE_UWE5622|WCN_BSP_DRIVER_BUILDIN|WLAN_UWE5622|RK_WIFI_DEVICE_UWE562[12]|AW_WIFI_DEVICE_UWE5622|AW_BIND_VERIFY)=' .config || true
grep -E '^CONFIG_(MODULES|INITRAMFS_SOURCE|USB_MUSB_HDRC|USB_MUSB_GADGET|MUSB_PIO_ONLY|NOP_USB_XCEIV|USB_CONFIGFS_RNDIS|USB_GADGET|MMC_SDHCI_SPRD)=' .config || true
make -s -j8 Image sprd/ums512-gta8-test.dtb > /tmp/ml-make.log 2>&1 || { tail -n 20 /tmp/ml-make.log; echo ML_BUILD_FAILED; exit 1; }
grep -vE '^\s*$' /tmp/ml-make.log | tail -n 20
cp arch/arm64/boot/Image $P/Image-ml
cp arch/arm64/boot/dts/sprd/ums512-gta8-test.dtb $P/
ls -l $P/Image-ml $P/ums512-gta8-test.dtb
echo ML_BUILD_OK
