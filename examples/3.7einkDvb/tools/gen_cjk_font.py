#!/usr/bin/env python3
"""Generate the standby page's bitmap font (8x16 ASCII + 16x16 GB2312 CJK).

The firmware embeds the binary with EMBED_FILES; there is no font renderer on
the device.

Two sources are supported:

  --hex unifont.hex     GNU Unifont's native bitmap format. Preferred: the
                        pixels are copied verbatim, nothing is rasterised.
  --font font.ttf       A 16 px pixel TTF, rasterised with Pillow. Use this
                        only for a font that has no bitmap distribution.

Binary layout (little endian), see main/content/cjk_font.h:

    offset 0   "HLF1"
    offset 4   u16 version (1)
    offset 6   u16 latin_count
    offset 8   u16 cjk_count
    offset 10  u16 reserved
    offset 12  u32 cjk_offset  (latin starts at 16)
    ...
    latin glyphs  16 B each, 8 px wide, row-major, bit7 = leftmost
    cjk glyphs    32 B each, 16 px wide, row-major, 2 B/row, bit15 = leftmost
    index         cjk_count * { u16 codepoint; u16 glyph_index }, sorted

Usage:
    python tools/gen_cjk_font.py --hex fonts/unifont.hex --out main/content/cjk16.bin
    python tools/gen_cjk_font.py --hex fonts/unifont.hex --check 农历十月十一大雪
"""

import argparse
import gzip
import struct
import sys

MAGIC = b"HLF1"
VERSION = 1
CELL = 16
LATIN_RANGES = ((0x20, 0x7E), (0xA0, 0xFF))
ASCII_WIDTH = 8


def latin_index(cp):
    """Index into the half-width table, or -1."""
    if 0x20 <= cp <= 0x7E:
        return cp - 0x20
    if 0xA0 <= cp <= 0xFF:
        return (0x7E - 0x20 + 1) + (cp - 0xA0)
    return -1


def latin_count():
    return sum(hi - lo + 1 for lo, hi in LATIN_RANGES)


def gb2312_codepoints():
    """Every character GB2312 can represent."""
    out = set()
    for lead in range(0xA1, 0xF8):
        for trail in range(0xA1, 0xFF):
            try:
                out.add(ord(bytes((lead, trail)).decode("gb2312")))
            except UnicodeDecodeError:
                continue
    return sorted(out)


def open_maybe_gzip(path):
    with open(path, "rb") as probe:
        magic = probe.read(2)
    if magic == b"\x1f\x8b":
        return gzip.open(path, "rt", encoding="ascii", errors="replace")
    return open(path, "r", encoding="ascii", errors="replace")


def load_hex(path, wanted):
    """codepoint -> list of row integers (bit (width-1) = leftmost)."""
    glyphs = {}
    with open_maybe_gzip(path) as fp:
        for line in fp:
            line = line.split("#", 1)[0].strip()
            if not line or ":" not in line:
                continue
            code, bits = line.split(":", 1)
            try:
                cp = int(code, 16)
            except ValueError:
                continue
            if cp not in wanted:
                continue
            bits = bits.strip()
            if len(bits) == 32:
                width, step = 8, 2
            elif len(bits) == 64:
                width, step = 16, 4
            else:
                continue  # 24/32 px glyphs are outside the page's grid
            rows = [int(bits[i:i + step], 16) for i in range(0, len(bits), step)]
            glyphs[cp] = (width, rows)
    return glyphs


class TTFSource:
    def __init__(self, path, index=0):
        try:
            from PIL import Image, ImageDraw, ImageFont
        except ImportError:
            sys.exit("Pillow is required for --font: python -m pip install pillow")
        self.Image = Image
        self.ImageDraw = ImageDraw
        self.font = ImageFont.truetype(path, CELL, index=index,
                                       layout_engine=ImageFont.Layout.BASIC)
        name = self.font.getname()
        print("font: %s [%d] %s %s  ascent=%d descent=%d"
              % (path, index, name[0], name[1], *self.font.getmetrics()))

    def get(self, cp):
        canvas = self.Image.new("L", (CELL, CELL), 255)
        self.ImageDraw.Draw(canvas).text((0, 0), chr(cp), font=self.font,
                                         fill=0, anchor="la")
        pixels = canvas.load()
        rows = []
        for y in range(CELL):
            row = 0
            for x in range(CELL):
                if pixels[x, y] < 128:
                    row |= 1 << (15 - x)
            rows.append(row)
        if latin_index(cp) >= 0:
            return ASCII_WIDTH, [(row >> 8) & 0xFF for row in rows]
        return CELL, rows


