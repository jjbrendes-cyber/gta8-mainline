# sourced by boot.sh / session.sh
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
log() {
  echo "distro: $*" > /dev/kmsg 2>/dev/null
  echo "$(cut -d' ' -f1 /proc/uptime 2>/dev/null) $*" >> /run/distro.log 2>/dev/null
}
# bootargs: gta8.renderer=pixman|gles2 (gles2 = Mali via panfrost renderD128)  gta8.gpuproof=0|1
# bootargs: gta8.wm=sway|weston  gta8.user=jake|root  gta8.rotate=0|90|180|270  gta8.scale=N
#           gta8.hold=SECONDS (0 = never reboot)  gta8.telnet=0|1  gta8.distro_test=1 (qemu: dhcp on eth0)
WM=sway; DUSER=jake; RENDERER=pixman; GPUPROOF=1; ROTATE=0; SCALE=2; HOLD=540; TELNET=1; DTEST=0
for w in $(cat /proc/cmdline 2>/dev/null); do
  case "$w" in
    gta8.wm=*) WM=${w#*=} ;;
    gta8.user=*) DUSER=${w#*=} ;;
    gta8.rotate=*) ROTATE=${w#*=} ;;
    gta8.renderer=*) RENDERER=${w#*=} ;;
    gta8.gpuproof=*) GPUPROOF=${w#*=} ;;
    gta8.scale=*) SCALE=${w#*=} ;;
    gta8.hold=*) HOLD=${w#*=} ;;
    gta8.telnet=*) TELNET=${w#*=} ;;
    gta8.distro_test=*) DTEST=${w#*=} ;;
  esac
done
