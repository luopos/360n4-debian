#!/usr/bin/env python3
"""Repack an Android boot image (header v0), optionally replacing the kernel.

usage: mkboot.py <orig boot.img> <new ramdisk.cpio.gz> <out.img>
                 [--cmdline S] [--kernel Image.gz [--dtb board.dtb]]

  --cmdline S   replace the boot cmdline
  --kernel P    replace the kernel blob with the gzip-compressed ARM64 Image
                (Image.gz) at P instead of keeping the stock blob
  --dtb P       append raw board DTB at P right after the kernel blob
                (like the stock image); requires --kernel

The old 3-positional form is unchanged: it keeps the original kernel blob
(which itself is gzip(Image) + DTB on this device) and only swaps the ramdisk.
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

IMG_LIMIT = 16 * 1024 * 1024

def build(h, ramdisk, out, cmdline=None, kernel=None, dtb=None):
    if dtb is not None and kernel is None:
        raise SystemExit('error: --dtb requires --kernel')
    ps = h['page_size']
    def pages(n): return (n + ps - 1) // ps
    k = h['kernel']; r = ramdisk; s = h['second']
    if kernel is not None:
        if dtb is not None:
            if dtb[:4] != b'\xd0\x0d\xfe\xed':
                raise SystemExit('error: dtb magic is not 0xd00dfeed: %r' % dtb[:4])
            ts = struct.unpack_from('>I', dtb, 4)[0]
            if ts != len(dtb):
                raise SystemExit('error: dtb totalsize %d != file length %d' % (ts, len(dtb)))
            print('dtb', len(dtb), 'totalsize', ts,
                  'dtb_sha256', hashlib.sha256(dtb).hexdigest())
        k = kernel + dtb if dtb is not None else kernel
    need = ps + pages(len(k)) * ps + pages(len(r)) * ps
    if s:
        need += pages(len(s)) * ps
    if need > IMG_LIMIT:
        raise SystemExit('error: kernel %d + ramdisk %d + second %d needs %d bytes, '
                         'exceeds 16 MiB image (%d)' % (len(k), len(r), len(s), need, IMG_LIMIT))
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
    body = body.ljust(IMG_LIMIT, b'\0')
    with open(out, 'wb') as f:
        f.write(body)
    print('kernel', len(k), 'ramdisk', len(r), 'out', os.path.getsize(out),
          'cmdline', cmd, 'kernel_sha256', hashlib.sha256(k).hexdigest())

if __name__ == '__main__':
    pos = []
    opts = {}
    a = sys.argv[1:]
    i = 0
    while i < len(a):
        if a[i] in ('--cmdline', '--kernel', '--dtb'):
            if i + 1 >= len(a):
                raise SystemExit('error: %s needs a value' % a[i])
            opts[a[i][2:]] = a[i + 1]; i += 2
        elif a[i].startswith('--'):
            raise SystemExit('error: unknown option %s' % a[i])
        else:
            pos.append(a[i]); i += 1
    if len(pos) != 3:
        raise SystemExit('usage: mkboot.py <orig boot.img> <ramdisk.cpio.gz> <out.img> '
                         '[--cmdline S] [--kernel Image.gz [--dtb board.dtb]]')
    src, rd, out = pos
    kernel = open(opts['kernel'], 'rb').read() if 'kernel' in opts else None
    dtb = open(opts['dtb'], 'rb').read() if 'dtb' in opts else None
    h = parse(open(src, 'rb').read())
    build(h, open(rd, 'rb').read(), out, opts.get('cmdline'), kernel, dtb)
