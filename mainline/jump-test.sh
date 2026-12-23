#!/bin/bash
# PC side: jump-test.sh N "label"  - ships the current WSL build as Image-testN, jumps, waits, reports.
N=$1; LABEL=$2
KEY=~/.ssh/gta8_ed25519; O="-i $KEY -o BatchMode=yes -o ConnectTimeout=6 -o StrictHostKeyChecking=no"
[ -n "$RELAYCONF" ] && O="$O -F $RELAYCONF"   # RELAYCONF = ssh config that reaches the USB address through a relay machine
HERE=/path/to/gta8-mainline/mainline
PUSH=/path/to/scratch/push; mkdir -p $PUSH
# USB IPv6 link-local fallback: when Windows gets no IPv4 on the RNDIS link (seen Dec 17) and Tailscale is stuck
ll() { powershell.exe -NoProfile -Command '$i=(Get-NetAdapter | ?{$_.InterfaceDescription -match "NDIS based"} | select -First 1).ifIndex; if($i){Get-NetNeighbor -InterfaceIndex $i -AddressFamily IPv6 -ErrorAction SilentlyContinue | ?{$_.IPAddress -like "fe80*" -and $_.State -ne "Unreachable"} | select -First 1 | %{"$($_.IPAddress)%$i"}}' 2>/dev/null | tr -d '\r'; }
pick() { for a in 10.15.19.82 $(ll) TABLET_TAILSCALE_IP; do timeout 35 ssh $O phablet@$a true 2>/dev/null && { echo $a; return; }; done; }
A=$(pick); [ -n "$A" ] || { echo "TABLET UNREACHABLE"; exit 1; }
# Dec 18: never upload the big Image over Tailscale (stalls the tablet; test 109 first try) - stop instead
case $A in 100.64.*) [ -z "$ALLOW_TS_UPLOAD" ] && { echo "ONLY TAILSCALE REACHABLE - not uploading over Wi-Fi (set ALLOW_TS_UPLOAD=1 to force)"; exit 1; };; esac
case $A in *:*) SA="[$A]";; *) SA=$A;; esac
# Dec 20 (after test 132 jumped from a live Win95 shell): the tablet must match the clean-test baseline before any jump.
# PREFLIGHT=skip overrides (only with Jake's OK). Check: ~/kexec-work/preflight-baseline.sh (scripts\tab\preflight-baseline.sh).
if [ "$PREFLIGHT" != skip ]; then
  PF=$(timeout 60 ssh $O phablet@$A "bash ~/kexec-work/preflight-baseline.sh" 2>&1); echo "$PF" | grep -E '^(FAIL|warn)'
  echo "$PF" | tail -1 | grep -q 'PREFLIGHT PASS' || { echo "PREFLIGHT FAILED - not jumping (fix the tablet state, or PREFLIGHT=skip with Jake's OK)"; exit 1; }
  echo "preflight: PASS"
fi
if [ -n "$ML" ]; then  # ML=1: mainline test - ships push/Image-ml + ums512-gta8-test.dtb, no UT initrd, PMIC wdt kept on
  cp $PUSH/Image-ml $PUSH/Image-test$N; cp $PUSH/ums512-gta8-test.dtb $PUSH/dtb-test$N.dtb
  scp -q $O $PUSH/dtb-test$N.dtb phablet@$SA:kexec-work/ || exit 1
  # RSTOFF=1 (Dec 19): let tablet-jump.sh send "watchdog rstoff" (PMIC reset off) so mainline can run past ~160-480 s;
  # hang safety is then only mainline's own AP-watchdog failsafe (gta8_failsafe=N). The next normal boot re-arms the PMIC wdt.
  if [ "$RSTOFF" = 1 ]; then ssh $O phablet@$A "touch ~/kexec-work/no-initrd-test$N; rm -f ~/kexec-work/keep-pmic-wdt-test$N"
  else ssh $O phablet@$A "touch ~/kexec-work/no-initrd-test$N ~/kexec-work/keep-pmic-wdt-test$N"; fi
else
echo "cp ~/code/kexec-build/KERNEL_OBJ/arch/arm64/boot/Image /path/to/push/Image-test$N" | wsl -d gta8-build -- bash -s
fi
SHA=$(sha256sum $PUSH/Image-test$N | cut -d' ' -f1); echo "image sha $SHA via $A"
scp -q $O $PUSH/Image-test$N $HERE/tablet-jump.sh phablet@$SA:kexec-work/ || exit 1
ssh $O phablet@$A "sed -i 's/\r$//' ~/kexec-work/tablet-jump.sh; ls ~/kexec-work/Image-test* | grep -v 'test$N\$' | head -n -1 | xargs -r rm -f; echo '' | sudo -S -p '' bash ~/kexec-work/tablet-jump.sh $N $SHA '$LABEL'" || exit 1
echo "jumped at $(date +%T)"; sleep 40
for i in $(seq 1 150); do A=$(pick); [ -n "$A" ] && break; sleep 4; done
[ -n "$A" ] || { echo "HANG? tablet not back after ~7 min"; exit 2; }
echo "back at $(date +%T) via $A"
timeout 60 ssh $O phablet@$A "uname -v; printf 'initrd-start '; od -An -tx1 /proc/device-tree/chosen/linux,initrd-start | tr -d ' \n'; echo; cut -d' ' -f1 /proc/uptime
 echo '' | sudo -S -p '' sh -c 'tr -d \"\\r\" < /proc/last_kmsg > /home/phablet/kexec-work/last_kmsg-kexec-test$N.txt; chown phablet /home/phablet/kexec-work/last_kmsg-kexec-test$N.txt'
 L=~/kexec-work/last_kmsg-kexec-test$N.txt; B=\$(grep -n 'Bye!' \$L | tail -1 | cut -d: -f1); echo \"bye-line \$B of \$(wc -l < \$L)\"
 grep -anE 'gta8-mlinit|gta8-seclog|Linux version|gta8-kexec|gta8-dbg|Bad mode|Kernel panic|Internal error|Unable to handle' \$L | tail -n 12 | cut -c1-190
 P=\$(grep -nE 'Bad mode|Kernel panic|Internal error|Unable to handle' \$L | awk -F: -v b=\${B:-0} '\$1>b{print \$1; exit}'); [ -n \"\$P\" ] && { echo '--- before crash'; sed -n \"\$((P-14)),\$((P+1))p\" \$L | cut -c1-190; }"
