#!/bin/bash
# Mainline: CM4 sensor hub first contact (sensors/gta8-shub.c, built in). Stage via bootarg gta8_shub.stage=0|1|2.
# Needs the DT node: append sensors/shub-dt-snippet.dtsi in ml-make-dts.sh, e.g. after the gpu snippet:
#   [ "$SHUB" = 1 ] && tr -d '\r' < /path/to/gta8-mainline/mainline/sensors/shub-dt-snippet.dtsi >> $OUT
# (the test dts already includes the GIC binding header used by the other snippets).
# Stage 2 also needs /lib/firmware/shub_fw_accelerometer_bmi320 (+ _cali) in the initramfs - copied locally
# from the tablet's /vendor/sensorhub, PROPRIETARY, never into scripts\mainline or git.
# Undo: cd ~/code/mainline && rm drivers/misc/gta8-shub.c && sed -i '/gta8-shub/d' drivers/misc/Makefile
set -e
G=/path/to/gta8-mainline/mainline/sensors
cd ~/code/mainline
tr -d '\r' < $G/gta8-shub.c > drivers/misc/gta8-shub.c
grep -q gta8-shub drivers/misc/Makefile || echo 'obj-y += gta8-shub.o' >> drivers/misc/Makefile
echo SHUB_ADDED
