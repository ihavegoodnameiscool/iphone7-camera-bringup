#!/usr/bin/env python3
"""Build the ISP test initrd: the debug initrd plus Apple's H9ISP firmware.

The kernel's hx-isp driver calls request_firmware() in probe, which runs at
device_initcall level.  The initramfs is unpacked at rootfs_initcall level,
which runs *before* device_initcalls, so files under /lib/firmware in this
initrd are available to the driver at probe time.

This avoids embedding 4.5 MB+ of firmware into the kernel Image: pongoOS
allocates its kernel staging buffer from the compressed upload size, so a
much larger kernel is risky on the bootloader side.

Usage: python3 tools/build-isp-initrd.py
"""
import gzip
import hashlib
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BASE = ROOT / 'work' / 'debug-initrd.cpio.gz'
OUT = ROOT / 'work' / 'isp-initrd.cpio.gz'
FIRMWARE = [
    ROOT / 'work' / 'kernel' / 'research' / 'ios' / 'h9isp' / 'adc-dionysus.bin',
    ROOT / 'work' / 'kernel' / 'research' / 'ios' / 'h9isp' / 'adc-hephaestus.bin',
    ROOT / 'work' / 'kernel' / 'research' / 'ios' / 'h9isp' / 'adc-thaos.bin',
]

S_IFREG = 0o100000
S_IFDIR = 0o040000


def member(name, mode, ino, data):
    ns = name.encode() + b'\0'
    fields = [ino, mode, 0, 0, 1, 0, len(data), 0, 0, 0, 0, len(ns), 0]
    item = b'070701' + b''.join(f'{v:08x}'.encode() for v in fields) + ns
    item += bytes((-len(item)) % 4)
    item += data
    item += bytes((-len(item)) % 4)
    return item


def find_trailer_offset(data):
    i = 0
    while i + 110 <= len(data):
        h = data[i:i + 110]
        if h[:6] not in (b'070701', b'070702'):
            raise ValueError(f'bad newc magic at {i}')
        f = [int(h[6 + j * 8:14 + j * 8], 16) for j in range(13)]
        namesize, filesize = f[11], f[6]
        name = data[i + 110:i + 110 + namesize - 1].decode('utf8', 'replace')
        noff = i + 110 + namesize
        doff = (noff + 3) & ~3
        end = (doff + filesize + 3) & ~3
        if name == 'TRAILER!!!':
            return i
        i = end
    raise ValueError('no TRAILER in cpio')


def main():
    for f in FIRMWARE:
        if not f.is_file():
            sys.exit(f'missing firmware: {f}')
    data = gzip.decompress(BASE.read_bytes())
    trailer = find_trailer_offset(data)
    body = bytearray(data[:trailer])

    # Directory entries; a duplicate directory row is harmless to initramfs.
    ino = 9000
    for name in ('lib', 'lib/firmware'):
        body += member(name, S_IFDIR | 0o755, ino, b'')
        ino += 1

    for f in FIRMWARE:
        body += member('lib/firmware/' + f.name, S_IFREG | 0o644, ino,
                       f.read_bytes())
        ino += 1

    body += member('TRAILER!!!', 0, ino, b'')
    body += bytes((-len(body)) % 512)
    raw = bytes(body)
    OUT.write_bytes(gzip.compress(raw, compresslevel=9, mtime=0))
    print('initrd entries base bytes', trailer, 'firmware files', len(FIRMWARE))
    print('cpio', len(raw), 'gzip', OUT.stat().st_size, OUT)
    print('sha256', hashlib.sha256(OUT.read_bytes()).hexdigest())


if __name__ == '__main__':
    main()
