#!/bin/bash
# Mainline: CPU frequency scaling (cpufreq/gta8-cpufreq.c). Default = module; CPUFREQ=y builds it in.
#   module: make drivers/cpufreq/gta8-cpufreq.ko, then insmod gta8-cpufreq.ko stage=0|1|2
#   built in: bootarg gta8_cpufreq.stage=N (default 0 = log only)
# Config needed: see cpufreq/NOTES.md (all already on). The DT snippet is optional; it goes in ml-make-dts.sh after
# the thermal one.
# Undo: cd ~/code/mainline && rm drivers/cpufreq/gta8-cpufreq.c && sed -i '/gta8-cpufreq/d' drivers/cpufreq/Makefile
set -e
C=/path/to/gta8-mainline/mainline/cpufreq
cd "${ML_TREE:-$HOME/code/mainline}"
tr -d '\r' < $C/gta8-cpufreq.c > drivers/cpufreq/gta8-cpufreq.c
sed -i '/gta8-cpufreq/d' drivers/cpufreq/Makefile
if [ "$CPUFREQ" = y ]; then K=y; else K=m; fi
echo "obj-$K += gta8-cpufreq.o" >> drivers/cpufreq/Makefile
echo "CPUFREQ_ADDED ($K)"
