#!/bin/bash
# Make ~/code/ml-gpu-user/slim: only what gpu-proof/eglinfo/kmscube/peglgears need,
# with libLLVM (170 MB, only used by llvmpipe/CPU paths) replaced by a stub .so.
# Also compiles gpu-proof. Run after build-gpu-user.sh.  FULL=1 keeps the real libLLVM.
set -euo pipefail
W=~/code/ml-gpu-user
FULLROOT=$W/root SR=$W/sysroot OUT=$W/slim
SRC=${SRC:-$W/src}
CC=aarch64-linux-gnu-gcc
mkdir -p "$W/build"; cd "$W/build"

# --- compile gpu-proof against the Alpine musl sysroot ---
INC="-nostdinc -isystem $SR/usr/include"
$CC -O2 -Wall $INC -c "$SRC/gpu-proof.c" -o gpu-proof.o
$CC -nostdlib -nostartfiles -o gpu-proof "$SR/usr/lib/crt1.o" "$SR/usr/lib/crti.o" gpu-proof.o \
    -L"$SR/usr/lib" -lEGL -lGLESv2 -lgbm -lc "$($CC -print-libgcc-file-name)" "$SR/usr/lib/crtn.o" \
    -Wl,--allow-shlib-undefined -Wl,-dynamic-linker,/alpine/lib/ld-musl-aarch64.so.1 -Wl,--hash-style=both
aarch64-linux-gnu-strip gpu-proof
cp gpu-proof "$FULLROOT/usr/bin/gpu-proof"

# --- LLVM stub ---
LLVM=$FULLROOT/usr/lib/libLLVM.so.23.1
GAL=$(ls $FULLROOT/usr/lib/libgallium-*.so)
others=$(ls $FULLROOT/usr/lib/libstdc++.so.6.* $FULLROOT/usr/lib/libgcc_s.so.1 $FULLROOT/lib/ld-musl-aarch64.so.1)
python3 - "$GAL" "$LLVM" $others > llvmstub.S <<'PY'
import subprocess, sys
def syms(f):
    out = subprocess.run(["readelf", "--dyn-syms", "-W", f], capture_output=True, text=True).stdout
    for l in out.splitlines():
        p = l.split()
        if len(p) >= 8 and p[0].endswith(":") and p[0][:-1].isdigit():
            yield p[7].split("@")[0], p[3], int(p[2], 0) if p[2].startswith("0x") else int(p[2]), p[6], p[4]
gal, llvm, others = sys.argv[1], sys.argv[2], sys.argv[3:]
und = {n for n, t, s, ndx, b in syms(gal) if ndx == "UND"}
taken = set()
for o in others:
    taken |= {n for n, t, s, ndx, b in syms(o) if ndx != "UND"}
nf = no = 0
print('\t.text\n\t.globl __llvm_stub_hit\n\t.hidden __llvm_stub_hit\n__llvm_stub_tramp:\n\tmov x0, x16\n\tb __llvm_stub_hit')
for n, t, s, ndx, b in syms(llvm):
    if ndx == "UND" or n not in und or n in taken:
        continue
    und.discard(n)
    if t == "FUNC" or t == "IFUNC":
        print(f'\t.section .rodata.str1.1,"aMS",%progbits,1\n.Ls{nf}:\n\t.asciz "{n}"')
        print(f'\t.text\n\t.globl {n}\n\t.type {n},%function\n{n}:\n\tadrp x16, .Ls{nf}\n\tadd x16, x16, :lo12:.Ls{nf}\n\tb __llvm_stub_tramp')
        nf += 1
    elif t == "OBJECT":
        print(f'\t.data\n\t.balign 16\n\t.globl {n}\n\t.type {n},%object\n\t.size {n},{max(s,8)}\n{n}:\n\t.zero {max(s,8)}')
        no += 1
    elif t == "TLS":
        print(f'\t.section .tbss,"awT",%nobits\n\t.balign 16\n\t.globl {n}\n\t.type {n},%tls_object\n\t.size {n},{max(s,8)}\n{n}:\n\t.zero {max(s,8)}')
        no += 1
