#!/usr/bin/env python3
"""Minimal newc/cpio extractor for Android ramdisks and .ko hunts.

Read-only with respect to the input file; writes only under the output dir.
Handles concatenated cpio archives (Android ramdisks often chain several).
"""
from __future__ import annotations

import argparse
import gzip
import os
import sys


def iter_newc(data: bytes):
    i = 0
    n = len(data)
    while i + 110 <= n:
        magic = data[i:i + 6]
        if magic not in (b'070701', b'070702'):
            # try to resync: some archives pad with zeros
            nxt = data.find(b'070701', i + 1)
            if nxt < 0:
                break
            i = nxt
            continue
        try:
            namesize = int(data[i + 94:i + 102], 16)
            filesize = int(data[i + 102:i + 110], 16)
        except ValueError:
            break
        name = data[i + 110:i + 110 + namesize].split(b'\x00', 1)[0].decode('utf-8', 'replace')
        i += 110 + namesize
        i = (i + 3) & ~3
        payload = data[i:i + filesize]
        i += filesize
        i = (i + 3) & ~3
        if name == 'TRAILER!!!':
            # a trailer ends one archive; more may follow
            continue
        yield name, payload


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument('archive')
    ap.add_argument('outdir')
    ap.add_argument('--gunzip', action='store_true')
    args = ap.parse_args()

    raw = open(args.archive, 'rb').read()
    if args.gunzip or raw[:2] == b'\x1f\x8b':
        raw = gzip.decompress(raw)
    os.makedirs(args.outdir, exist_ok=True)
    count = 0
    for name, payload in iter_newc(raw):
        rel = name.lstrip('/')
        if not rel or '..' in rel.split('/'):
            continue
        target = os.path.join(args.outdir, rel)
        if name.endswith('/'):
            os.makedirs(target, exist_ok=True)
            continue
        os.makedirs(os.path.dirname(target), exist_ok=True)
        with open(target, 'wb') as fh:
            fh.write(payload)
        count += 1
    print(f'extracted {count} entries -> {args.outdir}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
