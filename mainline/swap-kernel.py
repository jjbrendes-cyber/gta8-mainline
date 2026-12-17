#!/usr/bin/env python3
"""Swap only the kernel inside an Android boot image (header v2), keep everything else byte-identical.
usage: swap-kernel.py <orig boot.img> <new kernel (Image.gz)> <out boot.img>
Also: swap-kernel.py --info <boot.img>   (prints the header)"""
import hashlib, struct, sys

HDR = '<8s10I16s512s32s1024sIQIIQ'  # boot_img_hdr_v2
NAMES = ('magic kernel_size kernel_addr ramdisk_size ramdisk_addr second_size second_addr '
         'tags_addr page_size header_version os_version name cmdline id extra_cmdline '
         'recovery_dtbo_size recovery_dtbo_offset header_size dtb_size dtb_addr').split()

def pages(n, p): return (n + p - 1) // p * p

def parse(b):
    h = dict(zip(NAMES, struct.unpack_from(HDR, b, 0)))
    assert h['magic'] == b'ANDROID!' and h['header_version'] == 2, 'not a v2 boot image'
    p = h['page_size']; off = p; parts = {}
    for k in ('kernel', 'ramdisk', 'second', 'recovery_dtbo', 'dtb'):
        n = h[k + '_size']; parts[k] = b[off:off + n]; off += pages(n, p)
    return h, parts

def info(path):
    h, parts = parse(open(path, 'rb').read())
    for k in NAMES:
        v = h[k]
        if isinstance(v, bytes): v = v.rstrip(b'\0').decode(errors='replace')
        print(f'{k:22} {hex(v) if isinstance(v, int) and k.endswith(("addr", "offset")) else v}')

def swap(orig, kernel, out):
    b = open(orig, 'rb').read()
    h, parts = parse(b)
    parts['kernel'] = open(kernel, 'rb').read()
    h['kernel_size'] = len(parts['kernel'])
    p = h['page_size']
    sha = hashlib.sha1()
    for k in ('kernel', 'ramdisk', 'second', 'recovery_dtbo', 'dtb'):
        sha.update(parts[k]); sha.update(struct.pack('<I', len(parts[k])))
    h['id'] = sha.digest().ljust(32, b'\0')
    hdr = struct.pack(HDR, *[h[k] for k in NAMES])
    img = bytearray(hdr.ljust(p, b'\0'))
    for k in ('kernel', 'ramdisk', 'second', 'recovery_dtbo', 'dtb'):
        img += parts[k].ljust(pages(len(parts[k]), p), b'\0')
    img = bytes(img)  # unpadded: the AVB hash footer is added afterwards with avbtool
    assert len(img) < len(b) - 65536, f'new image {len(img)} too big for {len(b)}'
    open(out, 'wb').write(img)
    # sanity: everything but kernel identical
    _, a = parse(b); _, c = parse(img)
    for k in ('ramdisk', 'second', 'recovery_dtbo', 'dtb'):
        assert a[k] == c[k], k
    print('ok', out, len(img), 'kernel', h['kernel_size'])

if __name__ == '__main__':
    if sys.argv[1] == '--info': info(sys.argv[2])
    else: swap(*sys.argv[1:4])
