#!/usr/bin/env python3
"""Bake anti-aliased UI font atlases from DejaVu Sans Bold.

The DS front-end draws text with pre-rasterised 8-bit coverage masks:
  * top screen (16bpp): full per-pixel alpha blending
  * bottom screen (8bpp): ordered 4x4 Bayer dithering of the same coverage

Run this script with Python 3 + Pillow and the DejaVu fonts installed:
    python3 tools/gen_font.py
Outputs source/font.h and source/font_atlas.c (checked in, so normal builds
do not need Python or Pillow).

DejaVu Sans is distributed under the Bitstream Vera / DejaVu license, which
permits embedding and redistribution.  Only rasterised glyph coverage masks
are embedded here.
"""
from __future__ import annotations

import os
import sys

try:
    from PIL import Image, ImageDraw, ImageFont
except ImportError:
    sys.exit("Pillow is required: pip install pillow")

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
FONT_PATHS = [
    "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
    "C:/Windows/Fonts/segoeuib.ttf",
    "C:/Windows/Fonts/arialbd.ttf",
]
FIRST = 32
LAST = 126
SIZES = [
    # name, enum, pixel size (em), coverage gain
    ("SMALL", "BB_FONT_SMALL", 12, 1.12),
    ("BODY", "BB_FONT_BODY", 16, 1.06),
    ("VALUE15", "BB_FONT_VALUE15", 15, 1.07),
    ("MEDIUM", "BB_FONT_MEDIUM", 20, 1.04),
    ("LARGE", "BB_FONT_LARGE", 28, 1.00),
]


def find_font() -> str:
    for p in FONT_PATHS:
        if os.path.exists(p):
            return p
    sys.exit("No DejaVu Sans Bold (or fallback) font found")


def rasterise(font_path: str, px: int, gain: float):
    font = ImageFont.truetype(font_path, px)
    ascent, descent = font.getmetrics()
    glyphs = []
    blobs = []
    offset = 0
    for code in range(FIRST, LAST + 1):
        ch = chr(code)
        advance = int(round(font.getlength(ch)))
        if ch == " ":
            glyphs.append((offset, 0, 0, 0, 0, max(1, advance)))
            continue
        # anchor 'ls' = left baseline; bbox is relative to the baseline.
        bbox = font.getbbox(ch, anchor="ls")
        left, top_rel, right, bottom_rel = bbox
        w = max(0, right - left)
        h = max(0, bottom_rel - top_rel)
        # top relative to the line's ascent top (positive = below line top)
        top = ascent + top_rel
        if w == 0 or h == 0:
            glyphs.append((offset, 0, 0, 0, 0, max(1, advance)))
            continue
        # Render at a consistent sub-pixel origin.  Using 'ls' at (0,0) with
        # a padded canvas avoids clipping negative left/top bearings.
        pad = max(abs(left), abs(top_rel), 2) + 2
        canvas = Image.new("L", (w + pad * 2, h + pad * 2), 0)
        draw = ImageDraw.Draw(canvas)
        draw.text((pad, pad), ch, font=font, fill=255, anchor="ls")
        # bbox in canvas coordinates: left-pad?  anchor ls at (pad,pad) places
        # baseline at y=pad, left pen origin at x=pad, so glyph bbox is
        # [pad+left, pad+top_rel, pad+right, pad+bottom_rel].
        x0 = pad + left
        y0 = pad + top_rel
        crop = canvas.crop((x0, y0, x0 + w, y0 + h))
        data = bytearray(crop.tobytes())
        if gain != 1.0:
            for i, v in enumerate(data):
                nv = int(v * gain + 0.5)
                data[i] = 255 if nv > 255 else nv
        # Trim fully transparent rows/columns to keep the ROM small, keeping
        # track of the adjusted bearing.
        def col_empty(x):
            return all(data[y * w + x] == 0 for y in range(h))

        def row_empty(y):
            return all(data[y * w + x] == 0 for x in range(w))

        trim_l = 0
        while trim_l < w and col_empty(trim_l):
            trim_l += 1
        trim_r = 0
        while trim_r < w - trim_l and col_empty(w - 1 - trim_r):
            trim_r += 1
        trim_t = 0
        while trim_t < h and row_empty(trim_t):
            trim_t += 1
        trim_b = 0
        while trim_b < h - trim_t and row_empty(h - 1 - trim_b):
            trim_b += 1
        nw = w - trim_l - trim_r
        nh = h - trim_t - trim_b
        if nw <= 0 or nh <= 0:
            glyphs.append((offset, 0, 0, 0, 0, max(1, advance)))
            continue
        trimmed = bytearray()
        for y in range(trim_t, h - trim_b):
            trimmed += data[y * w + trim_l : y * w + w - trim_r]
        glyphs.append((offset, nw, nh, left + trim_l, top + trim_t, max(1, advance)))
        blobs += trimmed
        offset += len(trimmed)
    return ascent, descent, glyphs, bytes(blobs)


