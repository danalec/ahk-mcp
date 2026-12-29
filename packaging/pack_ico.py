#!/usr/bin/env python3
"""Assemble multi-resolution Windows .ico files from RGBA PNG frame files.

Frames < 256px are written as uncompressed 32-bit BGRA BITMAPINFOHEADER DIBs
with 1-bit AND masks for broad Win32/WiX compatibility; 256px frames are
embedded directly as PNG bytes per Windows Vista+ ICO conventions.
"""

from __future__ import annotations

import argparse
import os
import struct
import zlib
from typing import List, Tuple


def decode_rgba_png(path: str) -> Tuple[int, int, bytes]:
    with open(path, "rb") as f:
        data = f.read()
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError(f"Not a PNG file: {path}")

    pos = 8
    w = h = bd = ct = 0
    idat = bytearray()
    while pos < len(data):
        length = struct.unpack(">I", data[pos : pos + 4])[0]
        chunk_type = data[pos + 4 : pos + 8]
        chunk = data[pos + 8 : pos + 8 + length]
        pos += 12 + length
        if chunk_type == b"IHDR":
            w, h, bd, ct = struct.unpack(">IIBB", chunk[:10])
        elif chunk_type == b"IDAT":
            idat.extend(chunk)
        elif chunk_type == b"IEND":
            break

    if bd != 8 or ct not in (2, 6):
        raise ValueError(f"Unsupported PNG format (bd={bd}, ct={ct}) in {path}")

    bpp = 4 if ct == 6 else 3
    raw = zlib.decompress(bytes(idat))
    stride = w * bpp + 1
    out = bytearray(w * h * 4)
    prev = bytearray(w * bpp)

    for y in range(h):
        flt = raw[y * stride]
        cur = bytearray(raw[y * stride + 1 : (y + 1) * stride])
        for i in range(len(cur)):
            a = cur[i - bpp] if i >= bpp else 0
            b = prev[i]
            c = prev[i - bpp] if i >= bpp else 0
            if flt == 1:
                cur[i] = (cur[i] + a) & 0xFF
            elif flt == 2:
                cur[i] = (cur[i] + b) & 0xFF
            elif flt == 3:
                cur[i] = (cur[i] + ((a + b) >> 1)) & 0xFF
            elif flt == 4:
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                pr = a if (pa <= pb and pa <= pc) else (b if pb <= pc else c)
                cur[i] = (cur[i] + pr) & 0xFF
        prev = cur

        dst_row = y * w * 4
        if bpp == 4:
            out[dst_row : dst_row + w * 4] = cur
        else:
            for x in range(w):
                si = x * 3
                di = dst_row + x * 4
                out[di] = cur[si]
                out[di + 1] = cur[si + 1]
                out[di + 2] = cur[si + 2]
                out[di + 3] = 255

    return w, h, bytes(out)


def encode_dib_frame(w: int, h: int, rgba: bytes) -> bytes:
    header = struct.pack(
        "<IiiHHIIiiII",
        40,      # biSize
        w,       # biWidth
        h * 2,   # biHeight (XOR + AND)
        1,       # biPlanes
        32,      # biBitCount
        0,       # biCompression (BI_RGB)
        w * h * 4,
        0,
        0,
        0,
        0,
    )
    xor_buf = bytearray(w * h * 4)
    and_stride = ((w + 31) // 32) * 4
    and_buf = bytearray(and_stride * h)

    for y in range(h):
        src_y = h - 1 - y
        for x in range(w):
            si = (src_y * w + x) * 4
            di = (y * w + x) * 4
            r, g, b, a = rgba[si], rgba[si + 1], rgba[si + 2], rgba[si + 3]
            xor_buf[di] = b
            xor_buf[di + 1] = g
            xor_buf[di + 2] = r
            xor_buf[di + 3] = a
            if a < 128:
                byte_idx = y * and_stride + (x >> 3)
                and_buf[byte_idx] |= 0x80 >> (x & 7)

    return header + bytes(xor_buf) + bytes(and_buf)


def build_ico(png_paths: List[str], out_path: str) -> None:
    frames: List[Tuple[int, int, bytes]] = []
    for p in png_paths:
        w, h, rgba = decode_rgba_png(p)
        if w >= 256 or h >= 256:
            with open(p, "rb") as f:
                payload = f.read()
        else:
            payload = encode_dib_frame(w, h, rgba)
        frames.append((w, h, payload))

    count = len(frames)
    offset = 6 + 16 * count
    entries = bytearray()
    blobs = bytearray()

    for w, h, payload in frames:
        bw = 0 if w >= 256 else w
        bh = 0 if h >= 256 else h
        entries.extend(struct.pack("<BBBBHHII", bw, bh, 0, 0, 1, 32, len(payload), offset))
        blobs.extend(payload)
        offset += len(payload)

    os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
    with open(out_path, "wb") as f:
        f.write(struct.pack("<HHH", 0, 1, count))
        f.write(entries)
        f.write(blobs)


def main() -> None:
    parser = argparse.ArgumentParser(description="Pack PNG frames into a multi-size Windows .ico")
    parser.add_argument("--out", required=True, help="Output .ico path")
    parser.add_argument("frames", nargs="+", help="Input RGBA PNG paths ordered small->large")
    args = parser.parse_args()
    build_ico(args.frames, args.out)


if __name__ == "__main__":
    main()
