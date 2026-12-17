#!/bin/sh
# swaybar status line: battery (mainline sc27xx-fgu), usb0 state, clock
while :; do
  b=$(cat /sys/class/power_supply/*/capacity 2>/dev/null | head -n1)
  n=$(cat /sys/class/net/usb0/operstate 2>/dev/null)
  echo "${b:+bat $b%  }${n:+usb $n  }$(date +'%a %H:%M')  "
  sleep 30
done
