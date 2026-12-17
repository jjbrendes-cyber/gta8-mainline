#!/bin/bash
# Mainline: first-stage display bring-up (drivers/misc/gta8-disp.c, built in) - see display/gta8-disp.c header.
# Undo: cd ~/code/mainline && rm drivers/misc/gta8-disp.c drivers/misc/gta8_panel_init.h && sed -i '/gta8-disp/d' drivers/misc/Makefile
set -e
G=/path/to/gta8-mainline/mainline/display
cd ~/code/mainline
tr -d '\r' < $G/gta8-disp.c > drivers/misc/gta8-disp.c
tr -d '\r' < $G/panel/gta8_panel_init.h > drivers/misc/gta8_panel_init.h
grep -q gta8-disp drivers/misc/Makefile || echo 'obj-y += gta8-disp.o' >> drivers/misc/Makefile
echo DISPLAY_ADDED
