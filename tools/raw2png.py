#!/usr/bin/env python3
"""Convert a raw camera buffer to an 8-bit grayscale PNG for inspection.

Usage: raw2png.py <input.bin> <output.png> <width> <height> [options]
  --bpp N        bytes per pixel (1,2,3)              default 1
  --le           little-endian 16-bit (default big)   (16-bit only)
  --big          big-endian 16-bit                    (default)
  --offset N     skip N bytes at the start            default 0
  --stride N     row stride in bytes                  default width*bpp
  --shift N      right-shift 16-bit samples by N      default 8 (for RAW16)
  --invert       invert output
  --gamma F      apply output gamma F (e.g. 0.45)      default none

Writes PNG with no external dependencies (zlib + struct only).
"""
import argparse
import struct
import sys
import zlib


def png_gray(path, width, height, rows):
    raw = b"".join(b"\x00" + bytes(r) for r in rows)

    def chunk(tag, data):
        c = struct.pack(">I", len(data)) + tag + data
        return c + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

    hdr = struct.pack(">IIBBBBB", width, height, 8, 0, 0, 0, 0)
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n")
        f.write(chunk(b"IHDR", hdr))
        f.write(chunk(b"IDAT", zlib.compress(raw, 6)))
        f.write(chunk(b"IEND", b""))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("input")
    ap.add_argument("output")
    ap.add_argument("width", type=int)
    ap.add_argument("height", type=int)
    ap.add_argument("--bpp", type=int, default=1, choices=(1, 2, 3))
    ap.add_argument("--le", action="store_true")
    ap.add_argument("--offset", type=int, default=0)
    ap.add_argument("--stride", type=int, default=0)
    ap.add_argument("--shift", type=int, default=8)
    ap.add_argument("--invert", action="store_true")
    ap.add_argument("--gamma", type=float, default=0)
    a = ap.parse_args()

    data = open(a.input, "rb").read()
    bpp = a.bpp
    stride = a.stride or a.width * bpp
    need = a.offset + stride * a.height
    if len(data) < need:
        print("warning: file shorter than needed (%d < %d)" % (len(data), need),
              file=sys.stderr)

    lut = None
    if a.gamma:
        lut = [min(255, max(0, int(round(255.0 * ((i / 255.0) ** a.gamma)))))
               for i in range(256)]

    rows = []
    for y in range(a.height):
        base = a.offset + y * stride
        row = bytearray(a.width)
        for x in range(a.width):
            if bpp == 1:
                v = data[base + x]
            elif bpp == 2:
                s = struct.unpack_from("<H" if a.le else ">H", data, base + 2 * x)[0]
                v = (s >> a.shift) & 0xFF
            else:
                # simple luminance of an RGB triple
                r = data[base + 3 * x]
                g = data[base + 3 * x + 1]
                b = data[base + 3 * x + 2]
                v = (r * 77 + g * 150 + b * 29) >> 8
            if lut:
                v = lut[v]
            if a.invert:
                v = 255 - v
            row[x] = v
        rows.append(row)
    png_gray(a.output, a.width, a.height, rows)
    print("wrote %s (%dx%d)" % (a.output, a.width, a.height))


if __name__ == "__main__":
    main()
