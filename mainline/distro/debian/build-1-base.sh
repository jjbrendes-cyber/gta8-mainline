# Debian 13 arm64 + Xfce + Chicago95 for the Tab A8 (runs as root in WSL gta8-build)
pkill -f archdl.sh; pkill -f 'curl.*ArchLinuxARM'; sleep 1; rm -rf /root/arch-gta8
set -e
export DEBIAN_FRONTEND=noninteractive
apt-get -o DPkg::Lock::Timeout=300 install -y -q mmdebstrap debian-archive-keyring qemu-user-static binfmt-support git zstd > /root/deb-apt.log 2>&1 || { tail -5 /root/deb-apt.log; exit 1; }
ls /proc/sys/fs/binfmt_misc | grep aarch64
W=/root/debian-gta8; mkdir -p $W; cd $W
[ -d Chicago95 ] || git clone -q --depth 1 https://github.com/grassmunk/Chicago95 Chicago95
ls Chicago95 Chicago95/Theme Chicago95/Icons Chicago95/Cursors Chicago95/Extras; echo CHICAGO_OK
P=xfce4,xfce4-terminal,xfce4-whiskermenu-plugin,xfce4-notifyd,xwayland,xdg-utils,dbus-x11,x11-xserver-utils,x11-utils,xinput,thunar,mousepad,ristretto,firefox-esr,onboard,libgl1-mesa-dri,mesa-utils,fonts-liberation,fonts-dejavu-core,gtk2-engines-pixbuf,adwaita-icon-theme,sudo,curl,git,nano,less,ca-certificates,locales,procps,iproute2,iputils-ping,openssh-client,xz-utils,python3,tmux
date +%T
mmdebstrap --arch=arm64 --variant=important --aptopt='APT::Install-Recommends "false"' --include=$P trixie root http://deb.debian.org/debian > mm.log 2>&1 || { tail -15 mm.log; exit 1; }
date +%T; du -sh root; echo DEBIAN_OK
