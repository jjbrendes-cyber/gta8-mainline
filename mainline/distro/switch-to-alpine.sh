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
DISTRO_IMGS="user-data/phablet/alpine.sqfs phablet/alpine.sqfs alpine.sqfs"

distro_log() { echo "distro: $*" > /dev/kmsg 2>/dev/null; echo "distro: $*"; }

distro_undo() {   # reverse order; ignore errors
  umount /distro/root 2>/dev/null; umount /distro/rw 2>/dev/null; umount /distro/sq 2>/dev/null
  [ -n "$DISTRO_LOOP" ] && losetup -d "$DISTRO_LOOP" 2>/dev/null
  umount /distro/ud 2>/dev/null
}

distro_try() {
  local w dev img wait i u p c moved d a m given
  grep -q 'gta8\.distro=alpine' /proc/cmdline 2>/dev/null || return 0
  [ "$$" = 1 ] || { distro_log "not PID 1 (switch_root needs it) - skipping"; return 1; }
  dev=""; img=""; wait=25; DISTRO_LOOP=""
  for w in $(cat /proc/cmdline); do
    case "$w" in
      gta8.distro_dev=*) dev=${w#*=}; dev=${dev#/dev/} ;;
      gta8.distro_img=*) img=${w#*=}; img=${img#/} ;;
      gta8.distro_wait=*) wait=${w#*=} ;;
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
  [ -b "/dev/$p" ] && blockdev --setro "/dev/$p" 2>/dev/null
  blockdev --setro "/dev/$dev" || { distro_log "blockdev --setro /dev/$dev failed"; return 1; }
  [ "$(cat /sys/class/block/$dev/ro 2>/dev/null)" = 1 ] || { distro_log "/dev/$dev not read-only - refusing"; return 1; }
  distro_log "userdata = /dev/$dev (disk $p), ro=$(cat /sys/class/block/$dev/ro), $(( $(cat /sys/class/block/$dev/size) / 2048 )) MiB"
  mkdir -p /distro/ud /distro/sq /distro/rw /distro/root
  mount -t ext4 -o ro,noload "/dev/$dev" /distro/ud || { distro_log "mount ext4 ro,noload /dev/$dev failed"; distro_undo; return 1; }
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
  # 4. overlay: squashfs lower + tmpfs upper (all writes stay in RAM)
  mount -t tmpfs -o mode=755,size=40% tmpfs /distro/rw || { distro_log "tmpfs failed"; distro_undo; return 1; }
  mkdir -p /distro/rw/upper /distro/rw/work
  mount -t overlay overlay -o lowerdir=/distro/sq,upperdir=/distro/rw/upper,workdir=/distro/rw/work /distro/root \
    || { distro_log "overlay mount failed (CONFIG_OVERLAY_FS?)"; distro_undo; return 1; }
  [ -x /distro/root/bin/busybox ] || { distro_log "overlay has no /bin/busybox"; distro_undo; return 1; }
  # keep the lower mounts visible inside Alpine (read-only userdata at /media/userdata)
  mkdir -p /distro/root/media/userdata /distro/root/media/alpine-lower /distro/root/media/alpine-rw /distro/root/run
  mount -t tmpfs -o mode=755,nosuid,nodev tmpfs /distro/root/run
  echo "img=$c dev=/dev/$dev loop=$DISTRO_LOOP" > /distro/root/run/distro-switched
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
  mount --move /distro/ud /distro/root/media/userdata
  mount --move /distro/sq /distro/root/media/alpine-lower
  mount --move /distro/rw /distro/root/media/alpine-rw
  echo "distro: exec switch_root -> Alpine /sbin/init" > /distro/root/dev/kmsg
  exec switch_root /distro/root /sbin/init
}

distro_try || distro_log "staying in the busybox initramfs"
