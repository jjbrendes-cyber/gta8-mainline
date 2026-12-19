#!/bin/bash
# Add bootargs to a build variant's dtb (Dec 18; replaces the scratchpad addargs.sh).
# usage (Git Bash): bash variant-args.sh <variant> "arg1 arg2 ..."
# Keeps <variant>/ums512-gta8-test.dtb.orig as the clean copy, so re-running replaces earlier extras.
# Runs fdtget/fdtput inside WSL from a script file (inline $(fdtget) through wsl -- bash -c mangled bootargs once).
set -e
V=/path/to/push/variants/$1
EXTRA="$2"
T=$(mktemp /path/to/scratch/va.XXXX.sh)
cat > $T <<IN
set -e
cd $V
[ -f ums512-gta8-test.dtb.orig ] || cp ums512-gta8-test.dtb ums512-gta8-test.dtb.orig
cp ums512-gta8-test.dtb.orig ums512-gta8-test.dtb
B="\$(fdtget ums512-gta8-test.dtb.orig /chosen bootargs)"
fdtput -t s ums512-gta8-test.dtb /chosen bootargs "\$B $EXTRA"
echo "bootargs now \$(fdtget ums512-gta8-test.dtb /chosen bootargs | tr ' ' '\n' | grep -c .) entries:"
fdtget ums512-gta8-test.dtb /chosen bootargs | tr ' ' '\n' | grep -E 'failsafe|rdinit|gta8\.|gta8_musb|sgm|uwe|bt'
IN
tr -d '\r' < $T | MSYS_NO_PATHCONV=1 wsl -d gta8-build -- bash -s
rm -f $T
