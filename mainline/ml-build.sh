#!/bin/bash
# WSL: build the first mainline test kernel for the Tab A8 (Image with built-in tiny initramfs + test dtb).
# Output: scratchpad/push/Image-ml and ums512-gta8-test.dtb. Prints ML_BUILD_OK at the end.
# Wi-Fi driver choice: default (WIFI unset) = our wifi/unisoc-wcn (CP2 boot only), WLAN/BT off.
#   WIFI=uwe = Armbian uwe5622 port (wifi/uwe5622-port, sprdwl Wi-Fi -> wlan0); unisoc-wcn is removed from the tree
#   (both bind the same SDIO card). Each mode removes the other mode's leftovers, so switching back and forth is safe.
set -e
[ "$SNDSOC" = 1 ] && export SND=1	# SNDSOC=1 (Dec 19): speaker drivers (sound/, stages A/B/C in sound/NOTES.md); implies SND=1
G=/path/to/gta8-mainline/mainline
P=${MLOUT:-/path/to/push}	# MLOUT=<dir>: compile check without touching push/
export ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu-
tr -d '\r' < $G/ml-add-seclog.sh | bash
tr -d "\r" < $G/ml-add-failsafe.sh | bash
tr -d "\r" < $G/ml-add-irqtop.sh | bash	# gta8-irqtop: top-5 irqs logged at 5..30 s (bootarg gta8_irqtop.runs=0 = off)
tr -d "\r" < $G/ml-add-usb.sh | bash
tr -d "\r" < $G/ml-add-power.sh | bash
tr -d "\r" < $G/ml-add-fgu.sh | bash
tr -d "\r" < $G/ml-add-eicfix.sh | bash	# PMIC EIC: skip unmapped lines (test 90 Oops)
tr -d "\r" < $G/ml-add-gpiofix.sh | bash	# gpio-sprd: mask + clear all GPIO irqs at probe (test 136 irq storm after kexec)
# Display choice: default = gta8-disp bring-up + simpledrm; DISP=drm = real DRM/KMS (display/drm: sprd ums512 DPU/DSI + HX83102E panel)
if [ "$DISP" = drm ]; then
	echo "DISP=drm: real DRM driver instead of gta8-disp"
	(cd ~/code/mainline && rm -f drivers/misc/gta8-disp.c drivers/misc/gta8_panel_init.h && sed -i '/gta8-disp/d' drivers/misc/Makefile)
	cp $G/display/drm/0001-drm-sprd-ums512-gta8.patch /tmp/; tr -d "\r" < $G/display/drm/ml-add-drm.sh > /tmp/ml-add-drm.sh; ML=~/code/mainline bash /tmp/ml-add-drm.sh
	tr -d "\r" < $G/ml-add-dsiwait.sh | bash
else
	git -C ~/code/mainline apply --reverse --check $G/display/drm/0001-drm-sprd-ums512-gta8.patch 2>/dev/null && git -C ~/code/mainline apply -R $G/display/drm/0001-drm-sprd-ums512-gta8.patch && echo "removed DRM patch"
	tr -d "\r" < $G/ml-add-display.sh | bash
