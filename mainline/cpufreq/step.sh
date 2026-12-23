#!/bin/bash
# PC side: find the speed that froze the tablet (Dec 22 21:33). ONE step per call. Needs Jake's yes and Jake nearby.
#   bash step.sh LIT_KHZ BIG_KHZ     TP=<root shell script, default scratchpad tp.sh>
# Order: 1716000 0 | 1820000 0 | 2002000 0 | (restart) 0 1482000 | 1536000 | 1742000 | 1872000 | 2002000, a restart between the big steps
# "0" = that cluster stays at its boot speed. The step log is /home/jake/speed-steps.txt on the tablet, synced before each step.
KO=/path/to/gta8-port/flash/mainline-1222i/ko/gta8-cpufreq-step.ko; TP=${TP:?path of tp.sh}
L=${1:?lit kHz}; B=${2:?big kHz}; [ "$L" = 0 ] && L=1; [ "$B" = 0 ] && B=1     # 1 = clamped up to the boot speed
W=$(sha256sum < $KO | cut -c1-64)
( echo "base64 -d > /tmp/step.ko <<'XEOF'"; base64 -w 200 $KO; echo XEOF; cat <<EOS
F=/home/jake/speed-steps.txt; C=/sys/devices/system/cpu/cpufreq
hot() { m=0; for t in /sys/class/thermal/thermal_zone*/temp; do read -r v < \$t && [ \$v -gt \$m ] && m=\$v; done; echo \$m; }
[ "\$(sha256sum < /tmp/step.ko | cut -c1-64)" = $W ] || { echo "ABORT: driver file"; exit 1; }
case "\$(uname -v)" in "#135 "*) ;; *) echo "ABORT: not image 1222i"; exit 1;; esac
[ -d /sys/module/gta8_cpufreq ] && { echo "ABORT: a speed driver is loaded"; exit 1; }
[ \$(hot) -lt 45000 ] || { echo "ABORT: too warm, \$(hot)"; exit 1; }
[ -f /run/persist ] || { echo "ABORT: files are not saved"; exit 1; }
echo "up \$(cut -d' ' -f1 /proc/uptime) trying cpu0-5 $L cpu6-7 $B" >> \$F; sync; sleep 1
insmod /tmp/step.ko stage=2 lit_max=$L big_max=$B; echo "insmod rc=\$?"; sleep 1
dmesg | grep gta8-cpufreq | grep -E "index [0-9]+: want|running|not registered|STAGE1|fail" | tail -16 | cut -c1-120
{ [ $L = 1 ] || [ -d \$C/policy0 ]; } && { [ $B = 1 ] || [ -d \$C/policy6 ]; } || { echo "   not running" >> \$F; sync; echo NOT_RUNNING; exit 1; }
echo "   self-test passed" >> \$F; sync
w=\$(head -c 4000000 /dev/zero | sha256sum | cut -c1-16); : > /tmp/st.bad; e=\$((\$(cut -d. -f1 /proc/uptime)+20))
for i in 1 2 3 4 5 6 7 8; do ( while [ \$(cut -d. -f1 /proc/uptime) -lt \$e ]; do [ "\$(head -c 4000000 /dev/zero | sha256sum | cut -c1-16)" = \$w ] || echo BAD >> /tmp/st.bad; done ) & done
sleep 14; echo "speeds \$(cat \$C/policy*/scaling_cur_freq | tr "\n" " ") hot \$(hot)"; wait
b=\$(wc -l < /tmp/st.bad); echo "   load done, wrong sums \$b, hot \$(hot)" >> \$F; sync; rmmod gta8_cpufreq; echo "rmmod rc=\$?"; tail -3 \$F; [ \$b = 0 ] && echo STEP_OK
EOS
) | TMO=${TMO:-55} bash $TP
