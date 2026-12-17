#!/usr/bin/env python3
# Stream the rootfs as a tar with the ownership/modes it would have had if apk had run as root:
#  - everything root:root, mode from disk
#  - files/dirs apk records with non-default perms (a:/M: lines in lib/apk/db/installed, e.g. setuid doas 4755,
#    bbsuid 4111) get exactly those (usermode apk drops setuid and owners on disk)
#  - our overrides: /home/jake -> 1000:1000, /etc/shadow root:shadow 0640, /root 0700, /tmp 1777
# Usage: python3 -I mktar.py ROOT | sqfstar ...
import os, stat, sys, tarfile

root = sys.argv[1].rstrip('/')
perm = {}
cur_dir = None
with open(os.path.join(root, 'lib/apk/db/installed')) as f:
    for line in f:
        line = line.rstrip('\n')
        if line.startswith('F:'): cur_dir = line[2:]
        elif line.startswith('M:') and cur_dir is not None:
            u, g, m = line[2:].split(':')[:3]; perm[cur_dir] = (int(u), int(g), int(m, 8))
        elif line.startswith('R:'): cur_file = (cur_dir + '/' if cur_dir else '') + line[2:]
        elif line.startswith('a:'):
            u, g, m = line[2:].split(':')[:3]; perm[cur_file] = (int(u), int(g), int(m, 8))
        elif line == '': cur_dir = None

over = {'etc/shadow': (0, 42, 0o640), 'root': (0, 0, 0o700), 'tmp': (0, 0, 0o1777), 'var/tmp': (0, 0, 0o1777),
        'etc/doas.d/distro.conf': (0, 0, 0o600)}
def owner(rel, st):
    if rel in over: return over[rel]
    if rel == 'home/jake' or rel.startswith('home/jake/'):
        return (1000, 1000, stat.S_IMODE(st.st_mode))
    if rel in perm: return perm[rel]
    return (0, 0, stat.S_IMODE(st.st_mode))

skip = {'lib/apk/db/scripts.tar', 'lib/apk/db/scripts.tar.gz'}
out = tarfile.open(fileobj=sys.stdout.buffer, mode='w|', format=tarfile.PAX_FORMAT)
n = 0
for dp, dns, fns in os.walk(root):
    dns.sort(); fns.sort()
    for name in [''] + dns + fns if dp == root else dns + fns:
        p = os.path.join(dp, name) if name else dp
        rel = os.path.relpath(p, root)
        if rel == '.' and name == '':
            continue
        if rel in skip: continue
        st = os.lstat(p)
        ti = tarfile.TarInfo(rel)
        u, g, m = owner(rel, st)
        ti.uid, ti.gid, ti.mode, ti.mtime = u, g, m, int(st.st_mtime)
        ti.uname = ti.gname = ''
        if stat.S_ISLNK(st.st_mode):
            ti.type = tarfile.SYMTYPE; ti.linkname = os.readlink(p); out.addfile(ti)
        elif stat.S_ISDIR(st.st_mode):
            ti.type = tarfile.DIRTYPE; out.addfile(ti)
        elif stat.S_ISREG(st.st_mode):
            if not os.access(p, os.R_OK): os.chmod(p, st.st_mode | stat.S_IRUSR)   # e.g. bbsuid 0111 on disk
            ti.size = st.st_size
            with open(p, 'rb') as fh: out.addfile(ti, fh)
        else:
            continue
        n += 1
out.close()
print(f'mktar: {n} entries, {len(perm)} apk perm records', file=sys.stderr)
