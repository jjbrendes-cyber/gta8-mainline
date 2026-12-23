#!/bin/sh
# Heat protection: clean power off when a chip sensor reads >= 105 C three times in a row (every 2 s).
# Readings above 150 C are treated as a broken sensor and only logged once.
Z=$(ls -d /sys/class/thermal/thermal_zone* 2>/dev/null); [ -n "$Z" ] || { echo "distro: heat-guard: NO SENSORS" > /dev/kmsg; exit 0; }
echo "distro: heat-guard: watching $(echo $Z | wc -w) sensors" > /dev/kmsg; n=0; bad=0
while :; do
  sleep 2; max=0; name=
  for z in $Z; do
    t=; read -r t < $z/temp 2>/dev/null || continue
    [ -n "$t" ] || continue
    if [ "$t" -gt 150000 ]; then [ $bad = 0 ] && echo "distro: heat-guard: $(cat $z/type) reads $t, ignored" > /dev/kmsg; bad=1; continue; fi
    [ "$t" -gt $max ] && { max=$t; name=$z; }
  done
  if [ $max -ge 105000 ]; then n=$((n+1)); echo "distro: heat-guard: $(cat $name/type) $max ($n/3)" > /dev/kmsg; else n=0; fi
  [ $n -ge 3 ] && { echo "distro: heat-guard: TOO HOT, powering off" > /dev/kmsg; poweroff; sleep 60; n=0; }
done
