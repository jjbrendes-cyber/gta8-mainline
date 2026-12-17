#!/bin/bash
# WSL: fetch Ubuntu noble arm64 busybox-static from the official ports archive, check its sha256 against
# the signed-by-apt Packages index, unpack to ~/code/bb-arm64 (untrusted-data dir, not executed on the PC).
set -e
D=~/code/bb-arm64; rm -rf $D; mkdir -p $D; cd $D
M=http://ports.ubuntu.com/ubuntu-ports
for pocket in noble-updates noble; do
  curl -fsSL $M/dists/$pocket/main/binary-arm64/Packages.xz | xz -d > Packages.$pocket || continue
  awk '/^Package: busybox-static$/{p=1} p&&/^Filename:/{f=$2} p&&/^SHA256:/{s=$2} p&&/^$/{print f, s; exit}' Packages.$pocket > pick.txt
  [ -s pick.txt ] && break
done
read F S < pick.txt; echo "deb $F"
curl -fsSL -o bb.deb $M/$F
echo "$S  bb.deb" | sha256sum -c -
dpkg-deb -x bb.deb root
file root/bin/busybox
echo BB_OK
