#!/usr/bin/env python3
"""Repack an Android boot image (header v0) keeping the original kernel blob.

usage: mkboot.py <orig boot.img> <new ramdisk.cpio.gz> <out.img> [--cmdline S]
"""
import sys, struct, hashlib, os

def parse(d):
    assert d[:8] == b'ANDROID!'
    f = struct.unpack_from('<10I', d, 8)
    h = dict(zip(['kernel_size','kernel_addr','ramdisk_size','ramdisk_addr',
                  'second_size','second_addr','tags_addr','page_size',
                  'header_version','os_version'], f))
    h['name'] = d[48:64]
    h['cmdline'] = d[64:576]
    h['extra'] = d[608:1632]
    ps = h['page_size']
    def pages(n): return (n + ps - 1) // ps
    off = ps
    h['kernel'] = d[off:off + h['kernel_size']]; off += pages(h['kernel_size']) * ps
    h['ramdisk'] = d[off:off + h['ramdisk_size']]; off += pages(h['ramdisk_size']) * ps
    h['second'] = d[off:off + h['second_size']]
    return h

def build(h, ramdisk, out, cmdline=None):
    ps = h['page_size']
    def pages(n): return (n + ps - 1) // ps
    k = h['kernel']; r = ramdisk; s = h['second']
    cmd = cmdline.encode() if cmdline else h['cmdline'].rstrip(b'\0')
    sha = hashlib.sha1()
    sha.update(k); sha.update(struct.pack('<I', len(k)))
    sha.update(r); sha.update(struct.pack('<I', len(r)))
    sha.update(s); sha.update(struct.pack('<I', len(s)))
    img_id = sha.digest() + b'\0' * 12

    hdr = b'ANDROID!'
    hdr += struct.pack('<10I', len(k), h['kernel_addr'], len(r), h['ramdisk_addr'],
                       len(s), h['second_addr'], h['tags_addr'], ps,
                       h['header_version'], h['os_version'])
    hdr += h['name']
    hdr += cmd.ljust(512, b'\0')[:512]
    hdr += img_id
    hdr += h['extra']
    assert len(hdr) == 1632, len(hdr)

    body = hdr.ljust(ps, b'\0')
    body += k.ljust(pages(len(k)) * ps, b'\0')
    body += r.ljust(pages(len(r)) * ps, b'\0')
    if s:
        body += s.ljust(pages(len(s)) * ps, b'\0')
    # pad to 16 MiB like the stock image so a dd fully rewrites the partition
    body = body.ljust(16 * 1024 * 1024, b'\0')
    with open(out, 'wb') as f:
        f.write(body)
    print('kernel', len(k), 'ramdisk', len(r), 'out', os.path.getsize(out),
          'cmdline', cmd)

if __name__ == '__main__':
    src, rd, out = sys.argv[1], sys.argv[2], sys.argv[3]
    cmd = None
    if '--cmdline' in sys.argv:
        cmd = sys.argv[sys.argv.index('--cmdline') + 1]
    h = parse(open(src, 'rb').read())
    build(h, open(rd, 'rb').read(), out, cmd)
