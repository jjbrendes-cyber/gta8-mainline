# switch-to-alpine.sh - SOURCED by the busybox /init (PID 1):  . /bin/switch-to-alpine.sh
# Only acts with the bootarg gta8.distro=alpine. Mounts the userdata partition READ-ONLY (ext4 ro,noload:
# no journal replay, block device set ro first), loop-mounts alpine.sqfs from it, puts an overlay with a tmpfs
# upper on top, moves /dev /proc /sys into it and switch_roots to Alpine's /sbin/init.
# On any failure it logs "distro: ..." to /dev/kmsg, undoes its mounts and RETURNS, so /init carries on
# (USB gadget + telnet as before). Busybox applets only; no `set -e`, no `exit` (this runs inside PID 1).
# Bootargs: gta8.distro=alpine            enable
#           gta8.distro_dev=mmcblk0pNN    skip the PARTNAME=userdata search
#           gta8.distro_img=path          image path inside the partition (default: see DISTRO_IMGS)
#           gta8.distro_wait=SECONDS      how long to wait for the partition (default 25)
#           gta8.persist=1                SAVE FILES (Dec 21): userdata read-write, everything Alpine writes goes into the
#                                         8 GB (or 4 GB) file user-data/phablet/gta8-data.img (created once). All other
#                                         partitions stay read-only. Any problem, or 3 starts in a row that did not
#                                         reach 2 minutes -> this start uses RAM only (safe mode), nothing is deleted.
DISTRO_IMGS="user-data/phablet/alpine.sqfs phablet/alpine.sqfs alpine.sqfs"

distro_log() { echo "distro: $*" > /dev/kmsg 2>/dev/null; echo "distro: $*"; }

DATA=user-data/phablet/gta8-data.img

# run a disk command that could hang (bad eMMC write, journal replay) without hanging PID 1: 0 ok, 1 failed, 2 still stuck
distro_guard() {
  local s=$1 i=0; shift; rm -f /persist/rc
  ( "$@" > /persist/log 2>&1; echo $? > /persist/rc.t; mv /persist/rc.t /persist/rc ) &
  while [ ! -f /persist/rc ]; do i=$((i + 1)); [ $i -gt $((s * 5)) ] && return 2; usleep 200000; done
  [ "$(cat /persist/rc)" = 0 ]
}

