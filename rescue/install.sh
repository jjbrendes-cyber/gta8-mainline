#!/bin/bash
# Run on the tablet as phablet: installs gta8-net-rescue (files must be in ~/rescue/). Logs to ~/CHANGELOG.md.
set -e
P='echo "" | sudo -S -p ""'
sudo_() { echo '' | sudo -S -p '' "$@"; }
cd ~/rescue
for f in gta8-net-rescue.sh gta8-net-rescue.service gta8-net-rescue.timer; do sed -i 's/\r$//' $f; done
bash -n gta8-net-rescue.sh
sudo_ mount -o remount,rw /
sudo_ install -m 755 gta8-net-rescue.sh /usr/local/sbin/gta8-net-rescue.sh
sudo_ install -m 644 gta8-net-rescue.service gta8-net-rescue.timer /etc/systemd/system/
sudo_ mount -o remount,ro / || true
sudo_ systemctl daemon-reload
sudo_ systemctl enable --now gta8-net-rescue.timer
systemctl list-timers --no-pager | grep net-rescue
echo "- $(date '+%F %T') Claude Code (desktop): installed gta8-net-rescue.timer: reboots after 15 min unreachable (gateway silent or Tailscale offline, no ssh session). Disable: touch ~/.no-net-rescue. Undo: sudo systemctl disable --now gta8-net-rescue.timer; remount rw; rm /etc/systemd/system/gta8-net-rescue.{service,timer} /usr/local/sbin/gta8-net-rescue.sh" >> ~/CHANGELOG.md
echo RESCUE_INSTALLED
