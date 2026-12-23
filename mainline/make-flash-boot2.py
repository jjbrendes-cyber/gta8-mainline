#!/usr/bin/env python3
"""Flashable boot.img, 2nd version (Dec 21 2026): LK gets the STOCK dtb table (it needs sprd,sc-id and merges the
stock dtbo into it); lk-stub.S moves our Image to a 2 MiB boundary and passes OUR dtb embedded in the kernel blob.
usage: make-flash-boot2.py <stock boot.img> <Image> <our dtb> <stub.elf nm+bin prefix> <out Image.stub> <out boot.img>"""
import hashlib, importlib.util, os, struct, subprocess, sys
sp = importlib.util.spec_from_file_location('m', os.path.join(os.path.dirname(os.path.abspath(__file__)), 'make-flash-boot.py'))
m = importlib.util.module_from_spec(sp); sp.loader.exec_module(m)

def main(stock, image, dtb, stub, outimg, out):
    k = open(image, 'rb').read(); d = open(dtb, 'rb').read(); s = bytearray(open(stub + '.bin', 'rb').read())
    toff, isz, flags = struct.unpack_from('<3Q', k, 8)
    assert k[0x38:0x3c] == b'ARMd' and toff == 0 and isz >= len(k) and flags & 8
    assert d[:4] == bytes.fromhex('d00dfeed') and struct.unpack_from('>I', d, 4)[0] == len(d) and len(d) <= 0xf000
    assert len(s) <= 0x1000
    sym = {l.split()[2]: int(l.split()[0], 16) for l in subprocess.check_output(['aarch64-linux-gnu-nm', stub + '.elf'], text=True).splitlines()}
    pay = k + b'\0' * (-len(k) % 64)
    struct.pack_into('<Q', s, sym['payload_size'], len(pay)); struct.pack_into('<Q', s, sym['kernel_mem'], isz)
    struct.pack_into('<Q', s, 16, 0x200000 + isz)
    blob = bytes(s).ljust(0x1000, b'\0') + d
    blob = blob.ljust(0x10000, b'\0') + pay
    # LK: blob at 0x80080000, kernel ends up at 0x80200000, LK's own dt at 0x83f00000
    assert 0x80080000 + len(blob) < 0x83f00000 and 0x80200000 + isz < 0x83f00000
    open(outimg, 'wb').write(blob)
    b = open(stock, 'rb').read(); h, parts = m.parse(b); p = h['page_size']; stockdt = parts['dtb']
    assert b'ums512 1000 1000\0' in stockdt
    parts['kernel'] = blob; parts['ramdisk'] = m.empty_cpio()
    for n in ('kernel', 'ramdisk'): h[n + '_size'] = len(parts[n])
    h['cmdline'] = b'console=ttyS1,115200n8'.ljust(512, b'\0')
    sha = hashlib.sha1()
    for n in ('kernel', 'ramdisk', 'second', 'recovery_dtbo', 'dtb'):
        sha.update(parts[n]); sha.update(struct.pack('<I', len(parts[n])))
    h['id'] = sha.digest().ljust(32, b'\0')
    img = bytearray(struct.pack(m.HDR, *[h[n] for n in m.NAMES]).ljust(p, b'\0'))
    for n in ('kernel', 'ramdisk', 'second', 'recovery_dtbo', 'dtb'): img += parts[n].ljust(m.pages(len(parts[n]), p), b'\0')
    assert len(img) < m.PART - 1024 * 1024
    open(out, 'wb').write(img); h2, p2 = m.parse(bytes(img))
    assert p2['kernel'] == blob and p2['dtb'] == stockdt
    assert blob[0x10000:0x10000 + len(k)] == k and blob[0x1000:0x1000 + len(d)] == d
    print('ok', len(img), 'bytes, kernel blob', len(blob), 'stock dt table', len(stockdt), 'free', m.PART - len(img))
main(*sys.argv[1:7])
