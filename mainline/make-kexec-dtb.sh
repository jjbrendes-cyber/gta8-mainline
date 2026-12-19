#!/bin/bash
# make-kexec-dtb.sh N : take the tablet's live device-tree (/sys/firmware/fdt), disable nodes that can't
# work after kexec, push as ~/kexec-work/dtb-testN.dtb (tablet-jump.sh passes it to kexec --dtb).
# The tablet's real boot is unaffected: this dtb is only used for RAM-only jump tests.
# Disabled (why):
#   /soc/ap-apb/spi@70800000 - SPI0 (grip sensor). Its clock-enable bit (0x71000000 bit5) can't be set by
#     Linux (tested with gta8_regpoke: bits 5,6,30 locked), only by the bootloader; the old kernel clears it -> SError.
#   /trusty/virtio - Trusty (secure OS) IPC: the old kernel's virtio session is still open, start returns
#     -31, then tipc_virtio_remove -> trusty_virtio_del_vqs NULL deref (driver error-path bug). (test 11)
#   Camera (MM domain) nodes: MM clocks are skipped after kexec (fix-clk-kexec-pd v3), so camera drivers
#     get ERR_PTR clocks and crash (test 12, dcam module at 26 s).
#   Video codec (VSP), camera/jpg/vsp IOMMUs + DVFS, camera flash IC: same MM power domain; an Android
#     media service called sprd_cam_pw_on via the VSP -> NULL deref (test 13, 47 s).
#   (tests 16-17 only, now RE-ENABLED: fix-wcn-kexec-reset.sh cold-resets the chip instead) Wi-Fi/BT/FM (WCN chip on sdio@71200000): not re-initialised after kexec (CP2 assert, SDIO CMD52 errors
#     that flood the log ring). Disabled until we restart the chip properly. (test 15)
#     + Bluetooth tty (sprd-mtty) and GNSS ctl: they call into the disabled chip driver -> NULL deref (test 16).
N=$1; KEY=~/.ssh/gta8_ed25519; O="-i $KEY -o BatchMode=yes -o ConnectTimeout=6"
A=10.15.19.82; ssh $O phablet@$A true 2>/dev/null || A=TABLET_TAILSCALE_IP
T=/path/to/scratch/push
ssh $O phablet@$A "echo '' | sudo -S -p '' cat /sys/firmware/fdt" > $T/fdt-live.dtb || exit 1
cat > $T/dtb-edit.sh <<'WSL'
set -e
cd /path/to/push
D=dtb-test$1.dtb
cp fdt-live.dtb $D
for n in /soc/ap-apb/spi@70800000 /trusty/virtio \
  /soc/mm/csi00@62300000 /soc/mm/csi01@62400000 /soc/mm/csi02@62500000 /soc/mm/dcam@62900000 \
  /soc/mm/isp@62000000 /soc/mm/cpp@62800000 /soc/mm/jpg-codec@62700000 /soc/mm/fd@62a00000 /soc/mm/mm_domain \
  /soc/ap-apb/i2c@70400000/sensor-main3@6c /soc/ap-apb/i2c@70400000/sensor-main2@20 /soc/ap-apb/i2c@70400000/sensor-sub2@6e \
  /soc/ap-apb/i2c@70300000/sensor-sub@5a /soc/ap-apb/i2c@70300000/sensor-main@20 \
  /soc/mm/iommu@6290f000 /soc/mm/iommu@62700300 /soc/ap-ahb/video-codec@20500000 /soc/ap-ahb/iommu@20500000 \
  /soc/ap-apb/i2c@70700000/flash-ic@63 /dcam-if-dvfs /dcam-axi-dvfs /jpg-dvfs /vsp-dvfs \
  ; do
  fdtput -t s $D $n status disabled
  echo "disabled: $n ($(fdtget $D $n status))"
done
# test 19: jumped kernel locked up in sprd_console_putchar (UART 0x70100000 dead after kexec) ->
# drop the serial console + earlycon from bootargs (no serial cable anyway; last_kmsg still works)
B=$(fdtget -t s $D /chosen bootargs | tr ' ' '\n' | grep -vE '^(console=ttyS|earlycon=)' | tr '\n' ' ' | sed 's/ $//')
# test 22: the serial console still came up via /chosen/stdout-path -> delete it, and point the console at tty0
fdtput -d $D /chosen stdout-path 2>/dev/null || true
fdtput -t s $D /chosen bootargs "$B console=tty0${2:+ $2}"
echo "stdout-path left: $(fdtget -t s $D /chosen stdout-path 2>/dev/null || echo none)"
echo "bootargs console entries left: $(fdtget -t s $D /chosen bootargs | tr ' ' '\n' | grep -c -E 'console=ttyS|earlycon')"
ls -l $D
WSL
tr -d "\r" < $T/dtb-edit.sh | wsl -d gta8-build -- bash -s -- $N "$EXTRA" || exit 1
scp -q $O $T/dtb-test$N.dtb phablet@$A:kexec-work/ && echo "dtb-test$N pushed"
