#!/usr/bin/env python3
"""Decode the shader programs a boot's console log dumped with metal_cachedump=1.

The Mali Metal plug-in (components/metal/plugin/src/mali/c_api_mali.cpp, dumpProgIfAsked) prints every program
it compiled and cached as

    <<<PROGDUMP name=<16 hex>.prog size=<N> crc=<8 hex>>>
    <base64, 120 characters a line>
    <<<PROGDUMP_END>>>

Each block is one seed-cache file (the bytes cacheStore() wrote: "HKMALI01", the 8-byte key, the struct size,
and the two mali_kernel_binary stages with their code). This reads a console log, checks each block's size and
CRC-32, and writes the files into an output directory -- the flashboot tree's lib/hakios-metal-cache-mali/:

    tools/decode_progdumps.py out-klee-a/boot46/console.log --out out-klee-a/lynx/flashboot-tree/lib/hakios-metal-cache-mali

Prints one line a program: name, bytes, and whether it was written, already there, or bad.
"""
import argparse
import base64
import re
import sys
import zlib
from pathlib import Path

START = re.compile(r'<<<PROGDUMP name=([0-9a-fA-F]{16}\.prog) size=(\d+) crc=([0-9a-fA-F]{8})>>>')
END = '<<<PROGDUMP_END>>>'


def crc32(data):
    return zlib.crc32(data) & 0xffffffff


def blocks(text):
    """Yield (name, size, crc, data) for every complete PROGDUMP block, or (name, size, crc, None) if cut off."""
    lines = text.splitlines()
    i = 0
    while i < len(lines):
        m = START.search(lines[i])
        if not m:
            i += 1
            continue
        name, size, crc = m.group(1), int(m.group(2)), int(m.group(3), 16)
        b64 = []
        i += 1
        complete = False
        while i < len(lines):
            line = lines[i].strip()
            if line == END:
                complete = True
                i += 1
                break
            if START.search(line):
                break
            if line and re.fullmatch(r'[A-Za-z0-9+/=]+', line):
                b64.append(line)
            i += 1
        try:
            data = base64.b64decode(''.join(b64), validate=True) if complete else None
        except Exception:
            data = None
        yield name, size, crc, data


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('log', help='console.log of a boot made with metal_cachedump=1')
    ap.add_argument('--out', required=True, help='directory to write <key>.prog into')
    ap.add_argument('--dry-run', action='store_true', help='only report')
    args = ap.parse_args(argv)

    text = Path(args.log).read_text(errors='replace')
    out = Path(args.out)
    seen = {}
    good = bad = same = 0
    for name, size, crc, data in blocks(text):
        if data is None:
            bad += 1
            print(f'{name}: incomplete in the log (cut off)')
            continue
        if len(data) != size or crc32(data) != crc:
            bad += 1
            print(f'{name}: BAD (size {len(data)} vs {size}, crc {crc32(data):08x} vs {crc:08x})')
            continue
        seen[name] = data
    for name in sorted(seen):
        data = seen[name]
        path = out / name
        if path.is_file() and path.read_bytes() == data:
            same += 1
            print(f'{name}: {len(data)} bytes, already there')
            continue
        good += 1
        if not args.dry_run:
            out.mkdir(parents=True, exist_ok=True)
            path.write_bytes(data)
        print(f'{name}: {len(data)} bytes, {"would write" if args.dry_run else "written"}')
    print(f'decode_progdumps: {len(seen)} whole ({good} new, {same} already there), {bad} bad or cut off')
    return 0 if seen else 1


if __name__ == '__main__':
    sys.exit(main())
