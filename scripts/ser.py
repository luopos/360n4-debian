#!/usr/bin/env python
"""Send a command over the 360 N4 ACM serial console (COM9) and print output."""
import sys, time, serial

PORT = 'COM9'
BAUD = 115200

def run(cmd, wait=3.0, port=PORT):
    s = serial.Serial(port, BAUD, timeout=0.2)
    try:
        s.reset_input_buffer()
        # drain any pending prompt
        s.write(b'\r\n')
        time.sleep(0.3)
        s.reset_input_buffer()
        s.write(cmd.encode('utf-8') + b'\r\n')
        end = time.time() + wait
        out = bytearray()
        while time.time() < end:
            chunk = s.read(4096)
            if chunk:
                out += chunk
                if b'\x1b[6n' in chunk:
                    s.write(b'\x1b[1;1R')
                # got prompt again after some output -> finish early
                if b'~ #' in out and out.rstrip().endswith(b'~ #'):
                    end = min(end, time.time() + 0.4)
        return bytes(out)
    finally:
        s.close()

if __name__ == '__main__':
    cmd = sys.argv[1]
    wait = float(sys.argv[2]) if len(sys.argv) > 2 else 3.0
    data = run(cmd, wait)
    # strip echo of command and CR noise
    sys.stdout.write(data.decode('utf-8', 'replace'))
    sys.stdout.write('\n')
