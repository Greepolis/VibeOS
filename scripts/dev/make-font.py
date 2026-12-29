#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Write kernel/io/font_data.h: the console's font, from Spleen's own file.

    python3 scripts/dev/make-font.py           # write it
    python3 scripts/dev/make-font.py --check   # is it what the file gives?

third_party/spleen/spleen-8x16.bdf is Spleen 2.3.0 as its author published it.
Each glyph is sixteen rows of eight pixels, the least significant bit leftmost
(a BDF has the most significant there), in the order of their code points.
"""

import os
import sys

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..")
BDF = os.path.join(ROOT, "third_party", "spleen", "spleen-8x16.bdf")
OUT = os.path.join(ROOT, "kernel", "io", "font_data.h")


def glyphs(path):
    out, cp, rows = {}, None, None
    with open(path, encoding="utf-8") as f:
        for line in f:
            word = line.split()
            if not word:
                continue
            if word[0] == "ENCODING":
                cp = int(word[1])
            elif word[0] == "BBX" and word[1:] != ["8", "16", "0", "-4"]:
                sys.exit("make-font: U+%04X is not a whole cell" % cp)
            elif word[0] == "BITMAP":
                rows = []
            elif word[0] == "ENDCHAR":
                if len(rows) != 16:
                    sys.exit("make-font: U+%04X has %d rows" % (cp, len(rows)))
                out[cp] = rows
                rows = None
            elif rows is not None:
                rows.append(int(format(int(word[0], 16), "08b")[::-1], 2))
    return out


def text(font):
    points = sorted(font)
    if points[:95] != list(range(0x20, 0x7F)) or points[-1] > 0xFFFF:
        sys.exit("make-font: ASCII is not first, or a code point needs more than 16 bits")
    # REUSE-IgnoreStart
    lines = ["/* SPDX-FileCopyrightText: 2018-2026 Frederic Cambus */",
             "/* SPDX-License-Identifier: BSD-2-Clause */",
             # REUSE-IgnoreEnd
             "/* Spleen 8x16. Written by scripts/dev/make-font.py; do not edit it. */",
             "#define FONT_GLYPHS %du" % len(points), "",
             "static const uint16_t g_font_point[FONT_GLYPHS] = {"]
    for i in range(0, len(points), 12):
        lines.append("    " + " ".join("0x%04X," % c for c in points[i:i + 12]))
    lines += ["};", "", "static const uint8_t g_font_rows[FONT_GLYPHS][16] = {"]
    for c in points:
        lines.append("    { " + ", ".join("0x%02X" % r for r in font[c]) + " }, /* %04X */" % c)
    return "\n".join(lines + ["};", ""])


def main():
    want = text(glyphs(BDF))
    if sys.argv[1:] == ["--check"]:
        with open(OUT, encoding="ascii") as f:
            same = f.read() == want
        print("font=%s" % ("ok" if same else "FAILED kernel/io/font_data.h is not what the BDF gives"))
        return 0 if same else 1
    with open(OUT, "w", encoding="ascii", newline="\n") as f:
        f.write(want)
    return 0


if __name__ == "__main__":
    sys.exit(main())
