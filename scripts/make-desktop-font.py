#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The desktop's font: Spleen, the console's own, as a TrueType file.

    make-desktop-font.py <out.ttf>

Pango draws outlines and no longer reads a BDF, so a compositor with only the
console's font on its disk would draw titles and menus with no letters. Here each
glyph's pixels become rectangles of an outline: at sixteen pixels, or a multiple,
it is Spleen to the pixel, and at any other size it is smoothed.

The same input gives the same bytes: no date is written in it.
"""

import importlib.util
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
PIXEL = 128                     # font units: sixteen pixels are an em of 2048
WIDTH, ASCENT, DESCENT = 8, 12, 4


def spleen():
    """Each code point's sixteen rows, the least significant bit leftmost."""
    spec = importlib.util.spec_from_file_location("make_font", os.path.join(HERE, "dev", "make-font.py"))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod.glyphs(mod.BDF)


def rectangles(rows):
    """The set pixels as (left, top, right, bottom), a run going down as far as it can."""
    done, going = [], {}
    for y, row in enumerate(list(rows) + [0]):
        runs, x = set(), 0
        while x < WIDTH:
            start = x
            while x < WIDTH and row >> x & 1:
                x += 1
            if x > start:
                runs.add((start, x))
            x += 1
        for run in sorted(set(going) - runs):
            done.append((run[0], going.pop(run), run[1], y))
        for run in runs:
            going.setdefault(run, y)
    return done


def outline(rects):
    """A glyf entry and its left edge; no rectangle at all is an empty entry."""
    if not rects:
        return b"", 0
    points = []
    for left, top, right, bottom in rects:      # clockwise, which is filled
        x0, x1 = left * PIXEL, right * PIXEL
        y0, y1 = (ASCENT - bottom) * PIXEL, (ASCENT - top) * PIXEL
        points += [(x0, y0), (x0, y1), (x1, y1), (x1, y0)]
    xs, ys = [p[0] for p in points], [p[1] for p in points]
    out = struct.pack(">hhhhh", len(rects), min(xs), min(ys), max(xs), max(ys))
    out += b"".join(struct.pack(">H", 4 * i + 3) for i in range(len(rects))) + struct.pack(">H", 0)
    out += b"\x01" * len(points)                # on the curve, both steps in 16 bits
    for axis in (xs, ys):
        out += b"".join(struct.pack(">h", b - a) for a, b in zip([0] + axis, axis))
    return out + bytes(-len(out) % 4), min(xs)


def cmap(points):
    """Format 4. Glyphs are in the order of their code points, from glyph 1."""
    segments = []
    for glyph, cp in enumerate(points, 1):
        if segments and segments[-1][1] == cp - 1:
            segments[-1][1] = cp
        else:
            segments.append([cp, cp, (glyph - cp) & 0xFFFF])
    segments.append([0xFFFF, 0xFFFF, 1])
    n = len(segments)
    power = 1 << (n.bit_length() - 1)
    body = struct.pack(">HHHH", 2 * n, 2 * power, power.bit_length() - 1, 2 * (n - power))
    body += b"".join(struct.pack(">H", s[1]) for s in segments) + b"\0\0"
    body += b"".join(struct.pack(">H", s[0]) for s in segments)
    body += b"".join(struct.pack(">H", s[2]) for s in segments) + bytes(2 * n)
    table = struct.pack(">HHH", 4, len(body) + 6, 0) + body
    return struct.pack(">HHHHIHHI", 0, 2, 0, 3, 20, 3, 1, 20) + table


def names():
    # REUSE-IgnoreStart
    words = {0: "Copyright (c) 2018-2026, Frederic Cambus", 1: "Spleen", 2: "Regular",
             3: "Spleen 2.3.0, outlined for Giano OS", 4: "Spleen", 5: "Version 2.3", 6: "Spleen",
             13: "BSD-2-Clause"}
    # REUSE-IgnoreEnd
    records, text = b"", b""
    for n in sorted(words):
        word = words[n].encode("utf-16-be")
        records += struct.pack(">HHHHHH", 3, 1, 0x409, n, len(word), len(text))
        text += word
    return struct.pack(">HHH", 0, len(words), 6 + len(records)) + records + text


