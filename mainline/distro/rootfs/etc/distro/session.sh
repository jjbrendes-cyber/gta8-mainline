#!/bin/sh
# Starts the touch desktop on the panel (inittab respawn; loops itself, gives up after repeated fast failures).
# sway (wlroots, pixman renderer on simpledrm) + foot terminal + wvkbd on-screen keyboard;
# fallback weston (drm backend, pixman) + weston-terminal. Logs: /run/<wm>-<user>.log, summary in dmesg "distro:".
. /etc/distro/common.sh
[ -f /run/session.gaveup ] && exec sleep 2147483647
kmscard() { for c in /sys/class/drm/card[0-9]*-*; do [ -e "$c/status" ] && { basename $c | sed 's/-.*//'; return; }; done; }   # first card with a connector (simpledrm card0 or sprd DRM card2)
for i in $(seq 1 20); do KC=$(kmscard); [ -n "$KC" ] && break; sleep 1; done
[ -n "$KC" ] || { log "no display card with a connector - no desktop"; touch /run/session.gaveup; exec sleep 2147483647; }
log "display card: $KC"

mkconf() {   # $1 = wm; writes /run/distro/<wm>.conf for the current ROTATE/SCALE
  mkdir -p /run/distro
  # Touch: NO calibration matrix - sway maps touch to the output and applies the output transform itself (test 87: Jake tapped D -> D with identity; any rotation matrix double-rotated it).
  case "$ROTATE" in 90) T=90; WT=rotate-90; M="";; 180) T=180; WT=rotate-180; M="";;
                    270) T=270; WT=rotate-270; M="";; *) T=normal; WT=normal; M="";; esac
  if [ "$1" = sway ]; then
    KBD=$(command -v wvkbd-mobintl || command -v wvkbd-deskintl || true)
    {
      echo "xwayland disable"
      echo "output * bg #008080 solid_color"
      echo "output * scale $SCALE"
      echo "output * transform $T"
      [ -n "$M" ] && echo "input type:touch calibration_matrix $M"
      echo "font pango:DejaVu Sans 10"
      echo "default_border pixel 3"
      echo "seat * hide_cursor 3000"
      echo "focus_follows_mouse no"
      echo "exec foot"
      [ -x /usr/local/bin/desktop ] && [ ! -e /etc/no-desktop ] && echo "exec /usr/local/bin/desktop"   # Debian + Chicago95; off: touch /etc/no-desktop
      [ -n "$KBD" ] && echo "exec $KBD -L 220 -H 280"
      printf '%s\n' 'bar {' '  position top' '  font pango:DejaVu Sans 11' '  status_command /etc/distro/status.sh' '}'
      echo "bindsym Mod4+Return exec foot"
      echo "bindsym Mod4+q kill"
      echo "bindsym XF86PowerOff exec /usr/local/bin/power-menu"
      echo "bindsym Mod4+k exec pkill -USR1 -f wvkbd"
    } > /run/distro/sway.conf
  else
    O=$(for c in /sys/class/drm/$KC-*; do [ -e "$c/status" ] && basename $c | sed "s/^$KC-//"; done | head -n1)
    {
      echo "[core]"; echo "idle-time=0"; echo "require-input=false"
      echo "[shell]"; echo "background-color=0xff008080"; echo "panel-position=top"; echo "locking=false"
      echo "[output]"; echo "name=${O:-Unknown-1}"; echo "transform=$WT"; echo "scale=$SCALE"
      echo "[launcher]"; echo "icon=/usr/share/weston/icon_terminal.png"; echo "path=/usr/bin/weston-terminal"
      [ -x /usr/libexec/weston-keyboard ] && { echo "[input-method]"; echo "path=/usr/libexec/weston-keyboard"; }
      echo "[autolaunch]"; echo "path=/usr/bin/weston-terminal"
    } > /run/distro/weston.ini
  fi
}

run_wm() {   # $1 = wm, $2 = user; returns the compositor's exit status
  W=$1; U=$2
  UID_=$(id -u "$U" 2>/dev/null) || { log "no user $U"; return 1; }
  RD=/run/user/$UID_; mkdir -p $RD; chown "$U" $RD; chmod 700 $RD
  HM=$(awk -F: -v u="$U" '$1==u{print $6}' /etc/passwd); [ -d "$HM" ] || HM=/tmp
  mkconf "$W"
  L=/run/$W-$U.log; : > $L; chown "$U" $L 2>/dev/null
  if [ "$W" = sway ]; then
    CMD="exec sway -c /run/distro/sway.conf"
  else
    CMD="exec weston --backend=drm --renderer=pixman --shell=desktop -c /run/distro/weston.ini"
  fi
  RDEV=""; [ "$RENDERER" = gles2 ] && RDEV="WLR_RENDER_DRM_DEVICE=/dev/dri/renderD128"; RDEV="$RDEV WLR_DRM_DEVICES=/dev/dri/$KC"
  log "starting $W as $U, renderer $RENDERER (log $L)"
  su -s /bin/sh "$U" -c "export HOME=$HM USER=$U XDG_RUNTIME_DIR=$RD XDG_SESSION_TYPE=wayland LIBSEAT_BACKEND=seatd \
      WLR_RENDERER=$RENDERER $RDEV WLR_NO_HARDWARE_CURSORS=1 WLR_LIBINPUT_NO_DEVICES=1 LANG=C.UTF-8 \
      PATH=/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin; cd; $CMD" >> $L 2>&1 &
  P=$!
  # report when the Wayland socket shows up (= compositor is running)
  ( for i in $(seq 1 60); do ls $RD/wayland-* >/dev/null 2>&1 && { log "$W up: $(ls $RD | grep wayland | head -n1)"
      [ "$DTEST" = 1 ] && { sleep 15; tail -n 15 $L | while read -r l; do log "  $W log: $(echo "$l" | cut -c1-160)"; done; }; break; }; sleep 1; done ) &
  wait $P; RC=$?
  log "$W ($U) exited rc=$RC; last log lines:"
  tail -n 12 $L | while read -r l; do log "  $W: $(echo "$l" | cut -c1-200)"; done
  return $RC
}

FAILS=0; TOTAL=0
while :; do
  T0=$(cut -d. -f1 /proc/uptime)
  run_wm "$WM" "$DUSER"
  T1=$(cut -d. -f1 /proc/uptime)
  if [ $((T1 - T0)) -lt 20 ]; then FAILS=$((FAILS+1)); TOTAL=$((TOTAL+1)); else FAILS=0; fi
  # fast failures: first try as root, then the other compositor, give up after 6
  if [ $FAILS -ge 2 ]; then
    if [ "$RENDERER" != pixman ]; then RENDERER=pixman; log "falling back to the pixman renderer"
    elif [ "$DUSER" != root ]; then DUSER=root; log "falling back to user root"
    elif [ "$WM" = sway ]; then WM=weston; DUSER=jake; log "falling back to weston"
    fi
    FAILS=0
  fi
  [ $TOTAL -ge 6 ] && { log "compositor keeps failing - giving up (console stays on fbcon; ssh/telnet still up)"; touch /run/session.gaveup; exec sleep 2147483647; }
  sleep 2
done
