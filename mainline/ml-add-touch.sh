#!/bin/bash
# Mainline: Himax HX83102E SPI touch (touch/gta8-himax-spi.c, built in) + firmware into the initramfs + DT snippet.
# Undo: cd ~/code/mainline && rm drivers/input/touchscreen/gta8-himax-spi.c && sed -i '/gta8-himax-spi/d' drivers/input/touchscreen/Makefile
set -e
G=/path/to/gta8-mainline/mainline/touch
cd ~/code/mainline
tr -d '\r' < $G/gta8-himax-spi.c > drivers/input/touchscreen/gta8-himax-spi.c
grep -q gta8-himax-spi drivers/input/touchscreen/Makefile || echo 'obj-y += gta8-himax-spi.o' >> drivers/input/touchscreen/Makefile
# firmware: vendor .i array -> bin (kept in ~/code/ml-fw)
FW=~/code/ml-fw/himax/hx83102e_xy_hsd_firmware.bin
if [ ! -s $FW ]; then
  mkdir -p $(dirname $FW)
  python3 -c "import re,sys;open(sys.argv[2],'wb').write(bytes(int(x,16) for x in re.findall(r'0x([0-9A-Fa-f]{2})',open(sys.argv[1]).read())))" \
    ~/code/kernel-gta8/drivers/input/touchscreen/Tab_A8/hxchipset/firmware/A8_HQ_SEC_LV_XingYuan_CID4211_D00_C13_20220908.i $FW
fi
ls -l $FW
echo TOUCH_ADDED
