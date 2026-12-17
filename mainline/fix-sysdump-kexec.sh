#!/bin/bash
# Unisoc sysdump64.h carries its own crash_setup_regs(); with CONFIG_KEXEC on, arm64 asm/kexec.h
# defines the same function -> redefinition error. Use the kernel's copy when KEXEC_CORE is set.
# Undo: cd ~/code/kernel-gta8 && git checkout drivers/soc/sprd/debug/sysdump/sysdump64.h
set -e
cd ~/code/kernel-gta8
F=drivers/soc/sprd/debug/sysdump/sysdump64.h
if ! grep -q GTA8_KEXEC_FIX $F; then
python3 - "$F" <<'PY'
import sys,re
p=sys.argv[1]; s=open(p).read()
start=s.index('/**\n * crash_setup_regs()')
fn=s.index('static inline void crash_setup_regs', start)
# end of function: first "\n}\n" after the asm block
end=s.index('\n}\n', s.index('"memory");', fn))+3
new=('/* GTA8_KEXEC_FIX */\n#ifdef CONFIG_KEXEC_CORE\n#include <asm/kexec.h>\n#else\n'
     + s[start:end] + '#endif\n')
s=s[:start]+new+s[end:]
open(p,'w').write(s)
PY
fi
git diff --stat

# Fix 2: sprd_vmcoreinfo.c is a copy of kernel/crash_core.c (+ a Samsung minidump hook).
# With KEXEC -> CRASH_CORE=y the kernel's own copy is built, so skip the sprd copy.
# Undo: git checkout drivers/soc/sprd/debug/sysdump/Makefile
M=drivers/soc/sprd/debug/sysdump/Makefile
if ! grep -q 'GTA8_KEXEC_FIX' $M; then
  sed -i 's|^obj-$(CONFIG_SPRD_MINI_SYSDUMP) += sprd_vmcoreinfo.o|# GTA8_KEXEC_FIX\nifndef CONFIG_CRASH_CORE\nobj-$(CONFIG_SPRD_MINI_SYSDUMP) += sprd_vmcoreinfo.o\nendif|' $M
fi
git diff --stat

# Fix 3: sysdump.c defines crash_notes, which kexec_core.c also defines. Use the kernel's with KEXEC_CORE.
# Undo: git checkout drivers/soc/sprd/debug/sysdump/sysdump.c
C=drivers/soc/sprd/debug/sysdump/sysdump.c
if ! grep -q 'GTA8_KEXEC_FIX' $C; then
  sed -i 's|^note_buf_t __percpu \*crash_notes;$|/* GTA8_KEXEC_FIX */\n#ifdef CONFIG_KEXEC_CORE\nextern note_buf_t __percpu *crash_notes;\n#else\nnote_buf_t __percpu *crash_notes;\n#endif|' $C
  grep -c GTA8_KEXEC_FIX $C
fi
git diff --stat

# Fix 4: with the sprd copy skipped, sysdump.c still reads vmcoreinfo_data/size. Make the kernel's
# own (static in crash_core.c) visible. Undo: git checkout kernel/crash_core.c
K=kernel/crash_core.c
if ! grep -q 'GTA8_KEXEC_FIX' $K; then
  sed -i 's|^static unsigned char \*vmcoreinfo_data;$|/* GTA8_KEXEC_FIX: non-static for sprd sysdump */\nunsigned char *vmcoreinfo_data;|; s|^static size_t vmcoreinfo_size;$|size_t vmcoreinfo_size;|' $K
  grep -nE '^(unsigned char \*vmcoreinfo_data|size_t vmcoreinfo_size);' $K
fi
git diff --stat
