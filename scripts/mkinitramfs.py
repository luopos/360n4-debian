#!/usr/bin/env python3
"""Build an initramfs cpio.gz for the 360 QK1503_A01 Debian boot.

Sources the minimal BusyBox/musl rootfs tarball directly (no extraction needed)
and injects the boot init script. Device nodes and symlinks keep their original
metadata; uid/gid are forced to 0.
"""
import io, os, sys, tarfile, gzip, struct, time

ROOT_TAR = sys.argv[1]
OUT      = sys.argv[2]
EXTRA    = sys.argv[3] if len(sys.argv) > 3 else None   # dir of extra files

def cpio_entry(name, mode, data=b'', ino=0, nlink=1, devmajor=0, devminor=0, rdevmajor=0, rdevminor=0):
    namez = name.encode() + b'\0'
    hdr = b'070701'
    hdr += b'%08X' % ino
    hdr += b'%08X' % mode
    hdr += b'%08X' % 0            # uid
    hdr += b'%08X' % 0            # gid
    hdr += b'%08X' % nlink
    hdr += b'%08X' % 0            # mtime
    hdr += b'%08X' % len(data)
    hdr += b'%08X' % devmajor
    hdr += b'%08X' % devminor
    hdr += b'%08X' % rdevmajor
    hdr += b'%08X' % rdevminor
    hdr += b'%08X' % len(namez)
    hdr += b'%08X' % 0            # check
    out = hdr + namez
    out += b'\0' * ((4 - len(out) % 4) % 4)
    out += data
    out += b'\0' * ((4 - len(data) % 4) % 4)
    return out

def main():
    buf = io.BytesIO()
    ino = 1
    dirs_done = set()
    tf = tarfile.open(ROOT_TAR, 'r:gz')
    members = tf.getmembers()
    # Ensure parent dirs come first
    def parents(p):
        parts = p.strip('/').split('/')
        return ['/'.join(parts[:i]) for i in range(1, len(parts))]
    ordered = []
    seen = set()
    for m in members:
        for p in parents(m.name):
            if p and p not in seen:
                seen.add(p); ordered.append(('dir', p))
        if m.name not in seen:
            seen.add(m.name); ordered.append(('tar', m))

    for kind, item in ordered:
        if kind == 'dir':
            buf.write(cpio_entry(item + '/', 0o040755, ino=ino, nlink=2)); ino += 1
            continue
        m = item
        name = m.name.lstrip('./')
        if name in ('.', ''):
            continue
        if m.isdir():
            buf.write(cpio_entry(name + '/', 0o040755, ino=ino, nlink=2)); ino += 1
        elif m.issym():
            buf.write(cpio_entry(name, 0o120777, m.linkname.encode(), ino=ino)); ino += 1
        elif m.islnk():
            buf.write(cpio_entry(name, 0o100644, b'', ino=ino)); ino += 1
        elif m.ischr():
            buf.write(cpio_entry(name, 0o020644, b'', ino=ino, rdevmajor=m.devmajor, rdevminor=m.devminor)); ino += 1
        elif m.isblk():
            buf.write(cpio_entry(name, 0o060644, b'', ino=ino, rdevmajor=m.devmajor, rdevminor=m.devminor)); ino += 1
        elif m.isfifo():
            buf.write(cpio_entry(name, 0o010644, b'', ino=ino)); ino += 1
        else:
            data = tf.extractfile(m).read()
            mode = 0o100000 | (m.mode & 0o7777)
            buf.write(cpio_entry(name, mode, data, ino=ino)); ino += 1

    # Append extra files last; the kernel's unpacker replaces earlier paths
    # with later entries, allowing extras/init to override the archive init.
    if EXTRA and os.path.isdir(EXTRA):
        extra_files = []
        extra_dirs = set()
        for dirpath, dirnames, filenames in os.walk(EXTRA):
            rel = os.path.relpath(dirpath, EXTRA).replace(chr(92), '/')
            if rel != '.':
                extra_dirs.add(rel)
            for fn in filenames:
                full = os.path.join(dirpath, fn)
                name = (rel + '/' + fn) if rel != '.' else fn
                extra_files.append((name, full))
        for rel in sorted(extra_dirs, key=lambda p: (p.count('/'), p)):
            buf.write(cpio_entry(rel + '/', 0o040755, ino=ino, nlink=2)); ino += 1
        for name, full in sorted(extra_files, key=lambda x: (x[0] != 'init', x[0])):
            with open(full, 'rb') as f:
                data = f.read()
            # Windows has no exec bit: force 0755 on injected scripts so
            # the kernel can actually exec /init.
            st = os.stat(full)
            perm = st.st_mode & 0o7777
            if name in ('init', 'sbin/init') or name.endswith('.sh'):
                perm |= 0o755
            mode = 0o100000 | perm
            buf.write(cpio_entry(name, mode, data, ino=ino)); ino += 1

    buf.write(cpio_entry('TRAILER!!!', 0, b'', ino=0))
    raw = buf.getvalue()
    with open(OUT, 'wb') as fh:
        with gzip.GzipFile(fileobj=fh, mode='wb', compresslevel=9, mtime=0) as g:
            g.write(raw)
    print('cpio', len(raw), 'gz', os.path.getsize(OUT))

main()
