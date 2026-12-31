#!/usr/bin/env python3
"""Send the freshly verified 32 GiB Data lease before XNU mounts /private/var."""
import argparse
import hashlib
import importlib.util
import json
import lzma
import os
from pathlib import Path
import re
import socket
import struct
import subprocess
import time
import uuid

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location('data32', HERE / 'android-data32.py')
android = importlib.util.module_from_spec(spec)
spec.loader.exec_module(android)
spec = importlib.util.spec_from_file_location('xnu_probe', HERE / 'xnu-data-probe.py')
xnu = importlib.util.module_from_spec(spec)
spec.loader.exec_module(xnu)
require = android.require

CANARY = '/data/local/tmp/hakios-data32-canary'
CANARY_BYTES = 1 << 20


def write_canary(serial, record):
    """Put random bytes in Android's /data (F2FS on the same userdata partition) before the XNU boot."""
    data = os.urandom(CANARY_BYTES)
    subprocess.run(['adb', '-s', serial, 'exec-in', f'dd of={CANARY} bs=4096 conv=fsync'],
                   input=data, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    android.shell(serial, 'sync')
    digest = hashlib.sha256(data).hexdigest()
    require(android.shell(serial, f'sha256sum {CANARY}').split()[0] == digest, 'Android canary readback differs')
    require(android.inspect(serial) == record, 'Android mapping changed while writing the canary')
    return {'path': CANARY, 'bytes': CANARY_BYTES, 'sha256': digest, 'boot_id': record['boot_id']}


def check_canary(serial, sidecar):
    """After the phone is back in Android: the canary written before the XNU boot is byte for byte the same."""
    record = json.loads(sidecar.read_text())
    require(android.shell(serial, 'id -u') == '0' and android.shell(serial, 'getprop ro.product.device') == 'klee',
            'Expected rooted Klee')
    require(android.shell(serial, 'getprop ro.boot.slot_suffix') == '_b' and
            android.shell(serial, 'getprop sys.boot_completed') == '1', 'Expected fully booted Android slot B')
    require(android.shell(serial, 'cat /proc/sys/kernel/random/boot_id') != record['boot_id'],
            'The phone has not rebooted since the canary was written')
    require(android.shell(serial, f'wc -c < {record["path"]}').strip() == str(record['bytes']),
            'Android canary size changed')
    digest = android.shell(serial, f'sha256sum {record["path"]}').split()[0]
    require(digest == record['sha256'], 'Android canary content changed')
    print(f'PASS: Android canary {record["path"]} intact after the XNU session '
          f'({record["bytes"]} bytes, SHA-256 {digest})', flush=True)


def current_manifest(serial):
    record = android.inspect(serial)
    digest = android.read_header(serial, record)
    extents = record['extents']
    entries = b''.join(struct.pack('<II', p // 4096, n // 4096) for _, p, n in extents)
    header = struct.pack('<8sIIQQQQ16s32s', b'HKDATA32', 96 + len(entries), len(extents),
                         record['first_sector'] // 8, record['sectors'] // 8, record['bytes'] // 4096,
                         record['inode'], uuid.UUID(record['boot_id']).bytes, bytes.fromhex(digest))
    return record, header + entries


def capture(wire, logfile):
    deadline = time.monotonic() + 100
    conn = None
    while time.monotonic() < deadline:
        try:
            with xnu.mux_socket() as sock:
                devices = [d for d in xnu.mux_request(sock, {'MessageType': 'ListDevices'}).get('DeviceList', [])
                           if d.get('Properties', {}).get('ConnectionType') == 'USB']
            if len(devices) == 1:
                conn = xnu.mux_socket()
                r = xnu.mux_request(conn, {'MessageType': 'Connect', 'DeviceID': devices[0]['DeviceID'], 'PortNumber': socket.htons(1)})
                if r.get('Number') == 0:
                    break
                conn.close()
                conn = None
        except (OSError, EOFError):
            if conn:
                conn.close()
                conn = None
        time.sleep(0.25)
    require(conn is not None, 'XNU USB log connection did not appear')
    conn.settimeout(1)
    deadline = time.monotonic() + 150
    with conn, logfile.open('xb') as log:
        recent = b''
        sent = False
        published = False
        springboard = False
        while time.monotonic() < deadline:
            try:
                piece = conn.recv(65536)
            except socket.timeout:
                continue
            if not piece:
                break
            log.write(piece)
            log.flush()
            recent = (recent + piece)[-256 * 1024:]
            if not sent and (b'ufs data32: awaiting live extent lease' in recent or b'ufs: boot benchmark HS-G5/2L:' in recent):
                # USB may start before the UFS partition table is published.
                # The verified HS-G5 benchmark is immediately followed by publication.
                time.sleep(1)
                conn.sendall(wire)
                sent = True
                print('Sent live 32 GiB extent manifest', flush=True)
            if b'ufs data32: REFUSED' in recent or b'ufs data32: lease deadline expired' in recent:
                raise RuntimeError('XNU refused Data lease; console recorded fallback')
            if not published and b'ufs data32: verified 32 GiB APFS Data' in recent:
                published = True
                print('XNU verified APFS Data and exact write windows', flush=True)
            if published and b'SpringBoard[' in recent:
                springboard = True
            if published and springboard and (re.search(rb'apfs-rw: [^\n]*ufs_darwin_var[^\n]*mounted read-write', recent) or (b'Mount on name: \t\t\t/private/var' in recent and b'Filesystem type name: \t\t\tapfs' in recent)):
                print('PASS: SpringBoard and APFS /private/var observed', flush=True)
                return
            if b'panic(' in recent:
                raise RuntimeError('XNU panic; check console')
    require(published and springboard, 'Data or SpringBoard did not complete; see console')
    print('Data was published and SpringBoard started; inspect mount status in the console', flush=True)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('serial')
    p.add_argument('--image', type=Path)
    p.add_argument('--payload', type=Path)
    p.add_argument('--log', type=Path)
    p.add_argument('--check-canary', type=Path, metavar='SIDECAR',
                   help='Check the Android /data canary recorded by an earlier flashing run')
    args = p.parse_args()
    if args.check_canary:
        check_canary(args.serial, args.check_canary)
        return
    record, wire = current_manifest(args.serial)
    commitment = hashlib.sha256(wire).hexdigest()
    print('Fresh Data32 commitment:', commitment, flush=True)
    if args.image is None:
        return
    require(args.payload and args.log and not args.log.exists(), 'A corresponding payload and new console log are required')
    binary = args.payload.read_bytes()
    cmdline = re.search(rb'usbmux=1 mali_boot=1 [^\x00]+', binary)
    require(cmdline and re.search(rb'(?<![a-z0-9_])ufs_data32=' + commitment.encode() + rb'(?= |$)', cmdline[0]), 'Boot image must commit to this Android session map')
    require(b'var_apfs=1' in cmdline[0] and b'ufs_write=' not in cmdline[0] and b'root_rw=' not in cmdline[0], 'Unexpected Data or other-write boot args')
    image = args.image.read_bytes()
    require(len(image) == 8388608 and image[:8] == b'ANDROID!', 'Unexpected init_boot image')
    disk = image[4096:4096 + struct.unpack_from('<I', image, 12)[0]]
    require(struct.unpack_from('<4sIII', disk) == (b'HKUB', 1, 2, 80), 'Unexpected HKUB payload')
    name, offset, length, _, _ = struct.unpack_from('<16sIIII', disk, 48)
    require(name.rstrip(b'\x00') == b'payload.lzma' and lzma.decompress(disk[offset:offset+length]) == binary, 'Image and payload differ')
    require(android.inspect(args.serial) == record, 'Android mapping or boot session changed before reboot')
    canary = write_canary(args.serial, record)
    canary_path = args.log.with_name(args.log.name + '.canary')
    with canary_path.open('x') as out:
        json.dump(canary, out, indent=2)
        out.write('\n')
    print(f'Android canary written ({canary["bytes"]} bytes, SHA-256 {canary["sha256"]}); '
          f'after the XNU session check it with --check-canary {canary_path}', flush=True)
    subprocess.run(['adb', '-s', args.serial, 'reboot', 'bootloader'], check=True)
    xnu.wait_for_fastboot(args.serial)
    base = ['fastboot', '-s', args.serial]
    for key, value in (('product', 'klee'), ('current-slot', 'b')):
        r = subprocess.run(base + ['getvar', key], check=True, text=True, capture_output=True)
        require(re.search(rf'{key}:\s*{value}\b', r.stdout + r.stderr), f'Unexpected fastboot {key}')
    subprocess.run(base + ['flash', 'init_boot_a', str(args.image)], check=True)
    subprocess.run(base + ['set_active', 'a'], check=True)
    subprocess.run(base + ['reboot'], check=True)
    capture(wire, args.log)


if __name__ == '__main__':
    main()