fi
tr -d "\r" < $G/ml-add-touch.sh | bash
tr -d "\r" < $G/ml-add-gpu.sh | bash
tr -d "\r" < $G/ml-add-thermal.sh | bash
# SHUB=1 (Dec 18): CM4 sensor hub driver sensors/gta8-shub.c (bootarg gta8_shub.stage=0 log-only / 1 handshake / 2 accel); otherwise keep it out of the tree
if [ "$SHUB" = 1 ]; then tr -d "\r" < $G/sensors/ml-add-shub.sh | bash; else (cd ~/code/mainline && rm -f drivers/misc/gta8-shub.c && sed -i "/gta8-shub/d" drivers/misc/Makefile); fi
# PMWDT=1 (Dec 19, Flash readiness 2): gta8-pmwdt = mainline sends "watchdog on" to the CM4 on sbuf ch6 (stock handoff) + PMIC wdt monitor; otherwise out of the tree
if [ "$PMWDT" = 1 ]; then tr -d "\r" < $G/ml-add-pmwdt.sh | bash; else (cd ~/code/mainline && rm -f drivers/misc/gta8-pmwdt.c && sed -i "/gta8-pmwdt/d" drivers/misc/Makefile); fi
# CHG=1: SGM41542 charger on AP I2C4 (charger/), driver patched read-only (bootarg sgm41542_charger.gta8_rw=1 = stock writes)
if [ "$CHG" = 1 ]; then tr -d "\r" < $G/charger/ml-add-charger.sh | bash; else git -C ~/code/mainline checkout -q drivers/power/supply/sgm41542_charger.c; fi
ML=~/code/mainline
# BT=1: uwe5622 Bluetooth (tty-sdio /dev/ttyBT0 + rfkill, kernel HCI UART H4) + bt/btscan + bt/bt-test.sh; implies WIFI=uwe
if [ "$BT" = 1 ]; then WIFI=uwe; echo "BT=1: uwe5622 Bluetooth (implies WIFI=uwe)"; fi
if [ "$WIFI" = uwe ]; then
	echo "WIFI=uwe: uwe5622 instead of unisoc-wcn"
	rm -rf $ML/drivers/misc/unisoc-wcn; sed -i '/unisoc-wcn/d' $ML/drivers/misc/Makefile
	tr -d "\r" < $G/wifi/uwe5622-port/ml-add-uwe5622.sh | bash
else
	rm -rf $ML/drivers/net/wireless/uwe5622; sed -i '/uwe5622/d' $ML/drivers/net/wireless/Makefile $ML/drivers/net/wireless/Kconfig
	tr -d "\r" < $G/wifi/ml-add-wcn.sh | bash
	[ "$DATACHAN" = 1 ] && { cp $G/wifi/datachan/patches/0001-unisoc-wcn-datachan.patch /tmp/ 2>/dev/null; tr -d "\r" < $G/wifi/datachan/ml-add-datachan.sh > /tmp/ml-add-datachan.sh; bash /tmp/ml-add-datachan.sh; }
