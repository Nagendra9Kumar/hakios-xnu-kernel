#!/usr/bin/env python3
"""One-shot native XNU validation of the disposable 64 MiB Android image.

The input boot image must contain only the manifest commitment as ufs_data_probe.
Revalidate on the running Android boot, transition directly to fastboot, flash
init_boot_a only, and send the manifest in RAM over the XNU USB log connection.
No saved map is accepted as input; no XNU write interface is enabled.
"""
import argparse
import hashlib
import importlib.util
import lzma
import plistlib
import re
import socket
import struct
import subprocess
import time
from pathlib import Path


HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location('android_probe', HERE / 'android-data-probe.py')
android = importlib.util.module_from_spec(spec)
spec.loader.exec_module(android)


def manifest(record):
    start = record['userdata_first_sector']
    sectors = record['userdata_sectors']
    extents = record['extents']
    android.require(start % 8 == sectors % 8 == 0 and 0 < len(extents) <= 128,
                    'Manifest exceeds native probe geometry')
    return struct.pack('<8sQQQII32s', b'HKDPRB01', start // 8, sectors // 8,
                       record['image_bytes'], len(extents), 0, bytes.fromhex(record['sha256'])) + b''.join(
        struct.pack('<QQ', physical, length) for _, physical, length in extents)


def receive(sock, length):
    data = bytearray()
    while len(data) < length:
        piece = sock.recv(length - len(data))
        if not piece:
            raise EOFError('USB multiplexing connection closed')
        data.extend(piece)
    return data


def mux_request(sock, request):
    body = plistlib.dumps(request)
    sock.sendall(struct.pack('<IIII', len(body) + 16, 1, 8, 1) + body)
    length = struct.unpack('<I', receive(sock, 16)[:4])[0]
    return plistlib.loads(receive(sock, length - 16))


def mux_socket():
    sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    sock.settimeout(4)
    sock.connect('/var/run/usbmuxd')
    return sock


def wait_for_fastboot(serial):
    deadline = time.monotonic() + 60
    while time.monotonic() < deadline:
        devices = subprocess.check_output(['fastboot', 'devices'], text=True).splitlines()
        if any(line.split()[0] == serial for line in devices if line.strip()):
            return
        time.sleep(0.5)
    raise RuntimeError('No matching fastboot device; Android may have rebooted normally. No image was flashed.')


def capture_probe(payload, logfile):
    deadline = time.monotonic() + 100
    conn = None
    while time.monotonic() < deadline:
        try:
            with mux_socket() as sock:
                devices = [d for d in mux_request(sock, {'MessageType': 'ListDevices'}).get('DeviceList', [])
                           if d.get('Properties', {}).get('ConnectionType') == 'USB']
            if len(devices) == 1:
                conn = mux_socket()
                response = mux_request(conn, {'MessageType': 'Connect', 'DeviceID': devices[0]['DeviceID'],
                                              'PortNumber': socket.htons(1)})
                if response.get('Number') == 0:
                    break
                conn.close()
                conn = None
        except (OSError, EOFError):
            if conn:
                conn.close()
                conn = None
        time.sleep(0.5)
    android.require(conn is not None, 'XNU USB log connection did not appear')
    conn.settimeout(1)
    with conn, logfile.open('xb') as log:
        # Wait for native storage and SpringBoard to be up. The one-shot request
        # must not be sent while the UFS partition table is still being scanned.
        deadline = time.monotonic() + 100
        recent = b''
        sent = False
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
            if not sent and (b'SpringBoard[' in recent or b'Early boot complete' in recent):
                conn.sendall(payload)
                sent = True
            if sent and b'ufs data probe: APFS Data canary MATCH, published /dev/ufs_hakios_probe read-only' in recent:
                print('PASS: XNU native digest, APFS Data canary, and read-only device publication')
                return
            if sent and (b'ufs data probe: REFUSED' in recent or b'ufs data probe: native SHA-256 MISMATCH' in recent or b'ufs data probe: APFS canary FAILED' in recent):
                raise RuntimeError('XNU refused or could not verify the probe; see console log')
    raise RuntimeError('XNU native read probe did not complete; see console log')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('serial')
    parser.add_argument('seed', type=Path)
    parser.add_argument('--image', type=Path, help='Verified test init_boot.img (slot A only)')
    parser.add_argument('--payload', type=Path, help='Corresponding unpacked payload for commitment verification')
    parser.add_argument('--log', type=Path)
    args = parser.parse_args()
    fresh = android.validate(args.serial)
    with args.seed.open('rb') as seed:
        expected = hashlib.file_digest(seed, 'sha256').hexdigest()
    android.require(fresh['sha256'] == expected, 'Current Android data probe differs from expected APFS seed')
    wire = manifest(fresh)
    commitment = hashlib.sha256(wire).hexdigest()
    print('Fresh XNU manifest commitment:', commitment, flush=True)
    if args.image is None:
        return
    android.require(args.payload and args.log and not args.log.exists(), 'An unpacked payload and new console log path are required')
    binary = args.payload.read_bytes()
    cmdline = re.search(rb'usbmux=1 mali_boot=1 [^\x00]+', binary)
    android.require(cmdline and re.search(rb'(?<![a-z0-9_])ufs_data_probe=' + commitment.encode() + rb'(?= |$)', cmdline[0]),
                    'Test payload does not commit to current Android mapping')
    android.require(b'ufs_write=' not in cmdline[0] and b'root_rw=' not in cmdline[0], 'Test payload enables write access')
    image = args.image.read_bytes()
    android.require(len(image) == 8388608 and image[:8] == b'ANDROID!', 'Unexpected init_boot image format')
    ramdisk_size = struct.unpack_from('<I', image, 12)[0]
    disk = image[4096:4096 + ramdisk_size]
    android.require(struct.unpack_from('<4sIII', disk) == (b'HKUB', 1, 2, 80), 'Unexpected HKUB payload')
    name, offset, length, _, _ = struct.unpack_from('<16sIIII', disk, 48)
    android.require(name.rstrip(b'\x00') == b'payload.lzma' and lzma.decompress(disk[offset:offset+length]) == binary,
                    'Test init_boot and committed payload do not match')
    android.require(android.adb_shell(args.serial, 'cat /proc/sys/kernel/random/boot_id') == fresh['boot_id'],
                    'Android restarted after validation')
    subprocess.run(['adb', '-s', args.serial, 'reboot', 'bootloader'], check=True)
    wait_for_fastboot(args.serial)
    base = ['fastboot', '-s', args.serial]
    for key, value in (('product', 'klee'), ('current-slot', 'b')):
        output = subprocess.run(base + ['getvar', key], check=True, capture_output=True, text=True)
        android.require(re.search(rf'{key}:\s*{value}\b', output.stdout + output.stderr), f'Unexpected fastboot {key}')
    subprocess.run(base + ['flash', 'init_boot_a', str(args.image)], check=True)
    subprocess.run(base + ['set_active', 'a'], check=True)
    subprocess.run(base + ['reboot'], check=True)
    capture_probe(wire, args.log)


if __name__ == '__main__':
    main()
