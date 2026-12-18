#!/bin/bash
# Apply the Tab A8 DRM/KMS display patch (sprd ums512 DPU/DSI/D-PHY + HX83102E panel)
# to ~/code/mainline. Idempotent: does nothing if already applied.
# NOT hooked into ml-build.sh. Config symbols: see config.fragment; DT: dt-snippet.dtsi.
#
# UNDO: git -C ~/code/mainline apply -R /path/to/gta8-mainline/mainline/display/drm/0001-drm-sprd-ums512-gta8.patch
set -euo pipefail
D=$(cd "$(dirname "$(readlink -f "$0")")" && pwd)
ML=${ML:-$HOME/code/mainline}
P=$D/0001-drm-sprd-ums512-gta8.patch

if git -C "$ML" apply --reverse --check "$P" 2>/dev/null; then
	echo "ml-add-drm: already applied"
elif git -C "$ML" apply --check "$P"; then
	git -C "$ML" apply "$P"
	echo "ml-add-drm: applied $(grep -c '^diff --git' "$P") files"
else
	# An older version of this patch may be applied (e.g. the pre-test-69 one): put the
	# files this patch touches back to HEAD (only this patch touches them), then apply.
	echo "ml-add-drm: patch does not apply as-is; resetting its files to HEAD and retrying"
	for f in $(grep '^+++ b/' "$P" | sed 's#^+++ b/##'); do
		if git -C "$ML" cat-file -e "HEAD:$f" 2>/dev/null; then
			git -C "$ML" checkout HEAD -- "$f"
		else
			rm -f "$ML/$f"
		fi
	done
	if git -C "$ML" apply --check "$P"; then
		git -C "$ML" apply "$P"
		echo "ml-add-drm: applied $(grep -c '^diff --git' "$P") files (after reset)"
	else
		echo "ml-add-drm: patch does not apply (tree changed?)" >&2
		exit 1
	fi
fi
