#!/bin/sh
# Light meter: is the panel physically lit? (idea: desktop-chat note 4)
# Runs ON THE TABLET under mainline (busybox or Alpine). Toggles the backlight via
# /sys/module/gta8_disp/parameters/brightness and averages the fuel-gauge current per phase.
# A clean, repeatable step between dark and bright phases = the backlight draws power = lit.
# Uses current_avg: current_now is broken on sc2730 (bogus -1.09e9 values; mainline calc bug). Test 66: dark ~+1 mA, bl 4095 ~-270 mA.
# Usage: sh lightmeter.sh [cycles=3] [secs=8]
C=${1:-3}; S=${2:-8}
BL=/sys/module/gta8_disp/parameters/brightness; MAX=4095
# DRM build: the panel driver registers a standard backlight device instead
[ -w "$BL" ] || { B=$(ls -d /sys/class/backlight/* 2>/dev/null | head -n1); [ -n "$B" ] && { BL=$B/brightness; MAX=$(cat $B/max_brightness); }; }
PS=$(ls -d /sys/class/power_supply/*fgu* 2>/dev/null | head -n1)
[ -w "$BL" ] || { echo "LIGHTMETER: no $BL (needs gta8-disp brightness param or /sys/class/backlight)"; exit 1; }
[ -r "$PS/current_avg" ] || { echo "LIGHTMETER: no fuel-gauge current_avg"; exit 1; }
OLD=$(cat $BL)
avg() {  # sample current_avg (uA) every 0.25 s for $S s after 1 s settle
  sleep 1; n=0; t=0; end=$(( $(cut -d. -f1 /proc/uptime) + S ))
  while [ $(cut -d. -f1 /proc/uptime) -lt $end ]; do
    v=$(cat $PS/current_avg 2>/dev/null) && { t=$((t + v)); n=$((n + 1)); }; sleep 0.25
  done
  [ $n -gt 0 ] && echo $((t / n / 1000)) || echo NA
}
R=""; i=0
while [ $i -lt $C ]; do
  echo 0 > $BL; d=$(avg)
  echo $MAX > $BL; b=$(avg)
  echo "cycle $i: dark ${d} mA, bright ${b} mA, step $((b - d)) mA"
  R="$R $((b - d))"; i=$((i + 1))
done
echo $OLD > $BL
# verdict: every step at least 60 mA in the same direction (current_avg sign = charge/discharge)
ok=1; for s in $R; do a=${s#-}; [ $a -ge 60 ] || ok=0; done
pos=0; neg=0; for s in $R; do [ $s -gt 0 ] && pos=$((pos+1)); [ $s -lt 0 ] && neg=$((neg+1)); done
[ $pos -ne $C ] && [ $neg -ne $C ] && ok=0
[ $ok = 1 ] && echo "LIGHTMETER: LIT (steps:$R mA)" || echo "LIGHTMETER: UNCLEAR/DARK (steps:$R mA)"
