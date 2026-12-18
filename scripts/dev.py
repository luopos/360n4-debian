#!/usr/bin/env python
"""N4 Debian device console helper (auto-detect 0E8D:2011 MI_02 port).

usage:
  python dev.py run "<cmd>" [wait]
  python dev.py push <remote_dir> <local_file...>
"""
import os, re, sys, time, hashlib, serial
from serial.tools import list_ports

BAUD = 115200


def find_port():
    """Prefer 0E8D:2011 MI_02; fall back to any 0E8D CDC serial (2007/2008/2011)."""
    best = None
    for p in list_ports.comports():
        hwid = (p.hwid or '').upper()
        if '0E8D' not in hwid:
            continue
        if 'MI_02' in hwid:
            return p.device
        if best is None:
            best = p.device
    if best:
        return best
    if os.path.exists('/dev/ttyUSB0'):
        return '/dev/ttyUSB0'
    raise SystemExit('device console port not found (0E8D CDC serial)')


def open_port():
    return serial.Serial(find_port(), BAUD, timeout=0.15, write_timeout=30)


_CSI = re.compile(rb'\x1b\[[0-9;?]*[a-zA-Z]|\x1b\][^\x07]*\x07')


def hit_prompt(buf):
    """Match any busybox/ash prompt: '~ #', '/ #', '/system/lib64 #', '/root #'.

    The console emits a cursor-position query (ESC[6n) right after the prompt,
    so strip ANSI sequences before looking for a line ending in '#'.
    """
    tail = _CSI.sub(b'', buf[-200:]).replace(b'\r', b'\n')
    for line in reversed(tail.split(b'\n')):
        s = line.strip()
        if not s:
            continue
        if s.endswith(b'#'):
            return True
    return b':/' in tail


def wait_prompt(s, timeout=30):
    end = time.time() + timeout
    buf = bytearray()
    while time.time() < end:
        c = s.read(4096)
        if c:
            buf += c
            if b'\x1b[6n' in c:
                s.write(b'\x1b[1;1R')
            if hit_prompt(buf):
                time.sleep(0.10)
                buf += s.read(4096)
                return bytes(buf)
    return bytes(buf)


def send_cmd(s, c, timeout=20):
    s.reset_input_buffer()
    s.write(c.encode() + b'\r')
    return wait_prompt(s, timeout)


def run(cmd, wait=20.0, quiet=False):
    s = open_port()
    try:
        s.write(b'\r')
        wait_prompt(s, timeout=5)
        out = send_cmd(s, cmd, timeout=wait)
    finally:
        s.close()
    txt = out.decode('utf-8', 'replace')
    if not quiet:
        print(txt)
    return txt


def push(s, local, remote, timeout=180):
    data = open(local, 'rb').read()
    sha = hashlib.sha256(data).hexdigest()
    send_cmd(s, 'mkdir -p %s' % os.path.dirname(remote))
    line = 'stty raw -echo; head -c %d > %s; stty sane' % (len(data), remote)
    s.reset_input_buffer()
    s.write(line.encode() + b'\r')
    time.sleep(0.35)
    off = 0
    CH = 8192
    while off < len(data):
        s.write(data[off:off + CH])
        off += CH
    out = wait_prompt(s, timeout=timeout)
    if not hit_prompt(out):
        raise RuntimeError('no prompt after push %s: %r' % (remote, out[-200:]))
    t = send_cmd(s, 'sha256sum %s' % remote, timeout=30).decode('utf-8', 'replace')
    ok = sha in t
    print('  %-42s %8d B  sha_ok=%s' % (os.path.basename(remote), len(data), ok), flush=True)
    if not ok:
        raise RuntimeError('sha mismatch %s: %r' % (remote, t[-200:]))


def main():
    if len(sys.argv) < 2:
        raise SystemExit(__doc__)
    if sys.argv[1] == 'run':
        wait = float(sys.argv[3]) if len(sys.argv) > 3 else 20.0
        run(sys.argv[2], wait)
    elif sys.argv[1] == 'push':
        rd = sys.argv[2]
        s = open_port()
        try:
            s.write(b'\r')
            wait_prompt(s, timeout=5)
            for f in sys.argv[3:]:
                push(s, f, rd.rstrip('/') + '/' + os.path.basename(f))
        finally:
            s.close()
    else:
        raise SystemExit(__doc__)


if __name__ == '__main__':
    main()
