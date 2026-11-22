#!/usr/bin/env python3
"""Parse the 0x116 pool-config GET response out of an IPC-arena dump.

Usage: parse-pools.py <ipc.bin>

The driver's 0x116 command lands in one of four 0x400-byte command slots at
IPC offset 0x16000.  The response count is a u16 at slot+0xc and the
descriptors are 16 bytes at slot+0x10:
  {u16 type; u16 slot; u16 granule; u16 count; u32 size; u16 0; u16 0x10}
"""
import struct
import sys

data = open(sys.argv[1], "rb").read()
base = 0x16000
found = False
for k in range(4):
    off = base + k * 0x400
    op = struct.unpack_from("<I", data, off + 4)[0]
    if op != 0x116:
        continue
    found = True
    count = struct.unpack_from("<H", data, off + 0xc)[0]
    print("slot %d: op=0x116 descriptors=%d" % (k, count))
    print("  idx  type  slot  gran  count        size")
    for i in range(count):
        b = off + 0x10 + 16 * i
        typ, slot, gran, cnt, size, q0, q1 = struct.unpack_from("<HHHHIHH", data, b)
        print("  %3d  0x%02x  0x%02x  0x%02x  %5d  %10d (0x%x)"
              % (i, typ, slot, gran, cnt, size, size))
if not found:
    print("no 0x116 response in this dump", file=sys.stderr)
    sys.exit(1)
