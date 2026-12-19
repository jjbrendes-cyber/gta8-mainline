#!/bin/bash
# Regenerate patches/ from a modified tree (dev helper). Usage: mkpatches.sh <pristine dir> <modified dir>
P=/path/to/gta8-mainline/mainline/wifi/uwe5622-port/patches
A=$1; B=$2
mk() { # name desc files...
	local n=$1 d=$2; shift 2
	{ echo "$d"; echo; for f in "$@"; do diff -uN --label a/$f --label b/$f $A/$f $B/$f; done; } > $P/$n
	echo "$n: $(grep -c '^[+-][^+-]' $P/$n) changed lines"
}
mk 0001-gta8-kconfig-makefile.patch "uwe5622: GTA8 (Unisoc UMS512, Galaxy Tab A8) board flavor: Kconfig + Makefiles (exclusive: no RK/AW flavor on ARCH_SPRD)" \
	Kconfig Makefile unisocwcn/Kconfig unisocwcn/Makefile
mk 0002-gta8-board-shim.patch "uwe5622: gta8_board.c shim: SC2730 WCN rails, pub-int/data GPIOs from DT, wait for initramfs, SDIO func lookup" \
	unisocwcn/include/gta8_board.h unisocwcn/platform/gta8_board.c
mk 0003-gta8-boot-flow.patch "uwe5622: GTA8 boot flow = Samsung vendor: PMIC on, tsx_dac u16 + no sdio_config, mem_pd before ready, ext data irq, device_initcall; uwe_bsp probe check + readiness API, no NULL deref when not probed (test 68)" \
	unisocwcn/platform/wcn_boot.c unisocwcn/sdio/sdiohal_main.c unisocwcn/platform/wcn_procfs.c unisocwcn/include/marlin_platform.h
mk 0004-gta8-deferred-wifi-start.patch "uwe5622: GTA8 built-in: add the unisoc_wifi device from a delayed work (gta8_start_delay_ms / gta8_start) once uwe_bsp + SDIO card are ready" \
	unisocwifi/wl_core.c
mk 0005-gta8-bt-raw-without-ini.patch "uwe5622: GTA8: BT vendor init without the (proprietary) PSKEY/RF ini files keeps the core powered raw instead of failing rfkill unblock" \
	tty-sdio/bt_init.c
