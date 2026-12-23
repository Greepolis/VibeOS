#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Is every C file of the kernel image compiled with its locals zeroed? (M-181)

What a program is handed is initialised by -ftrivial-auto-var-init=zero and not
by each handler, so a target added to the image without the flag would leak
stack bytes with nothing in its source to show it. Reads the build's own
commands.

Usage: check-auto-init.py <build-dir>
"""
import os
import re
import sys

TARGETS = re.compile(r"CMakeFiles/(vibeos_kernel|vibeos_kernel_core_image)\.dir/(\S+\.c)\.(?:o|obj)\b")
FLAG = "-ftrivial-auto-var-init=zero"


def main():
    if len(sys.argv) != 2:
        print(__doc__)
        return 2
    path = os.path.join(sys.argv[1], "build.ninja")
    if not os.path.exists(path):
        print("auto-init=skipped (%s absent)" % path)
        return 0
    seen, bad, name = 0, [], None
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            if line.startswith("build "):
                m = TARGETS.search(line.split(":")[0])
                name = m.group(1) + "/" + m.group(2) if m else None
            elif name and line.strip().startswith("FLAGS ="):
                seen += 1
                if FLAG not in line:
                    bad.append(name)
                name = None
    for b in bad[:10]:
        print("  %s is compiled without %s" % (b, FLAG))
    if bad or seen < 100:
        print("auto-init=FAIL files=%d without=%d" % (seen, len(bad)))
        return 1
    print("auto-init=ok files=%d" % seen)
    return 0


if __name__ == "__main__":
    sys.exit(main())
