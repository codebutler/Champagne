#!/usr/bin/env python3
"""Compares two RGB PNGs pixel by pixel.

    compare_png.py ACTUAL REFERENCE [--max-diff N] [--ignore X0,Y0,X1,Y1 ...] [--only X0,Y0,X1,Y1]

Exits 0 when at most N pixels differ outside the ignored rectangles (the
blinking caret, for instance), and prints the bounding box of differences.
"""

import argparse
import struct
import sys
import zlib


def read_png(path):
    data = open(path, 'rb').read()
    assert data[:8] == b'\x89PNG\r\n\x1a\n', f'{path}: not a PNG'
    pos, idat, width = 8, b'', 0
    while pos < len(data):
        n, kind = struct.unpack('>I4s', data[pos:pos + 8])
        body = data[pos + 8:pos + 8 + n]
        if kind == b'IHDR':
            width, height, depth, ctype = struct.unpack('>IIBB', body[:10])
            assert depth == 8 and ctype in (2, 6), f'{path}: unsupported PNG (depth {depth}, type {ctype})'
            bpp = 3 if ctype == 2 else 4
        elif kind == b'IDAT':
            idat += body
        pos += 12 + n
    raw = zlib.decompress(idat)
    stride = width * bpp
    rows, prev = [], bytearray(stride)
    for y in range(height):
        f = raw[y * (stride + 1)]
        line = bytearray(raw[y * (stride + 1) + 1:(y + 1) * (stride + 1)])
        for i in range(stride):
            a = line[i - bpp] if i >= bpp else 0
            b = prev[i]
            c = prev[i - bpp] if i >= bpp else 0
            if f == 1:
                line[i] = (line[i] + a) & 0xFF
            elif f == 2:
                line[i] = (line[i] + b) & 0xFF
            elif f == 3:
                line[i] = (line[i] + (a + b) // 2) & 0xFF
            elif f == 4:
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                line[i] = (line[i] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 0xFF
        rows.append(bytes(line[j:j + 3] for j in range(0, stride, bpp)) if bpp == 4 else bytes(line))
        prev = line
    if bpp == 4:
        rows = [b''.join(r) for r in rows]
    return width, height, rows


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('actual')
    ap.add_argument('reference')
    ap.add_argument('--max-diff', type=int, default=0)
    ap.add_argument('--ignore', action='append', default=[])
    ap.add_argument('--only', help='compare just this rectangle')
    a = ap.parse_args()
    w1, h1, r1 = read_png(a.actual)
    w2, h2, r2 = read_png(a.reference)
    if (w1, h1) != (w2, h2):
        print(f'size differs: {w1}x{h1} vs {w2}x{h2}')
        return 1
    ignore = [tuple(int(v) for v in s.split(',')) for s in a.ignore]
    only = tuple(int(v) for v in a.only.split(',')) if a.only else (0, 0, w1, h1)
    n, box = 0, None
    for y in range(h1):
        if r1[y] == r2[y]:
            continue
        for x in range(w1):
            if r1[y][3 * x:3 * x + 3] == r2[y][3 * x:3 * x + 3]:
                continue
            if any(x0 <= x < x1 and y0 <= y < y1 for x0, y0, x1, y1 in ignore):
                continue
            if not (only[0] <= x < only[2] and only[1] <= y < only[3]):
                continue
            n += 1
            box = (x, y, x, y) if box is None else (min(box[0], x), min(box[1], y), max(box[2], x), max(box[3], y))
    print(f'{n} pixels differ' + (f' within {box}' if box else ''))
    return 0 if n <= a.max_diff else 1


if __name__ == '__main__':
    sys.exit(main())
