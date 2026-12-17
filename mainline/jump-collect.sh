#!/bin/bash
# jump-collect.sh N : wait for the tablet to come back after a jump and report (second half of jump-test.sh)
# PC side: jump-test.sh N "label"  - ships the current WSL build as Image-testN, jumps, waits, reports.
N=$1; LABEL=$2
KEY=~/.ssh/gta8_ed25519; O="-i $KEY -o BatchMode=yes -o ConnectTimeout=6 -o StrictHostKeyChecking=no"
pick() { for a in 10.15.19.82 TABLET_TAILSCALE_IP; do timeout 15 ssh $O phablet@$a true 2>/dev/null && { echo $a; return; }; done; }
sleep 20
for i in $(seq 1 90); do A=$(pick); [ -n "$A" ] && break; sleep 4; done
[ -n "$A" ] || { echo "HANG? tablet not back after ~7 min"; exit 2; }
echo "back at $(date +%T) via $A"
ssh $O phablet@$A "uname -v; printf 'initrd-start '; od -An -tx1 /proc/device-tree/chosen/linux,initrd-start | tr -d ' \n'; echo; cut -d' ' -f1 /proc/uptime
 echo '' | sudo -S -p '' sh -c 'tr -d \"\\r\" < /proc/last_kmsg > /home/phablet/kexec-work/last_kmsg-kexec-test$N.txt; chown phablet /home/phablet/kexec-work/last_kmsg-kexec-test$N.txt'
 L=~/kexec-work/last_kmsg-kexec-test$N.txt; B=\$(grep -n 'Bye!' \$L | tail -1 | cut -d: -f1); echo \"bye-line \$B of \$(wc -l < \$L)\"
 grep -nE 'gta8-kexec|gta8-dbg|Bad mode|Kernel panic|Internal error|Unable to handle' \$L | tail -n 12 | cut -c1-190
 P=\$(grep -nE 'Bad mode|Kernel panic|Internal error|Unable to handle' \$L | awk -F: -v b=\${B:-0} '\$1>b{print \$1; exit}'); [ -n \"\$P\" ] && { echo '--- before crash'; sed -n \"\$((P-14)),\$((P+1))p\" \$L | cut -c1-190; }"