# rw userdata + loop ext4 at /distro/rw. Returns 1 with everything undone and userdata ro again = caller goes RAM-only.
distro_persist() {
  local dev=$1 disk=$2 b n t why
  PLOOP=""; why=""; PSTUCK=""; mkdir -p /persist
  # look first, read-only: off switch (a file UBports recovery can create) and the filesystem's own error flag
  blockdev --setro "/dev/$dev"
  if mount -t ext4 -o ro,noload "/dev/$dev" /distro/ud; then
    [ -e "/distro/ud/${DATA%/*}/gta8-persist.off" ] && why="switched off by the file gta8-persist.off"
    umount /distro/ud
  else why="userdata not readable"; fi
  n=$(dd if="/dev/$dev" bs=2 skip=541 count=1 2>/dev/null | hexdump -v -e '1/2 "%u"')     # s_state at 1024+58, bit 1 = errors
  case "$n" in ''|*[!0-9]*) n=2;; esac
  [ -z "$why" ] && [ $((n & 2)) != 0 ] && why="userdata is marked with errors (state $n)"
  for b in /sys/class/block/$disk/${disk}* /sys/class/block/${disk}boot*; do   # only userdata becomes writable
    [ -e "$b" ] || continue; n=${b##*/}; [ "$n" = "$dev" ] || blockdev --setro "/dev/$n" 2>/dev/null || distro_log "persist: could not write-protect $n"
  done
  [ -z "$why" ] && { blockdev --setrw "/dev/$disk" && blockdev --setrw "/dev/$dev" || why="setrw"; }
  [ -z "$why" ] && { distro_guard 60 mount -t ext4 -o rw,noatime,errors=remount-ro "/dev/$dev" /distro/ud
    case $? in 0) ;; 2) PSTUCK=1; why="userdata rw mount stuck";; *) why="mount userdata rw";; esac; }
  if [ -z "$why" ] && [ ! -f "/distro/ud/$DATA" ]; then
    why="create data file"
    if [ -d "/distro/ud/${DATA%/*}" ]; then
      for t in /persist/data-*.tpl; do    # data-1-8g first, then the smaller one
        [ -f "$t" ] || continue
        distro_guard 120 /bin/gta8-mkdata "$t" "/distro/ud/$DATA"
        case $? in 0) why="";; 2) PSTUCK=1; why="creating the data file is stuck"; break;; esac
        while read -r n; do distro_log "$n"; done < /persist/log
        [ -z "$why" ] && break
      done
    fi
  fi
  if [ -z "$why" ]; then
    PLOOP=$(losetup -f) && losetup "$PLOOP" "/distro/ud/$DATA" || { PLOOP=""; why="losetup"; }
  fi
  [ -z "$why" ] && { distro_guard 60 mount -t ext4 -o rw,noatime,errors=remount-ro "$PLOOP" /distro/rw
    case $? in 0) ;; 2) PSTUCK=1; why="data file mount stuck";; *) why="mount data file";; esac; }
  if [ -z "$why" ]; then
    n=$(cat /distro/rw/.boot-tries 2>/dev/null); case "$n" in ''|*[!0-9]*) n=0;; esac
    if [ "$n" -ge 3 ]; then why="safe mode: $n starts in a row failed; the next start tries again"; echo 2 > /distro/rw/.boot-tries; sync
    elif ! mkdir -p /distro/rw/upper /distro/rw/work || ! touch /distro/rw/upper; then why="data file not writable"
    else echo $((n + 1)) > /distro/rw/.boot-tries || distro_log "persist: start counter not written (data file full?)"; sync; fi
  fi
  [ -z "$why" ] && { distro_log "persist: ON, start try $((n + 1)), $(df -h /distro/rw | tail -n 1 | tr -s ' ')"; return 0; }
  distro_log "persist: OFF for this start - $why"; PWHY=$why
  [ -n "$PSTUCK" ] && return 2      # a disk command is stuck in the kernel: touch nothing more
  umount /distro/rw 2>/dev/null; [ -n "$PLOOP" ] && losetup -d "$PLOOP" 2>/dev/null; PLOOP=""
  umount /distro/ud 2>/dev/null; sync
  return 1
}

distro_undo() {   # reverse order; ignore errors
  umount /distro/root 2>/dev/null; umount /distro/rw 2>/dev/null; umount /distro/sq 2>/dev/null
  [ -n "$DISTRO_LOOP" ] && losetup -d "$DISTRO_LOOP" 2>/dev/null
  [ -n "$PLOOP" ] && losetup -d "$PLOOP" 2>/dev/null
  umount /distro/ud 2>/dev/null
}