print(f"/* {nf} functions, {no} objects */")
print(f"stub stats: {nf} functions, {no} objects", file=sys.stderr)
PY
cat > llvmstub-hit.c <<'C'
#include <unistd.h>
#include <string.h>
/* Any call into the LLVM stub means Mesa tried a CPU/JIT path (llvmpipe, draw-llvm).
 * Say so loudly and return 0; the GPU (panfrost) path never gets here. */
long __llvm_stub_hit(const char *name)
{
	static int n;
	static const char m[] = "llvm-stub: called ";
	if (n++ < 20) {
		write(2, m, sizeof m - 1);
		write(2, name, strlen(name));
		write(2, "\n", 1);
	}
	return 0;
}
C
$CC -O2 $INC -fPIC -c llvmstub-hit.c -o llvmstub-hit.o
$CC -c llvmstub.S -o llvmstub.o
$CC -shared -nostdlib -o libLLVM-stub.so llvmstub.o llvmstub-hit.o -Wl,-soname,libLLVM.so.23.1 \
    -L"$SR/usr/lib" -lc -Wl,--allow-shlib-undefined
aarch64-linux-gnu-strip libLLVM-stub.so

# --- slim tree: closure of NEEDED from the entry points ---
rm -rf "$OUT"; mkdir -p "$OUT/lib" "$OUT/usr/lib/dri" "$OUT/usr/lib/gbm" "$OUT/usr/bin"
cp -a "$FULLROOT/lib/ld-musl-aarch64.so.1" "$FULLROOT/lib/libc.musl-aarch64.so.1" "$OUT/lib/"
entries="usr/bin/gpu-proof usr/bin/eglinfo usr/bin/kmscube usr/bin/peglgears usr/bin/es2_info usr/lib/gbm/dri_gbm.so usr/lib/dri/libdril_dri.so"
declare -A seen
find_lib() { for d in lib usr/lib; do [ -e "$FULLROOT/$d/$1" ] && { echo "$d/$1"; return; }; done; echo "MISSING $1" >&2; }
add() {
  local rel=$1; [ -n "${seen[$rel]:-}" ] && return; seen[$rel]=1
  # copy symlink chain + target
  local p=$rel
  while [ -L "$FULLROOT/$p" ]; do mkdir -p "$OUT/$(dirname $p)"; cp -a "$FULLROOT/$p" "$OUT/$p"; p=$(dirname $p)/$(readlink "$FULLROOT/$p"); p=$(realpath -m --relative-to=/ /$p); done
  mkdir -p "$OUT/$(dirname $p)"
  if [ "$(basename $p)" = libLLVM.so.23.1 ] && [ -z "${FULL:-}" ]; then cp libLLVM-stub.so "$OUT/$p"; return; fi
  cp -a "$FULLROOT/$p" "$OUT/$p"
  for n in $(readelf -d "$FULLROOT/$p" 2>/dev/null | awk '/NEEDED/{gsub(/[][]/,"",$5); print $5}'); do
    [ "$n" = libc.musl-aarch64.so.1 ] && continue
    l=$(find_lib $n); [ -n "$l" ] && add "$l"
  done
}
for e in $entries; do add $e; done
ln -sf libdril_dri.so "$OUT/usr/lib/dri/panfrost_dri.so"
cp -a "$FULLROOT/usr/share" "$OUT/usr/" 2>/dev/null; rm -rf "$OUT/usr/share"/{man,doc,X11,xkeyboard-config-2,fonts,glib-2.0,gir-1.0,locale,hwdata,mime} 2>/dev/null || true
mkdir -p "$OUT/usr/share/glvnd/egl_vendor.d"
cp -a "$SRC/run-gpu-proof.sh" "$OUT/run-gpu-proof.sh"; chmod +x "$OUT/run-gpu-proof.sh"
echo "== slim tree:"; du -sh "$OUT"; (cd "$OUT"; find . -type f -size +1M -exec du -h {} + | sort -h)
PY_STATUS=ok
