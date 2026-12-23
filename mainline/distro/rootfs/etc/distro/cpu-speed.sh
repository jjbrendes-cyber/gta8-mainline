#!/bin/sh
# Loads the processor speed driver at start, only if "cpu-speed small|normal|full" switched it on (/etc/gta8-cpu).
# /etc/gta8-cpu.running stays until a clean shutdown: if it is still there now, the last run crashed -> stay off.
. /etc/distro/common.sh
C=/etc/gta8-cpu; R=/etc/gta8-cpu.running; K=/lib/gta8/gta8-cpufreq.ko
[ -s $C ] || exit 0
[ -f $K ] || { log "cpu-speed: no speed driver in this image"; exit 0; }
[ -f /run/persist ] || { log "cpu-speed: files are not saved, not loading"; exit 0; }
if [ -f $R ]; then
  mv $C $C.off; rm -f $R; sync
  log "cpu-speed: the last run did not end cleanly, switched OFF ($(cat $C.off))"; exit 0
fi
case "$(cat $C)" in small) A="stage=1 big=0" ;; normal) A="stage=1" ;; full) A="stage=2" ;; *) log "cpu-speed: bad setting"; exit 0 ;; esac
[ "$1" = now ] || sleep 45      # let the start finish first
[ -s $C ] || exit 0             # switched off meanwhile
[ -d /sys/module/gta8_cpufreq ] && exit 0
cat $C > $R; sync
log "cpu-speed: loading, $A"
if insmod $K $A && ls /sys/devices/system/cpu/cpufreq/policy* >/dev/null 2>&1; then log "cpu-speed: on"
else   # do not try again at every start; if it stopped halfway, only a restart brings the normal speeds back
  rmmod gta8_cpufreq 2>/dev/null; mv $C $C.off; rm -f $R; sync; log "cpu-speed: did not start, switched OFF; restart to be sure of the normal speeds"; fi
