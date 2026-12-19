#!/bin/bash
# Git Bash: pick a prebuilt variant (base, drm, gpu, uwe) for the next jump-test.sh run.
P=/path/to/scratch/push
[ -f $P/variants/$1/Image-ml ] || { echo "no variant $1"; ls $P/variants; exit 1; }
cp $P/variants/$1/Image-ml $P/variants/$1/ums512-gta8-test.dtb $P/ && echo "using variant $1"
