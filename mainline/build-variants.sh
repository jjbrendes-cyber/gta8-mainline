#!/bin/bash
# Git Bash: build the 4 morning test variants and keep each in push/variants/<name>/ (Image-ml + dtb).
# Use one: bash use-variant.sh <name>  (copies it to push/ for jump-test.sh). Ends in the default tree state.
cd "$(dirname "$0")"
P=/path/to/scratch/push
for v in drm:DISP=drm gpu:GPU=1 uwe:WIFI=uwe base:; do
  n=${v%%:*}; e=${v#*:}
  (echo "export $e"; tr -d '\r' < ml-build.sh) | MSYS_NO_PATHCONV=1 wsl -d gta8-build -- bash -s > ml-build-$n.log 2>&1
  if grep -q ML_BUILD_OK ml-build-$n.log; then mkdir -p $P/variants/$n; cp $P/Image-ml $P/ums512-gta8-test.dtb $P/variants/$n/; echo "$n OK $(du -m $P/variants/$n/Image-ml | cut -f1) MB"; else echo "$n FAILED (ml-build-$n.log)"; fi
done
