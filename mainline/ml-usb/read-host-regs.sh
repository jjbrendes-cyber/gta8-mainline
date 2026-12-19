s() { echo '' | sudo -S -p '' "$@"; }
lsmod | grep -q gta8_rdump || s insmod ~/kexec-work/gta8_rdump.ko
rd() { s sh -c "printf '0x$1 0x$2' > /proc/gta8_rdump"; s cat /proc/gta8_rdump; }
echo "== musb 0x00-0x7f (POWER @0x01, DEVCTL @0x60)"; rd 5fff0000 80
echo "== musb 0x340 (OTG_EXT_CSR @0x34b)"; rd 5fff0340 10
echo "== aon 0x200 (OTG_PHY_CTRL @0x208)"; rd 327d0200 10
echo "== anlg g2 0x50-0x7f (UTMI_CTL1 @58, CTL2 @60, SEL_CFG_0 @74)"; rd 323b0050 30
cat /sys/class/typec/*/data_role /sys/class/typec/*/power_role 2>/dev/null
