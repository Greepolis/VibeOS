#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""A defect fixed in one personality says how the other one stands (M-172).

H-045 took the console from a program after logout through Linux's calls and
left it to one that asked through NT's (M-164): the same defect, found twice.
So a row of the review tracker, from FIRST on, that is fixed and names a file
of one personality (abi/linux/ or abi/nt/) also has the word `Twin:` and what
was looked at on the other side - a fix there too, or why none is needed.

    check-personality-twin.py [tracker]
"""
import pathlib
import re
import sys

FIRST = 342   # the rows before it were closed without being asked

TRACKER = pathlib.Path(__file__).resolve().parents[2] / "docs/implementation_progress/review_findings_tracker.md"


def missing(text):
    bad, asked = [], 0
    for line in text.splitlines():
        row = re.match(r"\| [A-Z]-(\d+) \|", line)
        if not row or int(row.group(1)) < FIRST or "**fixed**" not in line:
            continue
        if "abi/linux/" not in line and "abi/nt/" not in line:
            continue
        asked += 1
        if not re.search(r"Twin: \w", line):
            bad.append(line.split("|")[1].strip())
    return bad, asked


def self_test():
    row = "| M-%d | L | x in `kernel/abi/linux/fs.c` | %s |"
    cases = [(row % (FIRST, "**fixed**: done"), 1),
             (row % (FIRST, "**fixed**: done. Twin: nt/file.c asks already"), 0),
             (row % (FIRST, "open"), 0),
             (row % (FIRST - 1, "**fixed**: done"), 0),
             ("| M-%d | L | x in `kernel/fs/fat.c` | **fixed** |" % FIRST, 0)]
    return all(len(missing(text)[0]) == want for text, want in cases)


if not self_test():
    print("personality-twin=self-test-failed")
    sys.exit(1)
BAD, ASKED = missing(pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else TRACKER).read_text(encoding="utf-8"))
for name in BAD:
    print(f"{name}: fixed in one personality; say `Twin: ...` for the other")
print(f"personality-twin={'FAILED' if BAD else 'ok'} asked={ASKED}")
sys.exit(1 if BAD else 0)
