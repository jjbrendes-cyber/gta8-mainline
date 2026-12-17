#!/bin/sh
# Called by mlinit/init.sh (busybox) after touchpaint: `/alpine/run-gpu-proof.sh &`
# Runs the Alpine Mesa userspace from /alpine without chroot and logs to /dev/kmsg.
A=${A:-/alpine}
WAIT=${GPU_PROOF_DELAY:-20}   # let touchpaint draw its bars first, then overwrite them
LOG=/tmp/gpu-proof.log
mkdir -p /tmp
export LD_LIBRARY_PATH=$A/usr/lib:$A/lib
export LIBGL_DRIVERS_PATH=$A/usr/lib/dri
export GBM_BACKENDS_PATH=$A/usr/lib/gbm
export __EGL_VENDOR_LIBRARY_DIRS=$A/usr/share/glvnd/egl_vendor.d
export MESA_SHADER_CACHE_DISABLE=true
export XDG_RUNTIME_DIR=/tmp
export EGL_LOG_LEVEL=${EGL_LOG_LEVEL:-warning}
LD=$A/lib/ld-musl-aarch64.so.1

klog() { while IFS= read -r l; do echo "gpu-proof: $l" > /dev/kmsg; echo "$l" >> $LOG; done; }
run() { "$LD" --library-path "$LD_LIBRARY_PATH" "$@" 2>&1; }

sleep "$WAIT"
echo "start (render node $(ls /dev/dri 2>/dev/null | tr '\n' ' '))" | klog
[ -e /dev/dri/renderD128 ] || { echo "FAIL no /dev/dri/renderD128" | klog; exit 1; }

# 1. the proof: GLES on renderD128, pixel check, 100-frame benchmark, copy frame to /dev/fb0
{ run "$A/usr/bin/gpu-proof" /dev/dri/renderD128; echo "gpu-proof exit=$?"; } | klog

# 2. eglinfo (brief) on the surfaceless platform = render node, after the proof so a crash can't hide it
{ run "$A/usr/bin/eglinfo" -B -p surfaceless; echo "eglinfo exit=$?"; } | grep -iE "exit=|version|vendor|renderer|driver|error|fail" | head -20 | klog
echo "done; full log $LOG" | klog
# (screen keeps the GPU image; nothing else draws on fb0 after this unless touchpaint does)
