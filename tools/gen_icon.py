#!/usr/bin/env python3
"""Generate the 32x32 ROM banner icon as a 4-bit indexed PNG (16 colours).

ndstool requires banner icons to fit a 16-colour palette.  Pure standard
library: no PIL or other third-party dependency.
"""
import os
import struct
import zlib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SIZE = 32

# 16 palette entries including transparent index 0.
PALETTE = [
    (0, 0, 0),        # 0 transparent corner
    (16, 22, 58),     # 1 bg dark
    (20, 27, 70),     # 2 bg mid
    (24, 32, 82),     # 3 bg bright
    (236, 70, 90),    # 4 red base
    (251, 150, 163),  # 5 red light
    (165, 49, 63),    # 6 red dark
    (250, 205, 58),   # 7 yellow base
    (253, 227, 151),  # 8 yellow light
    (175, 143, 41),   # 9 yellow dark
    (56, 198, 226),   # 10 cyan base
    (143, 227, 242),  # 11 cyan light
    (39, 139, 158),   # 12 cyan dark
    (98, 204, 84),    # 13 green base
    (167, 231, 159),  # 14 green light
    (69, 143, 59),    # 15 green dark
]

BG = [1, 2, 3]
BLOCK_PAL = [
    (4, 5, 6),      # red
    (7, 8, 9),      # yellow
    (10, 11, 12),   # cyan
    (13, 14, 15),   # green
]

pix = [[0 for _ in range(SIZE)] for _ in range(SIZE)]

for y in range(SIZE):
    dx = min(y, SIZE - 1 - y)
    if dx <= 1:
        bg = BG[0]
    elif dx <= 3:
        bg = BG[1]
    else:
        bg = BG[2]
    for x in range(SIZE):
        corner = min(x, SIZE - 1 - x) + min(y, SIZE - 1 - y)
        pix[y][x] = 0 if corner < 2 else bg

# 2x2 glossy blocks, each 12x12, with 2px margin and gap.
for by in range(2):
    for bx in range(2):
        base_i, light_i, dark_i = BLOCK_PAL[by * 2 + bx]
        x0 = 2 + bx * 15
        y0 = 2 + by * 15
        s = 13
        b = 2
        for yy in range(s):
            for xx in range(s):
                gx, gy = x0 + xx, y0 + yy
                if xx == 0 or yy == 0:
                    c = light_i
                elif xx == s - 1 or yy == s - 1:
                    c = dark_i
                elif xx < b or yy < b:
                    c = light_i
                elif xx >= s - b or yy >= s - b:
                    c = dark_i
                else:
                    c = base_i
                pix[gy][gx] = c

# 4-bit indexed rows, filter byte 0 at the start of every row.
raw = bytearray()
for y in range(SIZE):
    raw.append(0)
    for x in range(0, SIZE, 2):
        raw.append((pix[y][x] << 4) | pix[y][x + 1])


def chunk(tag, data):
    return (struct.pack(">I", len(data)) + tag + data +
            struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF))


png = b"\x89PNG\r\n\x1a\n"
png += chunk(b"IHDR", struct.pack(">IIBBBBB", SIZE, SIZE, 4, 3, 0, 0, 0))
plte = bytearray()
for r, g, b in PALETTE:
    plte += bytes((r, g, b))
png += chunk(b"PLTE", bytes(plte))
trns = bytes([0] + [255] * 15)
png += chunk(b"tRNS", trns)
png += chunk(b"IDAT", zlib.compress(bytes(raw), 9))
png += chunk(b"IEND", b"")

out = os.path.join(ROOT, "icon.png")
with open(out, "wb") as f:
    f.write(png)
print("wrote icon.png (4-bit indexed, 16 colours)")
