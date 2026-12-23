#!/bin/bash
# test-cases.sh NAME: one independent case on its own disk copy (run several in parallel). Prints PASS/FAIL lines.
S=/path/to/gta8-mainline/mainline/distro/persist/test-persist.sh; B=~/code/ml-distro
export TD=$B/qp-$1; H='export PATH=/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin; q() { echo "QT: $*" > /dev/kmsg; }; i=0; while ! pgrep dropbear >/dev/null && [ $i -lt 15 ]; do sleep 1; i=$((i+1)); done; '
W='sync; q ready; '
case $1 in
prep) bash $S prep; exit;;
esac
[ $1 = full ] || { rm -rf $TD; mkdir -p $TD; cp -a --sparse=always $B/qp-prep/. $TD/; }
r() { bash $S run "$@"; }
case $1 in
off)   # save, restart, still there?, power off, clean?
  echo "$H"'q "ro boot=$(cat /sys/class/block/vda1/ro) ud=$(cat /sys/class/block/vda2/ro)"; touch /media/userdata/x 2>/dev/null && q "UD WRITABLE - BAD" || q "ud view read-only OK"; q "$(storage | tr "\n" " ")"; echo hello-jake > /root/hello; sleep 1; reboot' | r 1 60
  echo "$H"'q "after restart: $(cat /root/hello)"; q "hostkeys $(ls /etc/dropbear | wc -l)"; poweroff' | r 2 60 | grep -E "QT|persist|shutdown|power|ended|killed"; bash $S check;;
cut)   # power loss in the middle of heavy writing, twice
  echo "$H"'echo safe > /root/hello; sync; q ready; while :; do dd if=/dev/urandom of=/root/big bs=64k count=800 2>/dev/null; cp /root/big /home/jake/b2; done' | r 1 32 | grep -E "QT|persist|killed|error"
  echo "$H"'q "after power cut: $(cat /root/hello)"; while :; do dd if=/dev/urandom of=/root/big2 bs=64k count=500 2>/dev/null; rm /root/big2; done' | r 2 32 | grep -E "QT|persist|killed|error"
  echo "$H"'q "after 2nd cut: $(cat /root/hello)"; reboot' | r 3 60 | grep -E "QT|persist|shutdown|error|ended"; bash $S check;;
more)  # broken saved layer -> RAM-only desktop; off switch; error flag; leftover from an interrupted creation
  P=$TD/p; pt() { dd if=$TD/disk.img of=$P bs=1M skip=10 conv=sparse status=none; for c in "$@"; do debugfs -w -R "$c" $P 2>/dev/null; done; dd if=$P of=$TD/disk.img bs=1M seek=10 conv=notrunc status=none; rm $P; }
  N='q "$(storage | tr "\n" " ")"; '; F='QT|persist:|ended|FALLBACK|initramfs|mkdata: cre'
  echo junk > $TD/j; pt "write $TD/j user-data/phablet/gta8-data.img.new"
  echo "$H$N"'rm -rf /media/alpine-rw/work /media/alpine-rw/upper.x; q "leftover: $(ls /media/userdata/user-data/phablet | tr "\n" " ")"; mount -o remount,rw /media/alpine-rw; mkdir -p /media/alpine-rw/x; : > /media/alpine-rw/work; sync; echo b > /proc/sysrq-trigger' | r 1 60 | grep -E "$F"
  echo "$H$N"'reboot' | r 2 45 | grep -E "$F"
  pt "write $TD/j user-data/phablet/gta8-persist.off"; echo "$H$N"'reboot' | r 3 45 | grep -E "$F"
  pt "rm user-data/phablet/gta8-persist.off" "set_super_value state 3"; echo "$H$N"'reboot' | r 4 45 | grep -E "$F";;
layer) # saved copy of busybox is broken: the overlay mounts but cannot start -> second try RAM-only in the same start
  echo "$H"'U=/media/alpine-rw/upper; mkdir -p $U/bin; echo x > $U/bin/busybox.t; chmod 644 $U/bin/busybox.t; mv $U/bin/busybox.t $U/bin/busybox; sync; echo b > /proc/sysrq-trigger' | r 1 60 | grep -E "persist:|ended"
  echo "$H"'q "$(storage | tr "\n" " ")"; reboot' | r 2 60 | grep -E "QT|persist:|ended|overlay|initramfs|FALLBACK";;
big)   # the real 8 GB size
  rm -rf $TD; BIG=8192 SMALL=4096 UD=13000 bash $S prep | tail -1; echo "$H"'q "$(storage | tr "\n" " ")"; reboot' | r 1 90 | grep -E "QT|persist:|mkdata|shutdown|ended"; UD=13000 bash $S check | grep rc=; rm -rf $TD;;
safe)  # 3 starts that die early -> safe mode -> next start saves again
  for n in 1 2 3; do echo "$H" | r $n 9 | grep -E "persist:" | tail -1; done
  echo "$H"'q "$(storage | tr "\n" " ")"; reboot' | r 4 60 | grep -E "QT|persist|saving|ended"
  echo "$H"'q "$(storage | tr "\n" " ")"; reboot' | r 5 60 | grep -E "QT|persist|saving|ended"; bash $S check | grep rc=;;
full)  # not enough room -> RAM only, still boots
  UD=700 bash $S prep | tail -1; echo "$H"'q "$(storage | tr "\n" " ")"; q "leftovers: $(ls /media/userdata/user-data/phablet | tr "\n" " ")"; reboot' | r 1 60 | grep -E "QT|persist|mkdata|saving|ended"; UD=700 bash $S check | grep rc=;;
esac
