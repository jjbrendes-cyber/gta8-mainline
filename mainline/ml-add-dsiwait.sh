#!/bin/bash
# Screen commands (backlight 0x51) leave only in the blanking of a frame (16.7 ms), but sprd_dsi.c waited 5 ms:
# 80 of 100 brightness writes came back as -110 (measured Dec 22). Wait up to 50 ms, sleeping. After ml-add-drm.sh.
# Undo: remove its line from ml-build.sh (ml-add-drm.sh puts the file back by itself).
set -e
cd "${ML:-$HOME/code/mainline}"
python3 - <<'PY'
import re
p='drivers/gpu/drm/sprd/sprd_dsi.c'; s=open(p).read()
for fn in ('dsi_wait_tx_payload_fifo_empty','dsi_wait_tx_cmd_fifo_empty'):
    a=s.index('static int %s('%fn); b=s.index('\n}\n',a); f=s[a:b]
    if 'usleep_range' in f: continue
    assert f.count('i < 5000;')==1 and f.count('udelay(1);')==1
    s=s[:a]+f.replace('i < 5000;','i < 500;').replace('udelay(1);','usleep_range(100, 200);\t/* gta8: goes out once per frame */')+s[b:]
open(p,'w').write(s)
PY
[ "$(grep -c 'goes out once per frame' drivers/gpu/drm/sprd/sprd_dsi.c)" = 2 ] && echo DSIWAIT_ADDED
