#!/bin/sh
# Hub plugged in -> hub mode; hub gone -> laptop mode. Reads the USB-C chip once a second (typec_state 5 = hub/device).
# "usb-mode hub|laptop" by hand pauses this until "usb-mode auto" or a restart.
P=/sys/module/gta8_musb/parameters; D=/sys/bus/platform/drivers/gta8-musb; G=/sys/kernel/config/usb_gadget/g1/UDC
[ -r $P/typec_state ] || exit 0
DEV=$(ls $D | grep -E '^[0-9a-f]+\.usb|usb@' | head -n1); fails=0; tried=0; idle=0; gone=0
# Hub with its own charger (gta8-pd.ko): we charge from it but are still "device". Most hubs swap that by themselves.
# If not: no computer has set us up after 6 s, so ask once per plug-in to become host (a charger just says no).
pd_ask_host() {
  T=/sys/class/typec/port0
  [ -e $T-partner ] || { tried=0; idle=0; return; }
  [ $tried = 0 ] && grep -q '\[sink\]' $T/power_role && grep -q '\[device\]' $T/data_role &&
    grep -q yes $T-partner/supports_usb_power_delivery && ! grep -q '^configured' /sys/class/udc/*/state 2>/dev/null ||
    { idle=0; return; }
  idle=$((idle+1)); [ $idle -ge 6 ] || return
  tried=1; echo host 2>/dev/null > $T/data_role && r=ok || r=refused
  echo "distro: usb-auto: asked the hub to make us USB host: $r" > /dev/kmsg
}
while :; do
  sleep 1
  [ -f /run/usb-mode.manual ] && continue
  [ -d /sys/module/gta8_pd ] && pd_ask_host
  read -r s < $P/typec_state || continue
  read -r m < $P/mode || continue
  [ "$s" = -1 ] && continue
  want=laptop; [ "$s" = 5 ] && want=hub
  # the hub's charger was pulled: it drops off for a second and comes back as state 5 -> stay in hub mode for 3 s
  if [ -d /sys/module/gta8_pd ] && [ "$want:$m" = laptop:host ]; then gone=$((gone+1)); [ $gone -ge 3 ] || continue; else gone=0; fi
  ok=1; [ -e "$D/$DEV" ] || ok=0          # a switch that failed halfway is tried again
  u=; read -r u < $G; [ "$m" != host ] && [ -z "$u" ] && ok=0
  case "$want:$m" in hub:host) [ $ok = 1 ] && continue ;; hub:*) ;; laptop:host) ;; *) [ $ok = 1 ] && continue ;; esac
  sleep 0.5; read -r s2 < $P/typec_state   # still so? (not just a loose plug)
  case "$want:$s2" in hub:5) ;; hub:*|laptop:5|laptop:-1) continue ;; esac
  [ $fails -ge 5 ] && { sleep 30; }
  echo "distro: usb-auto: typec state $s2 -> $want" > /dev/kmsg
  if /usr/local/bin/usb-mode -q $want; then fails=0; else fails=$((fails+1)); sleep 10; fi
done