def checksum(data):
    data += bytes(-len(data) % 4)
    return sum(struct.unpack(">%dI" % (len(data) // 4), data)) & 0xFFFFFFFF


def font(glyphs):
    points = sorted(glyphs)
    if points[-1] >= 0xFFFF:
        raise SystemExit("make-desktop-font: a code point needs more than 16 bits")
    # Glyph 0 is what a letter that is not there looks like: a hollow box.
    shapes = [[(1, 2, 7, 3), (1, 11, 7, 12), (1, 3, 2, 11), (6, 3, 7, 11)]]
    shapes += [rectangles(glyphs[cp]) for cp in points]
    glyf, loca, hmtx = b"", [0], b""
    for shape in shapes:
        entry, left = outline(shape)
        glyf += entry
        loca.append(len(glyf))
        hmtx += struct.pack(">Hh", WIDTH * PIXEL, left)
    count, most = len(shapes), max(len(s) for s in shapes)
    width, up, down = WIDTH * PIXEL, ASCENT * PIXEL, DESCENT * PIXEL
    em = up + down
    tables = {
        b"OS/2": struct.pack(">HhHHHhhhhhhhhhhh10sIIII4sHHHhhhHHIIhhHHH",
                             4, width, 400, 5, 0, em // 2, em // 2, 0, em // 8, em // 2, em // 2, 0, em // 3,
                             PIXEL, 4 * PIXEL, 0, bytes([2, 0, 5, 9, 0, 0, 0, 0, 0, 0]), 3, 0, 0, 0, b"misc",
                             0x40, points[0], points[-1], up, -down, 0, up, down, 1, 0,
                             7 * PIXEL, 10 * PIXEL, 0, 32, 0),
        b"cmap": cmap(points),
        b"glyf": glyf,
        b"head": struct.pack(">IIIIHHQQhhhhHHhhh", 0x10000, 0x24CCC, 0, 0x5F0F3CF5, 3, em, 0, 0,
                             0, -down, width, up, 0, 8, 2, 1, 0),
        b"hhea": struct.pack(">IhhhHhhhhhhhhhhhH", 0x10000, up, -down, 0, width, 0, 0, width,
                             1, 0, 0, 0, 0, 0, 0, 0, count),
        b"hmtx": hmtx,
        b"loca": b"".join(struct.pack(">I", at) for at in loca),
        b"maxp": struct.pack(">IHHHHHHHHHHHHHH", 0x10000, count, 4 * most, most, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0),
        b"name": names(),
        b"post": struct.pack(">IIhhIIIII", 0x30000, 0, -2 * PIXEL, PIXEL, 1, 0, 0, 0, 0),
    }
    n = len(tables)
    power = 1 << (n.bit_length() - 1)
    head = struct.pack(">IHHHH", 0x10000, n, 16 * power, power.bit_length() - 1, 16 * (n - power))
    body, at = b"", 12 + 16 * n
    for tag in sorted(tables):
        data = tables[tag]
        head += struct.pack(">4sIII", tag, checksum(data), at + len(body), len(data))
        if tag == b"head":
            adjust = at + len(body) + 8
        body += data + bytes(-len(data) % 4)
    whole = bytearray(head + body)
    struct.pack_into(">I", whole, adjust, (0xB1B0AFBA - checksum(bytes(whole))) & 0xFFFFFFFF)
    return bytes(whole)


def main(argv):
    if len(argv) != 2:
        print(__doc__.strip().splitlines()[2].strip())
        return 2
    with open(argv[1], "wb") as f:
        f.write(font(spleen()))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
