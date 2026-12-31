#!/usr/bin/env python3
"""thumb_png.py <thumbs.bin> <out.png> [record ...]   contact sheet of frames (default: 12 spread over the run)."""
import os, struct, sys, zlib
W, H, HDR, REC = 160, 90, 32, 64 + 160 * 90 * 3

def png(path, w, h, rgb):
    raw = b"".join(b"\0" + rgb[y * w * 3:(y + 1) * w * 3] for y in range(h))
    chunk = lambda t, d: struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))
    open(path, "wb").write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) +
                           chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b""))

def rgb(px):   # the stream holds full-range YCbCr (BT.601)
    o = bytearray(len(px)); c = lambda v: 0 if v < 0 else 255 if v > 255 else int(v)
    for i in range(0, len(px), 3):
        y, b, r = px[i], px[i + 1] - 128, px[i + 2] - 128
        o[i:i + 3] = bytes((c(y + 1.402 * r), c(y - .344 * b - .714 * r), c(y + 1.772 * b)))
    return o

def main():
    src, out, pick = sys.argv[1], sys.argv[2], [int(a) for a in sys.argv[3:]]
    n = (os.path.getsize(src) - HDR) // REC
    pick = [n + p if p < 0 else p for p in pick] or [n * i // 12 for i in range(12)]
    cols = min(4, len(pick)); rows = -(-len(pick) // cols)
    sheet = bytearray(cols * W * rows * H * 3)
    with open(src, "rb") as f:
        assert f.read(4) == b"XNTB", "not a thumbnail stream"
        for i, p in enumerate(pick):
            f.seek(HDR + p * REC + 64); px = rgb(f.read(W * H * 3))
            for y in range(H):
                o = ((i // cols * H + y) * cols * W + i % cols * W) * 3
                sheet[o:o + W * 3] = px[y * W * 3:(y + 1) * W * 3]
    png(out, cols * W, rows * H, bytes(sheet)); print(n, "frames; shown:", pick)
main()
