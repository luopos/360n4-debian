#!/usr/bin/env python3
"""Run a shell command on the 360 N4 ACM console (COM9) and print its output.

usage: acm.py 'command' [timeout_seconds]
"""
import sys
import time

import serial

PORT = 'COM9'
BAUD = 115200
MARK = '__ACMDONE__'


def main():
    cmd = sys.argv[1] if len(sys.argv) > 1 else 'echo hello'
    timeout = float(sys.argv[2]) if len(sys.argv) > 2 else 20.0
    s = serial.Serial(PORT, BAUD, timeout=0.3)
    time.sleep(0.3)
    s.reset_input_buffer()
    # Use a unique marker echoed after the command so we know when output ends.
    payload = 'echo %s; %s; echo %s:$?\n' % (MARK + '_START', cmd, MARK)
    s.write(payload.encode())
    buf = b''
    end = time.time() + timeout
    while time.time() < end:
        d = s.read(8192)
        if d:
            buf += d
            if (MARK + ':').encode() in buf:
                time.sleep(0.8)
                while True:
                    d = s.read(8192)
                    if not d:
                        break
                    buf += d
                break
    s.close()
    text = buf.decode('utf-8', 'replace').replace('\r', '')
    # Trim to between START and final marker
    a = text.find(MARK + '_START')
    if a >= 0:
        text = text[a + len(MARK + '_START'):]
    print(text)


if __name__ == '__main__':
    main()
