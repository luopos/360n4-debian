#!/usr/bin/env python3
"""Push a local file to the 360 N4 over the ACM console (COM9).

Encodes the file as base64 and writes it in chunks with `base64 -d`, so no
network / sshd is required.  Verifies with sha256 when the device has it.

usage: acm_push.py LOCAL REMOTE [--mode 755] [--owner root:root]
"""
import base64
import hashlib
import os
import subprocess
import sys
import time

import serial

PORT = 'COM9'
BAUD = 115200
MARK = '__PUSHDONE__'
CHUNK = 512


def run(s, cmd, timeout=30.0, quiet=False):
    s.reset_input_buffer()
    s.write(('echo %s_START; %s; echo %s:$?\n' % (MARK, cmd, MARK)).encode())
    buf = b''
    end = time.time() + timeout
    while time.time() < end:
        d = s.read(8192)
        if d:
            buf += d
            if (MARK + ':').encode() in buf:
                time.sleep(0.5)
                while True:
                    d = s.read(8192)
                    if not d:
                        break
                    buf += d
                break
    text = buf.decode('utf-8', 'replace').replace('\r', '')
    a = text.find(MARK + '_START')
    if a >= 0:
        text = text[a + len(MARK + '_START'):]
    # Drop the trailing prompt + status marker line, keep the command output.
    b = text.rfind(MARK + ':')
    if b >= 0:
        text = text[:b]
    if not quiet:
        print(text.strip())
    return text


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    local, remote = sys.argv[1], sys.argv[2]
    mode = '644'
    owner = 'root:root'
    args = sys.argv[3:]
    i = 0
    while i < len(args):
        if args[i] == '--mode':
            mode = args[i + 1]; i += 2
        elif args[i] == '--owner':
            owner = args[i + 1]; i += 2
        else:
            i += 1

    with open(local, 'rb') as f:
        data = f.read()
    want = hashlib.sha256(data).hexdigest()
    b64 = base64.b64encode(data).decode()

    s = serial.Serial(PORT, BAUD, timeout=0.3)
    time.sleep(0.3)
    try:
        run(s, 'rm -f %s.b64 %s' % (remote, remote), quiet=True)
        n = 0
        for off in range(0, len(b64), CHUNK):
            piece = b64[off:off + CHUNK]
            run(s, "printf '%%s' '%s' >> %s.b64" % (piece, remote), quiet=True)
            n += 1
        run(s, 'base64 -d %s.b64 > %s' % (remote, remote), quiet=True)
        run(s, 'rm -f %s.b64' % remote, quiet=True)
        run(s, 'chmod %s %s; chown %s %s' % (mode, remote, owner, remote), quiet=True)
        out = run(s, 'sha256sum %s 2>/dev/null | cut -d" " -f1 || md5sum %s | cut -d" " -f1'
                  % (remote, remote), quiet=True).strip()
        print('pushed %s -> %s (%d bytes, %d chunks)' % (local, remote, len(data), n))
        print('sha256 local : %s' % want)
        print('device digest: %s' % out)
        if want in out:
            print('OK: digests match')
        else:
            print('MISMATCH (device may lack sha256sum; check size)')
    finally:
        s.close()


if __name__ == '__main__':
    main()
