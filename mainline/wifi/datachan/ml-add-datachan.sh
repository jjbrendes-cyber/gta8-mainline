#!/bin/bash
# Mainline Wi-Fi: data-channel fix for unisoc-wcn (ADMA-layout rx, gpio-32 driven drain, CP wakeup, AT + loopcheck,
# rich datachan logging) - see wifi/datachan/NOTES.md. Run AFTER wifi/ml-add-wcn.sh (it patches the copy in the tree).
# Idempotent: does nothing if already applied (ml-add-wcn.sh re-copies pristine files, so just run both again).
# ML=<tree> to target a scratch copy (default ~/code/mainline).
# Undo: cd ~/code/mainline && rm -f drivers/misc/unisoc-wcn/wcn_data.c && tr -d '\r' < /path/to/gta8-mainline/mainline/wifi/ml-add-wcn.sh | bash
set -e
D=/path/to/gta8-mainline/mainline/wifi/datachan
cd "${ML:-$HOME/code/mainline}"
W=drivers/misc/unisoc-wcn
[ -f $W/wcn_boot.c ] || { echo "unisoc-wcn not in the tree - run wifi/ml-add-wcn.sh first"; exit 1; }
if grep -q 'wcn_data.o' $W/Makefile && [ -f $W/wcn_data.c ]; then
	echo DATACHAN_ALREADY; exit 0
fi
rm -f $W/wcn_data.c	# leftover from an earlier run whose other files were re-copied
for p in $D/patches/*.patch; do
	tr -d '\r' < $p | patch -p1 --forward --no-backup-if-mismatch -s || { echo "PATCH FAILED: $p"; exit 1; }
done
echo DATACHAN_ADDED
