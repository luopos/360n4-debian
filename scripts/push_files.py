#!/usr/bin/env python
"""Push local files to the device over COM9 raw tty (fast, ~6 MB/s)."""
import os, sys, time, hashlib, serial

PORT = 'COM9'

def hit_prompt(buf):
    tail = buf[-80:]
    return (b'~ #' in tail) or (b'/ #' in tail)

def wait_prompt(s, timeout=30, tail=3000):
    end = time.time() + timeout
    buf = bytearray()
    while time.time() < end:
        c = s.read(4096)
        if c:
            buf += c
            if b'\x1b[6n' in c:
                s.write(b'\x1b[1;1R')
            if hit_prompt(buf):
                time.sleep(0.12)
                buf += s.read(4096)
                return bytes(buf)
    return bytes(buf)

def send_cmd(s, c, timeout=15):
    s.reset_input_buffer()
    s.write(c.encode() + b'\r')
    return wait_prompt(s, timeout)

def push(s, local, remote, timeout=120):
    data = open(local, 'rb').read()
    sha = hashlib.sha256(data).hexdigest()
    d = os.path.dirname(remote)
    send_cmd(s, 'mkdir -p %s' % d)
    line = 'stty raw -echo; head -c %d > %s; stty sane' % (len(data), remote)
    assert len(line) < 150
    s.reset_input_buffer()
    s.write(line.encode() + b'\r')
    time.sleep(0.35)
    t0 = time.time()
    off = 0
    CH = 8192
    while off < len(data):
        s.write(data[off:off+CH])
        off += CH
    out = wait_prompt(s, timeout=timeout)
    if not hit_prompt(out):
        raise RuntimeError('prompt not returned after pushing %s: %r' % (remote, out[-200:]))
    t = send_cmd(s, 'sha256sum %s' % remote, timeout=30).decode('utf-8', 'replace')
    ok = sha in t
    print('  %-45s %9d bytes  %.2fs  sha_ok=%s' % (os.path.basename(remote), len(data), time.time()-t0, ok), flush=True)
    if not ok:
        raise RuntimeError('remote sha mismatch for %s: %r' % (remote, t[-300:]))

def main():
    remote_dir = sys.argv[1]
    files = sys.argv[2:]
    s = serial.Serial(PORT, 115200, timeout=0.15, write_timeout=30)
    try:
        s.write(b'\r'); wait_prompt(s, timeout=5)
        for f in files:
            push(s, f, remote_dir.rstrip('/') + '/' + os.path.basename(f))
    finally:
        s.close()

if __name__ == '__main__':
    main()
