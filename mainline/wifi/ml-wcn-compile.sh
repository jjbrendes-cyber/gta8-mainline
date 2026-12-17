#!/bin/bash
# Compile check for unisoc-wcn (W=1). Leaves ~/code/mainline as found: if the driver was already
# installed (ml-build.sh runs ml-add-wcn.sh), it stays installed (with the current sources); else it is removed.
G=/path/to/gta8-mainline/mainline/wifi
cd ~/code/mainline
git status --short > /tmp/wcn-before.txt
WAS=0; grep -q 'unisoc-wcn/' drivers/misc/Makefile && [ -d drivers/misc/unisoc-wcn ] && WAS=1
tr -d '\r' < $G/ml-add-wcn.sh | bash
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- W=1 drivers/misc/unisoc-wcn/ 2>&1 | grep -v '^  [A-Z]' | tail -n 60
echo "MAKE_RC=${PIPESTATUS[0]}"
if [ $WAS = 0 ]; then
	rm -rf drivers/misc/unisoc-wcn && sed -i '/unisoc-wcn/d' drivers/misc/Makefile
else
	rm -f drivers/misc/unisoc-wcn/*.o drivers/misc/unisoc-wcn/.*.cmd drivers/misc/unisoc-wcn/*.a drivers/misc/unisoc-wcn/modules.order
fi
git status --short > /tmp/wcn-after.txt
diff /tmp/wcn-before.txt /tmp/wcn-after.txt && echo "STATUS_UNCHANGED (was installed: $WAS)"