fi
# Dec 22: two Wi-Fi sleep messages every ~4 s were half of the kernel log
if [ "$WIFI" = uwe ]; then
	Q=$ML/drivers/net/wireless/uwe5622/unisocwcn/sleep/sdio_int.c
	sed -i -e 's/SLP_MGR_INFO("PUB_INT_STS0-0x%x\\n", /pr_debug("[slp_mgr]PUB_INT_STS0-0x%x\\n", /' -e 's/SLP_MGR_INFO("irq_cnt%d!!", /pr_debug("[slp_mgr]irq_cnt%d\\n", /' $Q
	[ "$(grep -c 'pr_debug("\[slp_mgr\]' $Q)" = 2 ] && echo "slp_mgr: 2 messages quiet" || { echo "slp_mgr quiet FAILED"; exit 1; }
fi
tr -d '\r' < $G/ml-make-dts.sh | bash
# tiny initramfs
R=~/code/ml-initramfs; rm -rf $R; mkdir -p $R/dev $R/proc $R/sys $R/bin
cp ~/code/bb-arm64/root/usr/bin/busybox $R/bin/busybox
cp ~/code/touchpaint $R/bin/touchpaint; chmod 755 $R/bin/touchpaint
# GPU=1: Mesa GPU proof userspace (gpu/userspace, 52 MB) as /alpine; init.sh runs it if present
[ "$GPU" = 1 ] && cp -a ~/code/ml-gpu-user/slim $R/alpine && echo "GPU=1: /alpine added"
mkdir -p $R/lib/firmware; cp -r ~/code/ml-fw/himax $R/lib/firmware/; cp $G/wifi/fw/wcnmodem.bin $R/lib/firmware/
# SHUB=1: sensor hub opcode blobs for gta8_shub.stage=2 (PROPRIETARY, from ../../private-fw/sensorhub, copied read-only from the tablet Dec 18)
[ "$SHUB" = 1 ] && for f in $G/../../private-fw/sensorhub/shub_fw_*; do [ -f "$f" ] && cp "$f" $R/lib/firmware/; done; true
# sprdwl board/RF config for uwe5622 (= the tablet's /vendor/etc/wifi_board_config.ini), name by chipid + antenna count
if [ -f $G/wifi/fw/wifi_board_config.ini ]; then
	for n in 1 2; do cp $G/wifi/fw/wifi_board_config.ini $R/lib/firmware/wifi_2355b001_${n}ant.ini; done
fi
if [ "$BT" = 1 ]; then	# BT PSKEY/RF ini (tablet's /vendor/etc, proprietary, local only) if present; without them: raw core (bt/NOTES.md)
	aarch64-linux-gnu-gcc -static -O2 -Wall -o $R/bin/btscan $G/bt/btscan.c; aarch64-linux-gnu-gcc -static -O2 -Wall -o $R/bin/btvhci $G/bt/btvhci.c
	tr -d '\r' < $G/bt/bt-test.sh > $R/bin/bt-test.sh; chmod 755 $R/bin/btscan $R/bin/btvhci $R/bin/bt-test.sh
	for f in bt_configure_pskey.ini bt_configure_rf.ini; do [ -f $G/wifi/fw/$f ] && cp $G/wifi/fw/$f $R/lib/firmware/ && echo "BT=1: $f added"; done; true
fi
tr -d '\r' < $G/mlinit/init.sh > $R/init; chmod 755 $R/init $R/bin/busybox
tr -d '\r' < $G/distro/switch-to-alpine.sh > $R/bin/switch-to-alpine.sh; chmod 755 $R/bin/switch-to-alpine.sh
# Dec 21: PERSIST=1 = data-file creator + empty ext4 templates (used only with gta8.persist=1) + the current boot scripts
if [ "$PERSIST" = 1 ]; then tr -d '\r' < $G/distro/persist/add-to-initramfs.sh > /tmp/add-persist.sh; bash /tmp/add-persist.sh $R $G/distro; fi
cd ~/code/mainline
[ -f .config ] || make -s defconfig
S=scripts/config
# MODULES on since Dec 22: later drivers can be loaded live (insmod), without a flash
$S -e MODULES -e MODULE_UNLOAD -d MODVERSIONS -d MODULE_SIG -e THERMAL -e THERMAL_OF -e SPRD_THERMAL -e DEVFREQ_THERMAL -e DEVFREQ_GOV_SIMPLE_ONDEMAND -e USB_ROLE_SWITCH -e TYPEC -e TYPEC_TCPM -e ZRAM -e ZRAM_BACKEND_LZ4 -e ZRAM_BACKEND_ZSTD -e LRU_GEN -e LRU_GEN_ENABLED -d LOCALVERSION_AUTO -e PRINTK_TIME -e DEVTMPFS -e BLK_DEV_INITRD \
   --set-str INITRAMFS_SOURCE "$R" -e INITRAMFS_COMPRESSION_NONE \
   -d SOUND -d WLAN -d BT -d MEDIA_SUPPORT -d VIRTUALIZATION \
   -e MMC_SDHCI_SPRD -e SPI_SPRD_ADI -e HWSPINLOCK_SPRD -e MFD_SC27XX_PMIC -e IIO -e SC27XX_ADC -e NVMEM -e NVMEM_SC27XX_EFUSE -e GPIOLIB -e GPIO_PMIC_EIC_SPRD -e GPIO_SPRD -e KEYBOARD_GPIO -e INPUT_EVDEV -e SPI -e SPI_SPRD -e GPIO_EIC_SPRD -e FW_LOADER -e INPUT_TOUCHSCREEN -e POWER_SUPPLY -e FUEL_GAUGE_SC27XX -e DRM -e DRM_SIMPLEDRM -e DRM_PANFROST -e PWRSEQ_SIMPLE -e REGULATOR_FIXED_VOLTAGE -e DRM_FBDEV_EMULATION -d FB_SIMPLE -e FRAMEBUFFER_CONSOLE -d DRM_SPRD -d DRM_LIMA -d DRM_NOUVEAU -d DRM_AMDGPU -d DRM_RADEON -d DRM_MSM -d DRM_TEGRA -d DRM_ROCKCHIP -d DRM_EXYNOS -d DRM_MESON -d DRM_SUN4I -d DRM_I2C_NXP_TDA998X -e USB_SUPPORT -e USB_GADGET -e USB_MUSB_HDRC -e USB_MUSB_GADGET -e MUSB_PIO_ONLY -e USB_PHY -e NOP_USB_XCEIV \
   -e CONFIGFS_FS -e USB_CONFIGFS -e USB_CONFIGFS_RNDIS -e USB_CONFIGFS_ECM -e USB_CONFIGFS_NCM -e USB_U_ETHER \
   -e WATCHDOG -d SPRD_WATCHDOG -e SPRD_ADI -e MFD_SC27XX_PMIC -e SC27XX_WATCHDOG
if [ "$WIFI" = uwe ]; then
	$S -e WLAN -e SPARD_WLAN_SUPPORT -e GTA8_WIFI_DEVICE_UWE5622 -e WCN_BSP_DRIVER_BUILDIN -e WLAN_UWE5622 -d TTY_OVERY_SDIO \
	   -d RK_WIFI_DEVICE_UWE5622 -d RK_WIFI_DEVICE_UWE5621 -d AW_WIFI_DEVICE_UWE5622 -d AW_BIND_VERIFY	# test 68: GTA8 flavor only
	# BT=1: AF_ALG hash/skcipher for bluetoothd (BlueZ crypto: cmac/ecb(aes)); tty-sdio (sprdbt_tty: /dev/ttyBT0 + rfkill "bluetooth" + in-kernel PSKEY/RF init) + kernel HCI UART H4 for btscan -m hci + VHCI for bt/btvhci (gta8.bt=vhci)
	if [ "$BT" = 1 ]; then $S -e RFKILL -e BT -e BT_HCIUART -e BT_HCIUART_H4 -e BT_HCIVHCI -e TTY_OVERY_SDIO -e TTY_OVERY_SDIO_BT_VENDOR_INIT -e CRYPTO_USER_API_HASH -e CRYPTO_USER_API_SKCIPHER \
	   -d BT_HCIBTUSB -d BT_HCIBTSDIO -d BT_HCIUART_BCM -d BT_HCIUART_QCA -d BT_HCIUART_INTEL -d BT_HCIUART_RTL -d BT_HCIUART_MRVL -d BT_RFCOMM -d BT_BNEP -d BT_HIDP; fi
fi
# Dec 19 review: hang detectors so a stuck task/CPU at restart shows in last_kmsg (tests 119/121 froze silently)
$S -e LOCKUP_DETECTOR -e SOFTLOCKUP_DETECTOR -e DETECT_HUNG_TASK --set-val DEFAULT_HUNG_TASK_TIMEOUT 30
# Dec 20: kexec for mainline->mainline rehearsal (was only implicit from defconfig)
$S -e KEXEC_CORE -e KEXEC -d KEXEC_FILE -e HOTPLUG_CPU   # no KEXEC_FILE: kexec-tools would take the file syscall, ignore --dtb and drop all bootargs (checker, Dec 20)
if [ "$CHG" = 1 ]; then $S -e I2C_SPRD -e CHARGER_SGM41542; else $S -d CHARGER_SGM41542 -d I2C_SPRD; fi
# SND=1 (Dec 18, sound/NOTES.md): USB audio class (needs USBHOST=1 to be useful) + AP I2C3 + i2c-dev for the speaker-amp ID probe
if [ "$SND" = 1 ]; then $S -e SOUND -e SND -e SND_USB -e SND_USB_AUDIO -d SND_SOC -d SND_DRIVERS -d SND_PCI -d SND_SPI -d SND_HDA_CORE -e I2C_SPRD -e I2C_CHARDEV; fi
if [ "$SNDSOC" = 1 ]; then tr -d '\r' < $G/ml-add-sound.sh | bash; $S -e SND_SOC -e SND_SOC_SPRD -e SPRD_DMA -e DMADEVICES -e SND_AUDIO_GRAPH_CARD2; fi
# USBHOST=1: musb dual-role + USB host stack + USB HID (hub support is part of usbcore). Host mode itself needs the
# bootarg gta8_musb.mode=host; VBUS needs CHG=1 + sgm41542_charger.gta8_otg=1 (charger/USB-HOST-STATUS.md).
# Default: back to gadget-only musb and no USB host stack (CONFIG_USB off, as before).
if [ "$USBHOST" = 1 ]; then $S -e USB -e USB_ANNOUNCE_NEW_DEVICES -e USB_HID -e HID -e HID_GENERIC -e INPUT_EVDEV -d USB_MUSB_GADGET -e USB_MUSB_DUAL_ROLE
else $S -d USB_MUSB_DUAL_ROLE -d USB_MUSB_HOST -e USB_MUSB_GADGET -d USB; fi
if [ "$DISP" = drm ]; then
	$S -e DRM_KMS_HELPER -e DRM_SPRD -e DRM_MIPI_DSI -e DRM_PANEL -e DRM_PANEL_GTA8_HX83102E -e BACKLIGHT_CLASS_DEVICE -e DMA_CMA --set-val CMA_SIZE_MBYTES 128
else
	$S -d DRM_SPRD -d DRM_PANEL_GTA8_HX83102E
fi
# Dec 21: SLIM=1 drops the other SoC families (defconfig carries ~50) so the Image fits the 64 MiB boot
# partition (was 77.6 MB). ARCH_SUNXI stays: the uwe5622 port keys code paths off it. Undo: cp ~/code/config-before-slim-1221 .config
if [ "$SLIM" = 1 ]; then
	for p in $(grep -oE "^config ARCH_[A-Z0-9_]+" arch/arm64/Kconfig.platforms | awk '{print $2}' | grep -vE "^ARCH_(SPRD|SUNXI)$"); do $S -d $p; done
	$S -d VIRTUALIZATION -d KVM -d XEN -d HYPERV
fi
# Dec 21: FORCECMD="..." = built-in cmdline that ignores the bootloader's (for a FLASHED boot.img: LK may rewrite
# /chosen/bootargs and drop the failsafe). Unset = cmdline from the dtb as before.
if [ -n "$FORCECMD" ]; then $S --set-str CMDLINE "$FORCECMD" -e CMDLINE_FORCE
else $S --set-str CMDLINE "" -d CMDLINE_FORCE; fi
make -s olddefconfig
[ "$WIFI" = uwe ] && grep -E '^CONFIG_(WLAN|CFG80211|SPARD_WLAN_SUPPORT|GTA8_WIFI_DEVICE_UWE5622|WCN_BSP_DRIVER_BUILDIN|WLAN_UWE5622|RK_WIFI_DEVICE_UWE562[12]|AW_WIFI_DEVICE_UWE5622|AW_BIND_VERIFY|RFKILL|BT|BT_HCIUART|BT_HCIUART_H4|BT_HCIVHCI|TTY_OVERY_SDIO|TTY_OVERY_SDIO_BT_VENDOR_INIT)=' .config || true
grep -E '^CONFIG_(USB|USB_HID|USB_MUSB_DUAL_ROLE|I2C_SPRD|CHARGER_SGM41542|MODULES|INITRAMFS_SOURCE|USB_MUSB_HDRC|USB_MUSB_GADGET|MUSB_PIO_ONLY|NOP_USB_XCEIV|USB_CONFIGFS_RNDIS|USB_GADGET|MMC_SDHCI_SPRD)=' .config || true
make -s -j8 Image sprd/ums512-gta8-test.dtb > /tmp/ml-make.log 2>&1 || { tail -n 20 /tmp/ml-make.log; echo ML_BUILD_FAILED; exit 1; }
grep -vE '^\s*$' /tmp/ml-make.log | tail -n 20
cp arch/arm64/boot/Image $P/Image-ml
cp arch/arm64/boot/dts/sprd/ums512-gta8-test.dtb $P/
ls -l $P/Image-ml $P/ums512-gta8-test.dtb
echo ML_BUILD_OK
