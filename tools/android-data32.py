#!/usr/bin/env python3
"""Allocate/verify the dedicated 32 GiB pinned APFS backing file on Android Klee."""
import argparse
from contextlib import contextmanager
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile

BLOCK = 4096
SIZE = 32 * 1024**3
HELPER = '/data/local/tmp/hakios-data32'
NAME = 'hakios-data32'
spec = importlib.util.spec_from_file_location('probe', Path(__file__).with_name('android-data-probe.py'))
probe = importlib.util.module_from_spec(spec)
spec.loader.exec_module(probe)
require = probe.require


def shell(serial, command):
    return probe.adb_shell(serial, command)


def inspect(serial):
    def sh(cmd):
        return shell(serial, cmd)
    require(sh('id -u') == '0' and sh('getprop ro.product.device') == 'klee', 'Expected rooted Klee')
    require(sh('getprop ro.boot.slot_suffix') == '_b' and sh('getprop sys.boot_completed') == '1', 'Expected fully booted Android slot B')
    boot_id = sh('cat /proc/sys/kernel/random/boot_id')
    require(re.fullmatch(r'[0-9a-f-]{36}', boot_id), 'Missing Android boot identity')
    raw = sh(HELPER + ' inspect')
    header, *rows = raw.splitlines()
    tag, inode, size, major, minor, count = header.split()
    require(tag == 'image' and int(size) == SIZE and 0 < int(count) == len(rows) <= 8192, 'Invalid 32 GiB image extent count')
    dm = f'dm-{int(minor)}'
    require(sh(f'cat /sys/class/block/{dm}/dev') == f'{major}:{minor}' and
            sh(f'cat /sys/class/block/{dm}/dm/name') == 'userdata', 'Unexpected mapper identity')
    part = sh('basename $(readlink -f /dev/block/by-name/userdata)')
    disk_match = re.fullmatch(r'(sd[a-z]+)[0-9]+', part)
    require(disk_match is not None, 'Expected physical UFS partition')
    disk = disk_match[1]
    require(sh(f'ls /sys/class/block/{dm}/slaves') == part, 'Unexpected userdata stack')
    require(sh(f'cat /sys/class/block/{disk}/queue/logical_block_size') == '4096', 'Unexpected UFS block size')
    start = int(sh(f'cat /sys/class/block/{part}/start'))
    sectors = int(sh(f'cat /sys/class/block/{part}/size'))
    require(start % 8 == sectors % 8 == 0 and sectors > 0 and
            int(sh(f'cat /sys/class/block/{disk}/size')) >= start + sectors and
            int(sh(f'cat /sys/class/block/{dm}/size')) == sectors, 'Unexpected partition geometry')
    device = sh(f'cat /sys/class/block/{part}/dev')
    table = sh("dmctl table userdata | awk 'NR > 1 {print $1, $2, $6, $7}'")
    require(table == f'0-{sectors}: default-key, {device} 0', 'Unexpected userdata default-key mapping')
    extents = []
    cursor = 0
    for row in rows:
        tag, logical, physical, length = row.split()
        logical, physical, length = map(int, (logical, physical, length))
        require(tag == 'extent' and logical == cursor and length > 0 and physical > 0 and
                (logical | physical | length) % BLOCK == 0 and physical + length <= sectors * 512,
                'Invalid or out-of-bounds extent')
        extents.append([logical, physical, length])
        cursor += length
    require(cursor == SIZE, 'Incomplete allocation')
    physical_order = sorted((p, p + n) for _, p, n in extents)
    require(all(a[1] <= b[0] for a, b in zip(physical_order, physical_order[1:])), 'Overlapping physical extents')
    require(sh('cat /proc/sys/kernel/random/boot_id') == boot_id, 'Android rebooted during validation')
    return dict(device=serial, boot_id=boot_id, inode=int(inode), bytes=SIZE, partition=part,
                first_sector=start, sectors=sectors, block_device=device, extents=extents)


def same_mapping(a, b):
    return {k: v for k, v in a.items() if k != 'boot_id'} == {k: v for k, v in b.items() if k != 'boot_id'}


