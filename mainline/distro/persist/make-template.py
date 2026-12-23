#!/usr/bin/env python3
"""make-template.py OUT SIZE_MIB: empty ext4 (features a 4.14 kernel also understands) -> sparse template for gta8-mkdata."""
import os, struct, subprocess, sys
out, mib = sys.argv[1], int(sys.argv[2]); img = out + '.img'
if os.path.exists(img): os.unlink(img)
with open(img, 'wb') as f: f.truncate(mib << 20)
subprocess.run(['mke2fs', '-q', '-t', 'ext4', '-L', 'gta8-data', '-m', '1', '-J', 'size=64', '-O', '^orphan_file,^metadata_csum_seed',
                '-E', 'lazy_itable_init=0,lazy_journal_init=0,nodiscard', img], check=True)
B = 4096; ext = []; data = []; size = mib << 20
with open(img, 'rb') as f:
    pos = 0
    while pos < size:
        try: pos = os.lseek(f.fileno(), pos, os.SEEK_DATA)
        except OSError: break
        pos -= pos % B; end = os.lseek(f.fileno(), pos, os.SEEK_HOLE); f.seek(pos)
        while pos < end:
            b = f.read(B)
            if b.count(0) != len(b):
                if ext and ext[-1][0] + ext[-1][1] == pos: ext[-1][1] += B
                else: ext.append([pos, B])
                data.append(b)
            pos += B
with open(out, 'wb') as f:
    f.write(b'GTA8DAT1' + struct.pack('<QQ', size, len(ext)) + b''.join(struct.pack('<QQ', *e) for e in ext) + b''.join(data))
os.unlink(img); print(out, os.path.getsize(out), 'bytes,', len(ext), 'extents')
