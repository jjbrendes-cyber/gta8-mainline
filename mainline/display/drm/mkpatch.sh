#!/bin/bash
# Regenerate 0001-drm-sprd-ums512-gta8.patch from src/ (the edited "b" side) against
# the pristine HEAD of ~/code/mainline (the "a" side). Read-only for ~/code/mainline.
set -euo pipefail
D=$(cd "$(dirname "$(readlink -f "$0")")" && pwd)
ML=${ML:-$HOME/code/mainline}
OUT=$D/0001-drm-sprd-ums512-gta8.patch
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
mkdir -p "$T/a" "$T/b"
cd "$D/src"
find . -type f | sed 's#^\./##' | sort | while read -r f; do
	mkdir -p "$T/b/$(dirname "$f")"
	tr -d '\r' < "$f" > "$T/b/$f"
	if git -C "$ML" cat-file -e "HEAD:$f" 2>/dev/null; then
		mkdir -p "$T/a/$(dirname "$f")"
		git -C "$ML" show "HEAD:$f" > "$T/a/$f"
	fi
done
cd "$T"
git diff --no-index --no-color a b \
	| sed -e 's#^diff --git a/a/\(.*\) b/b/#diff --git a/\1 b/#' -e 's#^diff --git a/b/\(.*\) b/b/#diff --git a/\1 b/#' \
	      -e 's#^--- a/a/#--- a/#' -e 's#^+++ b/b/#+++ b/#' > "$OUT" || true
echo "wrote $OUT ($(grep -c '^diff --git' "$OUT") files, $(wc -l < "$OUT") lines)"