@contextmanager
def mapping(serial, record, readonly=True):
    def sh(cmd):
        return shell(serial, cmd)
    name = NAME + ('-ro' if readonly else '-seed')
    args = ['create', name]
    if readonly:
        args.append('-ro')
    lines = []
    for logical, physical, length in record['extents']:
        args += ['linear', str(logical // 512), str(length // 512), '/dev/block/' + record['partition'], str(physical // 512)]
        lines.append(f'{logical // 512}-{(logical + length) // 512}: linear, {record["block_device"]} {physical // 512}')
    remote = sh('mktemp /data/local/tmp/hakios-data32-table.XXXXXXXX')
    require(re.fullmatch(r'/data/local/tmp/hakios-data32-table\.[A-Za-z0-9]+', remote), 'Unexpected table file')
    created = False
    try:
        with tempfile.NamedTemporaryFile('w') as f:
            f.write(' '.join(args) + '\n')
            f.flush()
            subprocess.run(['adb', '-s', serial, 'push', f.name, remote], check=True, stdout=subprocess.DEVNULL)
        sh('dmctl -f ' + remote)
        created = True
        path = sh('dmctl getpath ' + name)
        require(re.fullmatch(r'/dev/block/dm-[0-9]+', path), 'Unexpected DM path')
        require(sh(f'cat /sys/class/block/{Path(path).name}/dm/name') == name and
                sh(f'blockdev --getro {path}') == ('1' if readonly else '0') and
                int(sh(f'blockdev --getsize64 {path}')) == SIZE, 'DM identity or geometry mismatch')
        require(sh('dmctl table ' + name).splitlines()[1:] == lines, 'DM table readback mismatch')
        yield path
    finally:
        if created:
            sh('dmctl delete ' + name)
        sh('rm -- ' + remote)


def read_header(serial, record):
    with mapping(serial, record) as path:
        # Only the first block of the dedicated image, after full table readback.
        data = subprocess.check_output(['adb', '-s', serial, 'exec-out', f'dd if={path} bs=4096 count=1 2>/dev/null'])
        require(len(data) == BLOCK, 'Short APFS header read')
        require(data[32:36] == b'NXSB' and int.from_bytes(data[36:40], 'little') == BLOCK and
                int.from_bytes(data[40:48], 'little') == SIZE // BLOCK, 'Expected exact 32 GiB APFS container')
        digest = hashlib.sha256(data).hexdigest()
        require(shell(serial, HELPER + ' digest-header').split()[0] == digest, 'Raw UFS and mapped APFS header differ')
        require(inspect(serial) == record, 'Mapping changed during header read')
        return digest


def initialize(serial, before, image):
    current = inspect(serial)
    require(before['boot_id'] != current['boot_id'] and same_mapping(before, current), 'Pin map must survive an Android reboot before initialization')
    require(image.stat().st_size == SIZE, 'APFS seed must be exactly 32 GiB')
    with image.open('rb') as src:
        header = src.read(BLOCK)
        require(header[32:36] == b'NXSB' and int.from_bytes(header[40:48], 'little') == SIZE // BLOCK, 'Wrong APFS seed geometry')
        with mapping(serial, current, readonly=False) as path:
            require(inspect(serial) == current, 'Extent pin changed before initialization')
            # Refuse to overwrite any existing APFS container, regardless of its size.
            existing = subprocess.check_output(['adb', '-s', serial, 'exec-out', f'dd if={path} bs=4096 count=1 2>/dev/null'])
            require(len(existing) == BLOCK and existing[32:36] != b'NXSB', 'Image already has an APFS container')
            print('Zeroing only the verified 32 GiB DM image', flush=True)
            shell(serial, f'dd if=/dev/zero of={path} bs=1048576 count=32768 conv=fsync,notrunc')
            require(inspect(serial) == current, 'Extent pin changed during zero fill')
            # Copy allocated runs in the sparse local image, leaving its holes zeroed.
            at = 0
            while at < SIZE:
                try:
                    start = os.lseek(src.fileno(), at, os.SEEK_DATA)
                except OSError as exc:
                    if exc.errno == 6:  # ENXIO: no more allocated data
                        break
                    raise
                end = os.lseek(src.fileno(), start, os.SEEK_HOLE)
                start -= start % BLOCK
                end = min(SIZE, (end + BLOCK - 1) // BLOCK * BLOCK)
                require(end > start and end <= SIZE, 'Invalid seed sparse run')
                for off in range(start, end, 4 * 1024**2):
                    n = min(end - off, 4 * 1024**2)
                    data = os.pread(src.fileno(), n, off)
                    require(len(data) == n, 'Short APFS seed read')
                    subprocess.run(['adb', '-s', serial, 'exec-in', f'dd of={path} bs=4096 seek={off // BLOCK} count={n // BLOCK} conv=fsync,notrunc'],
                                   input=data, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                at = end
            require(inspect(serial) == current, 'Extent pin changed during initialization')
    require(read_header(serial, current) == hashlib.sha256(header).hexdigest(), 'APFS header readback differs')
    return current


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('serial')
    parser.add_argument('record', type=Path)
    parser.add_argument('--seed', type=Path)
    parser.add_argument('--before-reboot', type=Path)
    parser.add_argument('--header', action='store_true')
    args = parser.parse_args()
    require(not args.record.exists(), 'Refusing to overwrite record')
    if args.seed:
        require(args.before_reboot, 'Initialization requires a previous Android boot record')
        data = initialize(args.serial, json.loads(args.before_reboot.read_text()), args.seed)
        data['header_sha256'] = read_header(args.serial, data)
    else:
        data = inspect(args.serial)
        if args.header:
            data['header_sha256'] = read_header(args.serial, data)
    with args.record.open('x') as out:
        json.dump(data, out, indent=2)
        out.write('\n')
    print(f"Verified {data['bytes'] // 1024**3} GiB, {len(data['extents'])} extents", flush=True)


if __name__ == '__main__':
    main()
