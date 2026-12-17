#!/bin/bash
# WSL gta8-build: install the arm64 cross toolchain and fetch mainline Linux (stable, shallow) to ~/code/mainline.
set -e
sudo -n apt-get update -qq
sudo -n DEBIAN_FRONTEND=noninteractive apt-get install -y -qq gcc-aarch64-linux-gnu libelf-dev device-tree-compiler cpio >/dev/null
aarch64-linux-gnu-gcc --version | head -1
cd ~/code
if [ ! -d mainline ]; then
  git clone -q --depth 1 --branch linux-rolling-stable https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git mainline
fi
cd mainline; make kernelversion; ls arch/arm64/boot/dts/sprd/
echo GET_OK