def pack(rows, width):
    if width == ASCII_WIDTH:
        return bytes(rows)
    return b"".join(struct.pack("<H", row) for row in rows)


def art(width, rows):
    out = []
    for row in rows:
        out.append("".join("#" if (row >> (width - 1 - x)) & 1 else "."
                           for x in range(width)))
    return "\n".join(out)


def main():
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--hex", help="GNU Unifont .hex (or .hex.gz)")
    source.add_argument("--font", help="16 px TTF/OTF rasterised with Pillow")
    parser.add_argument("--font-index", type=int, default=0,
                        help="face index for a .ttc collection (0 = first)")
    parser.add_argument("--out", help="output .bin path")
    parser.add_argument("--check", default="", help="print these glyphs as ASCII art")
    parser.add_argument("--no-cjk", action="store_true",
                        help="ASCII/Latin-1 only (for a quick size check)")
    args = parser.parse_args()

    cjk_cps = [] if args.no_cjk else gb2312_codepoints()
    latin_cps = [cp for lo, hi in LATIN_RANGES for cp in range(lo, hi + 1)]
    wanted = set(latin_cps) | set(cjk_cps)
    wanted.discard(0x7F)

    if args.hex:
        table = load_hex(args.hex, wanted)
        get = lambda cp: table.get(cp)
        print("hex: %s  (%d glyphs in range)" % (args.hex, len(table)))
    else:
        ttf = TTFSource(args.font, args.font_index)
        get = lambda cp: ttf.get(cp)

    latin = bytearray()
    blank = []
    for cp in latin_cps:
        glyph = get(cp)
        if glyph is None:
            glyph = (ASCII_WIDTH, [0] * CELL)
        width, rows = glyph
        if width != ASCII_WIDTH:
            # A wide glyph in the Latin range still occupies one half-width
            # slot; keep the table aligned and show its left half.
            rows = [(row >> 8) & 0xFF for row in rows]
        if cp != 0x20 and not any(rows):
            blank.append(cp)
        latin += pack(rows, ASCII_WIDTH)

    cjk = bytearray()
    kept = []
    missing = []
    for cp in cjk_cps:
        if latin_index(cp) >= 0:
            continue
        glyph = get(cp)
        if glyph is None:
            missing.append(cp)
            continue
        width, rows = glyph
        if width != CELL:
            missing.append(cp)
            continue
        if cp != 0x3000 and not any(rows):
            missing.append(cp)
            continue
        cjk += pack(rows, CELL)
        kept.append(cp)

    if blank:
        print("warning: %d Latin glyphs are blank" % len(blank))
    if missing:
        print("warning: %d codepoints have no 16 px glyph and were dropped"
              % len(missing))

    header_end = 16
    cjk_off = header_end + len(latin)
    index_off = cjk_off + len(cjk)
    head = MAGIC + struct.pack("<HHHHI", VERSION, latin_count(), len(kept), 0, cjk_off)
    index = b"".join(struct.pack("<HH", cp, i) for i, cp in enumerate(kept))
    blob = head + bytes(latin) + bytes(cjk) + index

    print("glyphs: latin=%d cjk=%d  latin_off=%d cjk_off=%d index_off=%d"
          % (latin_count(), len(kept), header_end, cjk_off, index_off))
    print("size: %d bytes (%.1f KiB)" % (len(blob), len(blob) / 1024.0))

    if args.out:
        with open(args.out, "wb") as fp:
            fp.write(blob)
        print("wrote %s" % args.out)

    for ch in args.check:
        glyph = get(ord(ch))
        if glyph is None:
            print("\n%r missing" % ch)
            continue
        print("\n%r %dx16\n%s" % (ch, glyph[0], art(glyph[0], glyph[1])))


if __name__ == "__main__":
    main()
