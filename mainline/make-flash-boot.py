#!/usr/bin/env python3
"""Build a FLASHABLE boot.img for the Tab A8 with our mainline kernel (Dec 21 2026).
Start from the stock UBports boot.img (header v2, page 2048) and replace:
  kernel  -> mainline Image (uncompressed, like stock; must fit the 64 MiB partition)
  ramdisk -> an empty newc cpio (our initramfs is built into the Image; a real ramdisk would be
             unpacked on top of it and its /init would win)
  dtb     -> our dtb wrapped in the same Android DT table (magic 0xd7b7ab1e, 1 entry, id/rev/custom 0)
  cmdline -> 'console=ttyS1,115200n8' (the kernel uses its built-in CMDLINE_FORCE anyway)
Everything else (addresses, os_version, name) is kept. The AVB hash footer is added afterwards by avbtool.
usage: make-flash-boot.py <stock boot.img> <Image> <dtb> <out boot.img>"""
import hashlib, struct, sys

HDR = '<8s10I16s512s32s1024sIQIIQ'
NAMES = ('magic kernel_size kernel_addr ramdisk_size ramdisk_addr second_size second_addr '
         'tags_addr page_size header_version os_version name cmdline id extra_cmdline '
         'recovery_dtbo_size recovery_dtbo_offset header_size dtb_size dtb_addr').split()
PART = 67108864


def pages(n, p): return (n + p - 1) // p * p


def parse(b):
    h = dict(zip(NAMES, struct.unpack_from(HDR, b, 0)))
    assert h['magic'] == b'ANDROID!' and h['header_version'] == 2
    p = h['page_size']; off = p; parts = {}
    for k in ('kernel', 'ramdisk', 'second', 'recovery_dtbo', 'dtb'):
        n = h[k + '_size']; parts[k] = b[off:off + n]; off += pages(n, p)
    return h, parts


def empty_cpio():
    name = b'TRAILER!!!\0'
    hdr = b'070701' + b''.join(b'%08X' % x for x in
                               (0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, len(name), 0))
    c = hdr + name
    c += b'\0' * ((4 - len(c) % 4) % 4)
    return c.ljust(512, b'\0')


def dt_table(fdt, page):
    assert fdt[:4] == bytes.fromhex('d00dfeed'), 'not an FDT'
    hsz, esz, n = 32, 32, 1
    off = hsz + esz * n
    total = off + len(fdt)
    t = struct.pack('>8I', 0xd7b7ab1e, total, hsz, esz, n, hsz, page, 0)
    t += struct.pack('>8I', len(fdt), off, 0, 0, 0, 0, 0, 0)
    return t + fdt


def main(stock, image, dtb, out):
    b = open(stock, 'rb').read()
    h, parts = parse(b)
    p = h['page_size']
    # the stock table must look like what we build (1 entry, zero ids) or our assumption is wrong
    t = parts['dtb']
    th = struct.unpack_from('>8I', t, 0); te = struct.unpack_from('>8I', t, th[5])
    assert th[0] == 0xd7b7ab1e and th[4] == 1 and te[2:] == (0,) * 6, 'stock dt table differs'
    k = open(image, 'rb').read()
    assert k[0x38:0x3c] == b'ARMd', 'kernel is not an uncompressed arm64 Image'
    parts['kernel'] = k
    parts['ramdisk'] = empty_cpio()
    parts['dtb'] = dt_table(open(dtb, 'rb').read(), p)
    for n in ('kernel', 'ramdisk', 'dtb'):
        h[n + '_size'] = len(parts[n])
    h['cmdline'] = b'console=ttyS1,115200n8'.ljust(512, b'\0')
    sha = hashlib.sha1()
    for n in ('kernel', 'ramdisk', 'second', 'recovery_dtbo', 'dtb'):
        sha.update(parts[n]); sha.update(struct.pack('<I', len(parts[n])))
    h['id'] = sha.digest().ljust(32, b'\0')
    img = bytearray(struct.pack(HDR, *[h[n] for n in NAMES]).ljust(p, b'\0'))
    for n in ('kernel', 'ramdisk', 'second', 'recovery_dtbo', 'dtb'):
        img += parts[n].ljust(pages(len(parts[n]), p), b'\0')
    assert len(img) < PART - 1024 * 1024, f'{len(img)} too big for the 64 MiB boot partition'
    open(out, 'wb').write(img)
    h2, p2 = parse(bytes(img))
    assert p2['kernel'] == k and p2['dtb'][th[5] + 32:][:4] == bytes.fromhex('d00dfeed')
    print('ok', out, len(img), 'bytes; kernel', len(k), 'dtb', len(parts['dtb']),
          'free', PART - len(img))


if __name__ == '__main__':
    main(*sys.argv[1:5])
