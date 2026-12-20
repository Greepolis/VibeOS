#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Does everybody read a description's path through the copy?

A rename rewrites the path of every description under it, holding the file
layer's lock. Read in place by anybody else it can be half the old name and
half the new - a path to a directory nobody opened (issue #181). Eighteen
places did. So outside kernel/fs/file.c the only uses left are writing it while
the description is being made and asking whether its first character is there,
which no rename changes; everything else is vibeos_file_path_copy().

Usage: check-file-path-copy.py
"""

import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
USE = re.compile(r"\b(?:f|file|df|mf|o|ctx\.file|ctx->file)->path\b(?!\[0\])(?!\[\w+\] = )")
OWN = os.path.join("kernel", "fs", "file.c")


def main():
    bad, files = [], 0
    for base, _, names in os.walk(os.path.join(ROOT, "kernel")):
        for name in sorted(names):
            path = os.path.join(base, name)
            rel = os.path.relpath(path, ROOT)
            if not name.endswith((".c", ".h")) or rel == OWN:
                continue
            with open(path, encoding="utf-8") as f:
                text = f.read()
            # Comments name it; blanked out, with their lines kept.
            text = re.sub(r"/\*.*?\*/", lambda m: re.sub(r"[^\n]", " ", m.group(0)), text, flags=re.S)
            if "vibeos_file_t" not in text:
                continue
            files += 1
            for n, line in enumerate(text.split("\n"), 1):
                if USE.search(line):
                    bad.append("%s:%d: %s" % (rel, n, line.strip()))
    for b in bad:
        print("  " + b)
    if bad or files == 0:
        print("file-path-copy=FAIL files=%d read_in_place=%d" % (files, len(bad)))
        return 1
    print("file-path-copy=ok files=%d" % files)
    return 0


if __name__ == "__main__":
    sys.exit(main())
