#!/bin/bash
# Mainline tree: add the SC2730 USB Power Delivery driver (typec-pd/gta8-pd.c -> drivers/usb/typec/tcpm/gta8-pd.c).
# Why: charge through a USB-C hub that has a charger on its PD input, while the tablet stays USB host.
# PDBUILD=y (default) builds it in, PDBUILD=m as gta8-pd.ko ("make modules"; build-ko.sh does that in a copy of the tree).
# Built in it does NOTHING unless asked: bootarg gta8_pd.mode=0 off (default built in), 1 log only (default of the .ko),
#   2 listen, 3 run; gta8_pd.src=1 also power source + PR_Swap. See typec-pd/NOTES.md for the test order.
# Needs CONFIG_USB_ROLE_SWITCH, TYPEC, TYPEC_TCPM (dt-snippet.dtsi: no DT node needed).
# Undo: cd ~/code/mainline && rm -f drivers/usb/typec/tcpm/gta8-pd.c && sed -i '/gta8-pd/d' drivers/usb/typec/tcpm/Makefile
set -e
TREE=${TREE:-$HOME/code/mainline}
G=${G:-/path/to/gta8-mainline/mainline}
PDBUILD=${PDBUILD:-y}
cd "$TREE"
tr -d '\r' < "$G/typec-pd/gta8-pd.c" > drivers/usb/typec/tcpm/gta8-pd.c.new
# same content = keep the old file (no needless rebuild)
cmp -s drivers/usb/typec/tcpm/gta8-pd.c.new drivers/usb/typec/tcpm/gta8-pd.c && rm drivers/usb/typec/tcpm/gta8-pd.c.new ||
	mv drivers/usb/typec/tcpm/gta8-pd.c.new drivers/usb/typec/tcpm/gta8-pd.c
sed -i '/gta8-pd/d' drivers/usb/typec/tcpm/Makefile
echo "obj-$PDBUILD += gta8-pd.o" >> drivers/usb/typec/tcpm/Makefile
echo "PD_ADDED ($PDBUILD)"
