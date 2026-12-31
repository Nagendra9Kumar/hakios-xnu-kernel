#!/usr/bin/env python3
"""Validate the disposable F2FS probe; optional bounded APFS seed after reboot proof."""
import argparse
from contextlib import contextmanager
import hashlib
import json
from pathlib import Path
import re
import shlex
import subprocess

BLOCK = 4096
SIZE = 64 * 1024 * 1024
NAME = 'hakios-data-probe-ro'
HELPER = '/data/local/tmp/hakios-data-probe'


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def adb_shell(serial, command):
    return subprocess.check_output(['adb', '-s', serial, 'shell', command], text=True).strip()


@contextmanager
def image_mapping(shell, part, extents, readonly=True):
    name = NAME if readonly else 'hakios-data-probe-seed'
    device = shell(f'cat /sys/class/block/{part}/dev')
    targets = []
    expected_table = []
    for logical, physical, length in extents:
        targets += ['linear', str(logical // 512), str(length // 512), f'/dev/block/{part}', str(physical // 512)]
        expected_table.append(f'{logical // 512}-{(logical + length) // 512}: linear, {device} {physical // 512}')
    mode = ' -ro ' if readonly else ' '
    shell('dmctl create ' + name + mode + ' '.join(map(shlex.quote, targets)))
    try:
        path = shell('dmctl getpath ' + name)
        require(re.fullmatch(r'/dev/block/dm-[0-9]+', path), 'Unexpected probe mapping path')
        require(shell(f'cat /sys/class/block/{Path(path).name}/dm/name') == name, 'Unexpected DM device identity')
        require(shell(f'blockdev --getro {path}') == ('1' if readonly else '0'), 'DM access mode mismatch')
        require(int(shell(f'blockdev --getsize64 {path}')) == SIZE, 'Probe mapping size mismatch')
        actual_table = shell('dmctl table ' + name).splitlines()[1:]
        require(actual_table == expected_table, 'DM table readback mismatch')
        yield path
    finally:
        shell('dmctl delete ' + name)


def digest_device(shell, path):
    return shell(f'set -o pipefail; dd if={path} bs={BLOCK} count={SIZE // BLOCK} 2>/dev/null | sha256sum').split()[0]


def validate(serial):
    def shell(command):
        return adb_shell(serial, command)

    require(shell('id -u') == '0', 'Root ADB is required')
    require(shell('getprop ro.product.device') == 'klee', 'Expected Klee')
    require(shell('getprop ro.boot.slot_suffix') == '_b', 'Expected Android slot B')
    require(shell('getprop sys.boot_completed') == '1', 'Android has not finished booting')
    boot_id = shell('cat /proc/sys/kernel/random/boot_id')
    first = shell(HELPER + ' inspect')
    header, *rows = first.splitlines()
    tag, inode, size, major, minor, count = header.split()
    require(tag == 'image' and int(size) == SIZE and int(count) == len(rows), 'Invalid helper response')
    dm = f'dm-{int(minor)}'
    require(shell(f'cat /sys/class/block/{dm}/dev') == f'{major}:{minor}', 'Mapper identity changed')
    require(shell(f'cat /sys/class/block/{dm}/dm/name') == 'userdata', 'Unexpected mapper name')
    part = shell('basename $(readlink -f /dev/block/by-name/userdata)')
    require(re.fullmatch(r'sd[a-z]+[0-9]+', part), 'Expected physical UFS partition')
    disk = re.fullmatch(r'(sd[a-z]+)[0-9]+', part)[1]
    require(shell(f'ls /sys/class/block/{dm}/slaves') == part, 'Unexpected userdata device stack')
    require(shell(f'cat /sys/class/block/{disk}/queue/logical_block_size') == str(BLOCK), 'Unexpected UFS block size')
    start = int(shell(f'cat /sys/class/block/{part}/start'))
    sectors = int(shell(f'cat /sys/class/block/{part}/size'))
    require(start % 8 == sectors % 8 == 0 and sectors > 0, 'Unaligned userdata geometry')
    require(int(shell(f'cat /sys/class/block/{disk}/size')) >= start + sectors, 'Partition exceeds UFS unit')
    require(int(shell(f'cat /sys/class/block/{dm}/size')) == sectors, 'Mapper size mismatch')
    device = shell(f'cat /sys/class/block/{part}/dev')
    # Filter this in Android: only emit geometry, target type, backing device and offset.
    table = shell("dmctl table userdata | awk 'NR > 1 {print $1, $2, $6, $7}'")
    require(table == f'0-{sectors}: default-key, {device} 0', 'Unexpected default-key mapping geometry')
    extents = []
    cursor = 0
    for row in rows:
        tag, logical, physical, length = row.split()
        logical, physical, length = map(int, (logical, physical, length))
        require(tag == 'extent' and logical == cursor and length > 0 and physical > 0
                and (logical | physical | length) % BLOCK == 0 and physical + length <= sectors * 512,
                'Invalid or out-of-bounds extent')
        require(all(physical + length <= e[1] or physical >= e[1] + e[2] for e in extents), 'Overlapping extents')
        extents.append((logical, physical, length))
        cursor += length
    require(cursor == SIZE, 'Incomplete extent coverage')
    require(shell(HELPER + ' inspect') == first, 'Extents changed before mapping')
    # Map only the allocated image, read-only. Do not remove any pre-existing device.
    with image_mapping(shell, part, extents) as path:
        mapped = digest_device(shell, path)
        raw = shell(HELPER + ' digest-raw').split()[0]
        require(re.fullmatch('[0-9a-f]{64}', mapped) and mapped == raw, f'Raw UFS and mapped SHA-256 differ: {raw} versus {mapped}')
        require(shell(HELPER + ' inspect') == first, 'Extents changed while reading')
        require(shell('cat /proc/sys/kernel/random/boot_id') == boot_id, 'Android rebooted during validation')
        return {'device': serial, 'boot_id': boot_id, 'inode': int(inode), 'image_bytes': SIZE,
                'userdata_partition': part, 'userdata_first_sector': start, 'userdata_sectors': sectors,
                'logical_block_bytes': BLOCK, 'extents': extents, 'sha256': mapped,
                'status': 'read-only validation; never a write lease'}


def same_record(a, b):
    return {k: v for k, v in a.items() if k != 'boot_id'} == {k: v for k, v in b.items() if k != 'boot_id'}


def seed_probe(serial, before_path, after_path, image):
    """Initialize exactly the disposable image by means of a verified DM mapping."""
    before = json.loads(before_path.read_text())
    after = json.loads(after_path.read_text())
    require(before['boot_id'] != after['boot_id'] and same_record(before, after), 'A matching record from two distinct Android boots is required')
    fresh = validate(serial)
    fresh = json.loads(json.dumps(fresh))
    require(same_record(fresh, after) and fresh['boot_id'] == after['boot_id'], 'Revalidate after the latest Android boot before seeding')
    require(image.stat().st_size == SIZE, 'Seed must fit the probe exactly')
    with image.open('rb') as stream:
        head = stream.read(BLOCK)
        require(head[32:36] == b'NXSB' and int.from_bytes(head[40:48], 'little') == SIZE // BLOCK,
                'Seed does not contain a matching APFS container')
        stream.seek(0)
        expected = hashlib.file_digest(stream, 'sha256').hexdigest()
    require(expected != fresh['sha256'], 'Seed already installed')

    def shell(command):
        return adb_shell(serial, command)

    extents = fresh['extents']
    mapping = shell(HELPER + ' inspect')
    parsed = [list(map(int, row.split()[1:])) for row in mapping.splitlines()[1:]]
    require(parsed == extents and int(mapping.splitlines()[0].split()[1]) == fresh['inode'], 'Probe changed before seed staging')
    remote = shell('mktemp /data/local/tmp/hakios-probe-seed.XXXXXXXX')
    require(re.fullmatch(r'/data/local/tmp/hakios-probe-seed\.[A-Za-z0-9]+', remote), 'Unexpected staging path')
    try:
        subprocess.run(['adb', '-s', serial, 'push', str(image), remote], check=True)
        require(shell(f'sha256sum {remote}').split()[0] == expected, 'Staging digest mismatch')
        require(shell(HELPER + ' inspect') == mapping and shell('cat /proc/sys/kernel/random/boot_id') == fresh['boot_id'], 'Mapping changed before seeding')
        with image_mapping(shell, fresh['userdata_partition'], extents, readonly=False) as path:
            require(digest_device(shell, path) == fresh['sha256'], 'Probe bytes changed before seeding')
            require(shell(HELPER + ' inspect') == mapping, 'Extent pin changed before seeding')
            shell(f'dd if={remote} of={path} bs={BLOCK} count={SIZE // BLOCK} conv=fsync,notrunc')
            require(digest_device(shell, path) == expected, 'APFS seed readback mismatch')
            require(shell(HELPER + ' inspect') == mapping, 'Extent pin changed while seeding')
    finally:
        shell(f'rm -- {remote}')
    result = validate(serial)
    require(result['sha256'] == expected, 'APFS seed does not match direct UFS reads')
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('serial')
    parser.add_argument('output', type=Path, help='New read-only validation record')
    parser.add_argument('--seed-image', type=Path, help='Explicitly initialize the 64 MiB disposable image')
    parser.add_argument('--proof-before', type=Path)
    parser.add_argument('--proof-after', type=Path)
    args = parser.parse_args()
    require(not args.output.exists(), 'Refusing to overwrite an existing record')
    if args.seed_image:
        require(args.proof_before and args.proof_after, 'Two verified reboot records are required for seeding')
        result = seed_probe(args.serial, args.proof_before, args.proof_after, args.seed_image)
    else:
        result = validate(args.serial)
    with args.output.open('x') as out:
        json.dump(result, out, indent=2)
        out.write('\n')
    print(f"Validated {len(result['extents'])} extents, {result['image_bytes']} bytes, SHA-256 {result['sha256']}")


if __name__ == '__main__':
    main()
