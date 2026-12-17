#!/bin/bash
# gta8-net-rescue: if the tablet is unreachable for a long time, restart it.
# Runs every minute from gta8-net-rescue.timer (as root). Counts consecutive "bad" minutes:
#   bad = Wi-Fi gateway doesn't answer ping  OR  Tailscale reports this node offline,
#   and nobody is logged in over ssh right now.
# After 15 bad minutes in a row (and >= 15 min uptime): log, sync, systemctl reboot; sysrq-b after 90 s if that hangs.
# Disable: touch /home/phablet/.no-net-rescue    Undo: systemctl disable --now gta8-net-rescue.timer;
#   rm /etc/systemd/system/gta8-net-rescue.{service,timer} /usr/local/sbin/gta8-net-rescue.sh  (/ is ro: remount rw first)
S=/run/gta8-net-rescue.count; L=/home/phablet/net-rescue.log; LIMIT=15
[ -e /home/phablet/.no-net-rescue ] && exit 0
up=$(cut -d. -f1 /proc/uptime); [ "$up" -lt 900 ] && { echo 0 > $S; exit 0; }
bad=0; why=""
gw=$(ip -4 route show default 2>/dev/null | awk '{print $3; exit}')
if [ -z "$gw" ] || ! ping -c 2 -W 3 "$gw" >/dev/null 2>&1; then bad=1; why="gateway ${gw:-none} silent"; fi
if command -v tailscale >/dev/null && timeout 10 tailscale status --self 2>/dev/null | head -1 | grep -q offline; then bad=1; why="$why tailscale offline"; fi
if ss -tn state established '( sport = :22 )' 2>/dev/null | tail -n +2 | grep -q .; then bad=0; fi
n=$(cat $S 2>/dev/null || echo 0)
if [ $bad -eq 1 ]; then n=$((n+1)); else n=0; fi
echo $n > $S
[ $n -eq 1 ] && echo "$(date '+%F %T') bad minute 1: $why" >> $L
if [ $n -ge $LIMIT ]; then
  echo "$(date '+%F %T') unreachable $n min ($why) -> reboot" >> $L
  sync; systemctl reboot &
  sleep 90; echo 1 > /proc/sys/kernel/sysrq; echo b > /proc/sysrq-trigger
fi
