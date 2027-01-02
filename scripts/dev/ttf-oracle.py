#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""gdi32's TrueType against FreeType's, on the fonts this machine has.

    python3 scripts/dev/ttf-oracle.py [font.ttf ...]

Both read the same file and draw the same characters without hinting. What must agree:
which glyph a character is, how far it goes, and how much of each pixel it covers. Neither
the fonts nor the other reader are this project's, which is the point: a font made here would
only say that our reader agrees with our writer.

The last line is ttf=ok, ttf=absent where there is no FreeType or no font, or ttf=FAILED.
"""

import ctypes
import glob
import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SIZES = (9, 13, 16, 37)
FEW = 32            # by how many of 255 a pixel may differ: FreeType first puts every point on a 64th of a pixel
MEAN = 10.0         # and by how much on average: a 64th is 4, an edge has two sides, and a dot is all edge
LOAD = 2 | 4 | 8    # FT_LOAD_NO_HINTING | FT_LOAD_RENDER | FT_LOAD_NO_BITMAP
CHARS = [*range(0x20, 0x17F), *range(0x391, 0x3CA), *range(0x410, 0x450), 0x20AC, 0x2026, 0x2122, 0xFB01, 0xFFFF, 0x1D400]

SHIM = """
#include <stdlib.h>
#include "vibeos_ttf.h"
void *ga_alloc(size_t n) { return calloc(1, n); }
void ga_free(void *p) { free(p); }
ttf_t *t_open(const uint8_t *b, uint32_t n) { ttf_t *f = calloc(1, sizeof(*f)); return ttf_open(f, b, n) ? f : 0; }
uint32_t t_em(const ttf_t *f) { return f->em; }
"""


class Ours:
    def __init__(self, lib, data):
        self.lib, self.data = lib, data
        self.f = lib.t_open(data, len(data))

    def draw(self, glyph, size):
        m = self.lib.ttf_draw(self.f, glyph, size, size, 0)
        if not m:
            return None
        left, top, w, h = (ctypes.c_int32 * 4).from_address(m)
        px = ctypes.string_at(m + 16, w * h)
        self.lib.ga_free(m)
        return left, top, w, h, px


def theirs(ft, face, glyph, size):
    """The glyph slot's fields where the x86-64 ABI has them; freetype/freetype.h is not installed."""
    if ft.FT_Set_Pixel_Sizes(face, size, size) or ft.FT_Load_Glyph(face, glyph, LOAD):
        return None
    slot = ctypes.c_void_p.from_address(face.value + 152).value
    h, w = (ctypes.c_uint32 * 2).from_address(slot + 152)
    pitch = ctypes.c_int32.from_address(slot + 160).value
    buf = ctypes.c_void_p.from_address(slot + 168).value
    left, top = (ctypes.c_int32 * 2).from_address(slot + 192)
    px = b"".join(ctypes.string_at(buf + y * pitch, w) for y in range(h)) if w and h else b""
    return left, top, w, h, px


def apart(a, b):
    """The largest and the summed difference, over every pixel either of them has."""
    l, t = min(a[0], b[0]), max(a[1], b[1])
    r, d = max(a[0] + a[2], b[0] + b[2]), min(a[1] - a[3], b[1] - b[3])
    worst = total = 0
    for y in range(t, d, -1):
        for x in range(l, r):
            v = [p[4][(p[1] - y) * p[2] + x - p[0]] if 0 <= p[1] - y < p[3] and 0 <= x - p[0] < p[2] else 0 for p in (a, b)]
            e = abs(v[0] - v[1])
            worst, total = max(worst, e), total + e
    return worst, total / max(1, (r - l) * (t - d))


def one(lib, ft, library, path, most):
    with open(path, "rb") as f:
        data = f.read()
    mine, face, bad, drawn = Ours(lib, data), ctypes.c_void_p(), [], 0
    if not mine.f or ft.FT_New_Face(library, path.encode(), 0, ctypes.byref(face)):
        return 0, ["it was not opened"]
    for c in CHARS:
        g = lib.ttf_glyph(mine.f, c)
        if g != ft.FT_Get_Char_Index(face, c):
            bad.append(f"U+{c:04X} is glyph {g}, and {ft.FT_Get_Char_Index(face, c)} to FreeType")
            continue
        for size in SIZES:
            a, b = mine.draw(g, size), theirs(ft, face, g, size)
            if not a or not b:
                bad.append(f"U+{c:04X} at {size}: drawn by {'neither' if not a and not b else 'one'}")
                continue
            worst, mean = apart(a, b)
            drawn += 1
            most[:] = max(most[0], worst), max(most[1], mean)
            if worst > FEW or mean > MEAN:
                bad.append(f"U+{c:04X} at {size}: {worst} of 255 apart, {mean:.2f} on average; {a[:4]} and {b[:4]}")
        ft.FT_Load_Glyph(face, g, 1)     # FT_LOAD_NO_SCALE: in units of the em
        slot = ctypes.c_void_p.from_address(face.value + 152).value
        if ctypes.c_long.from_address(slot + 48 + 32).value != lib.ttf_advance(mine.f, g):
            bad.append(f"U+{c:04X} goes {lib.ttf_advance(mine.f, g)} units")
    ft.FT_Done_Face(face)
    return drawn, bad


def main():
    fonts = sys.argv[1:] or sorted(glob.glob("/usr/share/fonts/truetype/*/*.ttf"))[:24]
    cc = shutil.which("cc") or shutil.which("gcc") or shutil.which("clang")
    try:
        ft = ctypes.CDLL("libfreetype.so.6")
    except OSError:
        ft = None
    if not ft or not fonts or not cc:
        print("ttf=absent")
        return 0
    with tempfile.TemporaryDirectory() as d:
        so = os.path.join(d, "ttf.so")
        subprocess.run([cc, "-shared", "-fPIC", "-O2", "-I" + os.path.join(ROOT, "user/win/include"), "-o", so,
                        os.path.join(ROOT, "user/win/gdi32/ttf.c"), "-x", "c", "-"], input=SHIM.encode(), check=True)
        lib = ctypes.CDLL(so)
    lib.t_open.restype = lib.ttf_draw.restype = ctypes.c_void_p
    lib.t_open.argtypes = [ctypes.c_char_p, ctypes.c_uint32]
    lib.ttf_draw.argtypes = [ctypes.c_void_p, ctypes.c_uint32, ctypes.c_int32, ctypes.c_int32, ctypes.c_int]
    lib.ttf_glyph.argtypes = lib.ttf_advance.argtypes = [ctypes.c_void_p, ctypes.c_uint32]
    lib.ga_free.argtypes = [ctypes.c_void_p]
    ft.FT_Load_Glyph.argtypes = [ctypes.c_void_p, ctypes.c_uint, ctypes.c_int32]
    ft.FT_Get_Char_Index.argtypes = [ctypes.c_void_p, ctypes.c_ulong]
    library, drawn, wrong, most = ctypes.c_void_p(), 0, 0, [0, 0.0]
    ft.FT_Init_FreeType(ctypes.byref(library))
    for path in fonts:
        n, bad = one(lib, ft, library, path, most)
        drawn, wrong = drawn + n, wrong + len(bad)
        for line in bad[:3]:
            print(f"{os.path.basename(path)}: {line}")
        print(f"{os.path.basename(path)}: {n} pictures, {len(bad)} wrong")
    print(f"ttf={'FAILED' if wrong or not drawn else 'ok'} pictures={drawn} fonts={len(fonts)} worst={most[0]} mean={most[1]:.2f}")
    return 1 if wrong or not drawn else 0


if __name__ == "__main__":
    sys.exit(main())