distro_try() {
  local w dev img wait i u p c moved d a m given persist
  persist=0; [ -n "$PSKIP" ] || PWHY=""; PLOOP=""
  grep -q 'gta8\.distro=alpine' /proc/cmdline 2>/dev/null || return 0
  [ "$$" = 1 ] || { distro_log "not PID 1 (switch_root needs it) - skipping"; return 1; }
  dev=""; img=""; wait=25; DISTRO_LOOP=""
  for w in $(cat /proc/cmdline); do
    case "$w" in
      gta8.distro_dev=*) dev=${w#*=}; dev=${dev#/dev/} ;;
      gta8.distro_img=*) img=${w#*=}; img=${img#/} ;;
      gta8.distro_wait=*) wait=${w#*=} ;;
      gta8.persist=*) persist=${w#*=} ;;
    esac
  done
  for a in switch_root losetup blockdev; do
    command -v $a >/dev/null 2>&1 || { distro_log "busybox applet $a missing"; return 1; }
  done
  distro_log "looking for userdata (wait up to ${wait}s)"
  # 1. find the partition: GPT name "userdata" (PARTNAME in uevent) unless given
  i=0; given=$dev
  while :; do
    if [ -z "$given" ]; then
      for u in /sys/class/block/*/uevent; do
        grep -qx 'PARTNAME=userdata' "$u" 2>/dev/null && { dev=$(sed -n 's/^DEVNAME=//p' "$u"); break; }
      done
    fi
    [ -n "$dev" ] && [ -b "/dev/$dev" ] && break
    i=$((i + 1)); [ $i -gt "$wait" ] && { distro_log "no userdata partition after ${wait}s (dev='$dev')"; return 1; }
    sleep 1
  done
  # 2. read-only, enforced on the block layer first (disk + partition), then checked
  p=$(basename "$(dirname "$(readlink -f /sys/class/block/$dev)")")
  mkdir -p /distro/ud /distro/sq /distro/rw /distro/root
  [ -n "$PSKIP" ] && persist=0
  if [ "$persist" = 1 ]; then distro_persist "$dev" "$p"; persist=$?
    [ $persist = 2 ] && { distro_log "disk stuck - staying in the initramfs (USB shell)"; return 1; }
    [ $persist = 0 ] && { persist=1; PON=1; } || persist=0
  fi
  if [ "$persist" = 0 ]; then
  [ -b "/dev/$p" ] && blockdev --setro "/dev/$p" 2>/dev/null
  blockdev --setro "/dev/$dev" || { distro_log "blockdev --setro /dev/$dev failed"; return 1; }
  [ "$(cat /sys/class/block/$dev/ro 2>/dev/null)" = 1 ] || { distro_log "/dev/$dev not read-only - refusing"; return 1; }
  distro_log "userdata = /dev/$dev (disk $p), ro=$(cat /sys/class/block/$dev/ro), $(( $(cat /sys/class/block/$dev/size) / 2048 )) MiB"
  mount -t ext4 -o ro,noload "/dev/$dev" /distro/ud || { distro_log "mount ext4 ro,noload /dev/$dev failed"; distro_undo; return 1; }
  fi
  # 3. image
  img=${img:+$img }; c=""
  for i in $img $DISTRO_IMGS; do [ -f "/distro/ud/$i" ] && { c=$i; break; }; done
  [ -n "$c" ] || { distro_log "no image found (tried: $img$DISTRO_IMGS)"; distro_undo; return 1; }
  DISTRO_LOOP=$(losetup -f 2>/dev/null)
  if [ -n "$DISTRO_LOOP" ] && losetup -r "$DISTRO_LOOP" "/distro/ud/$c" 2>/dev/null; then
    mount -t squashfs -o ro "$DISTRO_LOOP" /distro/sq || { distro_log "mount squashfs $c failed (CONFIG_SQUASHFS + compressor?)"; distro_undo; return 1; }
  else
    DISTRO_LOOP=""
    mount -t squashfs -o ro,loop "/distro/ud/$c" /distro/sq || { distro_log "loop mount of $c failed"; distro_undo; return 1; }
  fi
  [ -f /distro/sq/etc/distro/boot.sh ] && [ -f /distro/sq/bin/busybox ] || { distro_log "$c is not our Alpine image"; distro_undo; return 1; }
  # 4. overlay: squashfs lower + tmpfs upper (all writes stay in RAM), or the data file as upper (persist)
  [ "$persist" = 1 ] || mount -t tmpfs -o mode=755,size=40% tmpfs /distro/rw || { distro_log "tmpfs failed"; distro_undo; return 1; }
  mkdir -p /distro/rw/upper /distro/rw/work
  mount -t overlay overlay -o lowerdir=/distro/sq,upperdir=/distro/rw/upper,workdir=/distro/rw/work /distro/root \
    || { distro_log "overlay mount failed (CONFIG_OVERLAY_FS?)"; distro_undo; return 1; }
  [ -x /distro/root/bin/busybox ] || { distro_log "overlay has no /bin/busybox"; distro_undo; return 1; }
  # our boot/session scripts travel in the initramfs (a RAM-only system cannot update alpine.sqfs); copied when different
  [ -d /distro-files ] && ( cd /distro-files && find . -type f | while read -r i; do
      cmp -s "$i" "/distro/root/$i" || { mkdir -p "/distro/root/${i%/*}"; cp "$i" "/distro/root/$i" && chown 0:0 "/distro/root/$i" && distro_log "updated ${i#.}"; }; done )
  # drivers fit one kernel only: remove those another image left in the saved layer
  for i in /distro/root/lib/gta8/*.ko; do [ -e "$i" ] && [ ! -e "/distro-files/lib/gta8/${i##*/}" ] && rm -f "$i" && distro_log "removed old ${i##*/}"; done
  # keep the lower mounts visible inside Alpine (read-only userdata at /media/userdata)
  mkdir -p /distro/root/media/userdata /distro/root/media/alpine-lower /distro/root/media/alpine-rw /distro/root/run
  mount -t tmpfs -o mode=755,nosuid,nodev tmpfs /distro/root/run
  echo "img=$c dev=/dev/$dev loop=$DISTRO_LOOP" > /distro/root/run/distro-switched
  if [ "$persist" = 1 ]; then   # saved copies of system files can hide newer ones after an image update: say so
    i=$(stat -c '%s-%Y' "/distro/ud/$c"); a=$(cat /distro/rw/.lower-id 2>/dev/null)
    [ -n "$a" ] && [ "$a" != "$i" ] && distro_log "persist: NOTE alpine.sqfs changed ($a -> $i) under the saved layer"
    [ "$a" = "$i" ] || echo "$i" > /distro/rw/.lower-id
  fi
  [ "$persist" = 1 ] && echo "loop=$PLOOP file=$DATA" > /distro/root/run/persist
  [ -n "$PWHY" ] && echo "$PWHY" > /distro/root/run/persist.off
  distro_log "image $c ($(( $(stat -c %s /distro/ud/$c) / 1048576 )) MiB) mounted, switching root"
  # 5. move the API filesystems (submounts like /sys/kernel/config and /dev/pts move along)
  moved=""
  for d in dev proc sys; do
    mkdir -p /distro/root/$d
    if mount --move /$d /distro/root/$d; then moved="$d $moved"
    else
      for m in $moved; do mount --move /distro/root/$m /$m; done   # put back what moved already
      echo "distro: mount --move /$d failed, back to initramfs" > /dev/kmsg 2>/dev/null
      umount /distro/root/run 2>/dev/null; distro_undo; return 1
    fi
  done
  if [ "$persist" = 1 ]; then   # Ubuntu Touch's files: visible read-only; the rw mount is root-only under /media/.ud
    mkdir -p /distro/root/media/.ud/rw; chmod 700 /distro/root/media/.ud
    mount --bind /distro/ud /distro/root/media/userdata && mount -o remount,bind,ro none /distro/root/media/userdata \
      || { umount /distro/root/media/userdata 2>/dev/null; echo "distro: read-only view of userdata failed - hidden" > /distro/root/dev/kmsg; }
    mount --move /distro/ud /distro/root/media/.ud/rw
  else mount --move /distro/ud /distro/root/media/userdata; fi
  mount --move /distro/sq /distro/root/media/alpine-lower
  mount --move /distro/rw /distro/root/media/alpine-rw
  echo "distro: exec switch_root -> Alpine /sbin/init" > /distro/root/dev/kmsg
  exec switch_root /distro/root /sbin/init
}

PSKIP=""; PON=""
distro_try || { [ -n "$PON" ] && { PSKIP=1; PWHY="the saved layer did not start"; distro_log "persist: $PWHY - trying again RAM-only"; distro_try; }; } \
  || distro_log "staying in the busybox initramfs"
