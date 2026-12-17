#!/bin/bash
# Mainline: GPU power/clock shim (gpu/gta8-gpu.c, built in) for panfrost.
# Undo: cd ~/code/mainline && rm drivers/misc/gta8-gpu.c && sed -i '/gta8-gpu/d' drivers/misc/Makefile
set -e
G=/path/to/gta8-mainline/mainline/gpu
cd ~/code/mainline
tr -d '\r' < $G/gta8-gpu.c > drivers/misc/gta8-gpu.c
grep -q gta8-gpu drivers/misc/Makefile || echo 'obj-y += gta8-gpu.o' >> drivers/misc/Makefile
echo GPU_ADDED