def main() -> None:
    font_path = find_font()
    print("Using font:", font_path)
    fonts = []
    for name, enum, px, gain in SIZES:
        ascent, descent, glyphs, pixels = rasterise(font_path, px, gain)
        fonts.append((name, enum, px, ascent, descent, glyphs, pixels))
        print(f"  {name:6s} {px:2d}px  ascent={ascent} descent={descent} "
              f"pixels={len(pixels)} glyphs={len(glyphs)}")

    # ---- font.h -----------------------------------------------------------
    hdr = []
    hdr.append("// Anti-aliased UI font atlas for Block Blast DS.")
    hdr.append("// Generated by tools/gen_font.py from DejaVu Sans Bold; do not edit by hand.")
    hdr.append("#ifndef BLOCKBLAST_FONT_H_INCLUDED")
    hdr.append("#define BLOCKBLAST_FONT_H_INCLUDED")
    hdr.append("")
    hdr.append("#include <stdint.h>")
    hdr.append("")
    hdr.append("#define BB_FONT_FIRST 32")
    hdr.append("#define BB_FONT_LAST  126")
    hdr.append("#define BB_FONT_COUNT (BB_FONT_LAST - BB_FONT_FIRST + 1)")
    hdr.append("")
    hdr.append("typedef enum {")
    for i, (name, enum, *_rest) in enumerate(fonts):
        comma = "," if i + 1 < len(fonts) else ""
        hdr.append(f"    {enum} = {i}{comma}")
    hdr.append("} BbFontId;")
    hdr.append("")
    hdr.append("typedef struct {")
    hdr.append("    uint16_t offset;    // byte offset into pixels[]")
    hdr.append("    uint8_t w, h;       // coverage bitmap dimensions (0 = blank, e.g. space)")
    hdr.append("    int8_t left;        // bearing from pen origin to bitmap left")
    hdr.append("    int8_t top;         // pixels from line-box top to bitmap top")
    hdr.append("    uint8_t advance;    // pen advance in pixels")
    hdr.append("} BbGlyph;")
    hdr.append("")
    hdr.append("typedef struct {")
    hdr.append("    uint16_t ascent;")
    hdr.append("    uint16_t descent;")
    hdr.append("    uint16_t line_height;")
    hdr.append("    const BbGlyph *glyphs;")
    hdr.append("    const uint8_t *pixels;")
    hdr.append("} BbFont;")
    hdr.append("")
    hdr.append("extern const BbFont bb_fonts[];")
    hdr.append("")
    hdr.append("#endif")
    with open(os.path.join(ROOT, "source", "font.h"), "w", encoding="ascii") as f:
        f.write("\n".join(hdr) + "\n")

    # ---- font_atlas.c -----------------------------------------------------
    out = []
    out.append("// Generated by tools/gen_font.py - do not edit by hand.")
    out.append('#include "font.h"')
    out.append("")
    for name, enum, px, ascent, descent, glyphs, pixels in fonts:
        out.append(f"static const uint8_t font_px_{name}[{max(1, len(pixels))}] = {{")
        for i in range(0, len(pixels), 16):
            chunk = pixels[i:i + 16]
            out.append("    " + ",".join(str(b) for b in chunk) + ("," if i + 16 < len(pixels) else ""))
        if not pixels:
            out.append("    0")
        out.append("};")
        out.append("")
        out.append(f"static const BbGlyph font_gl_{name}[BB_FONT_COUNT] = {{")
        for g in glyphs:
            off, w, h, left, top, adv = g
            out.append(f"    {{{off},{w},{h},{left},{top},{adv}}},")
        out.append("};")
        out.append("")
    out.append("const BbFont bb_fonts[] = {")
    for name, enum, px, ascent, descent, glyphs, pixels in fonts:
        out.append(f"    {{{ascent},{descent},{ascent + descent},font_gl_{name},font_px_{name}}},")
    out.append("};")
    out.append("")
    with open(os.path.join(ROOT, "source", "font_atlas.c"), "w", encoding="ascii") as f:
        f.write("\n".join(out))
    print("Wrote source/font.h and source/font_atlas.c")


if __name__ == "__main__":
    main()
