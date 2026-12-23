#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Every global table a program can fill says how it is shared out.

    check-pool-quota.py [--list]

A fixed table in a personality - a slot array of objects programs create:
APCs, NT objects, registry keys, epoll entries, futex waiters - is one
machine-wide pool. Without a share per process, one program takes all of it
and every other one is refused; the v8 review found the registry's pool, the
APC table and the thread slots in that state, the family M-110 and M-127
had been before them (M-134). The reviewer asked for the rule to be a gate
rather than a sentence: a table declares its quota where it is defined.

A table is a non-const file-scope array under kernel/ whose elements are
structures or pointers: static or not, `..._t` or `struct x`, the
architecture's too (M-307: all of those used to be outside the pattern).
Buffers and lookup tables of plain integers are not pools and are not asked.
Its declaration, or the comment block right above it, says one of

    quota: NAME ...       the share, NAME a limit the kernel compares against.
                          The word alone used to pass; now a NAME no comparison
                          under kernel/ mentions fails, so a limit defined and
                          consulted by nobody is not one.
    quota: none - <why>   sharing it out is not the answer
    quota: open - <row>   one program can take it all, and a tracker row says so

Open tables are counted, and the count may only go down. What this cannot see
is whether the comparison is the right one; that is a test's to show.

`--self-test` checks the patterns on lines of its own.
"""

import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
TOP = os.path.join(ROOT, "kernel")
TABLE = re.compile(r"^(?:static\s+)?(?!const\b|extern\b|typedef\b|return\b|static\b)(?:volatile\s+)?"
                   r"((?:struct\s+)?[A-Za-z_]\w*)\s*(\*+\s*|\s)(?:const\s+)?[A-Za-z_]\w*\s*\[")
PLAIN = {"uint8_t", "uint16_t", "uint32_t", "uint64_t", "int8_t", "int16_t", "int32_t", "int64_t", "size_t",
         "uintptr_t", "char", "int", "unsigned", "long", "short"}
# A name compared, or a resource limit read: RLIMIT_X is the field rlim_cur[LINUX_RLIMIT_X].
COMPARED = re.compile(r"(?:[<>]=?)\s*\(?\s*([A-Z][A-Z0-9_]{3,})\b|\b([A-Z][A-Z0-9_]{3,})\s*(?:[<>]=?)"
                      r"|rlim_cur\[LINUX_(RLIMIT_[A-Z]+)\]")

# Open pools. The baseline may only go down.
BASELINE = 0


def is_table(line):
    """Is this line the declaration of a table somebody could fill?"""
    m = TABLE.match(line)
    if not m or "(" in line.split("[")[0] or re.search(r"\bconst\b", line.split("[")[0]):
        return False
    return m.group(1) not in PLAIN or "*" in m.group(2)


def verdict(text, compared):
    """"ok", "open" or what is wrong with a declaration's `quota:`."""
    m = re.search(r"\bquota:\s*(.*)", text, re.S)
    if not m:
        return "no quota declared"
    said = " ".join(re.sub(r"^\s*\*(?!/)", "", x) for x in m.group(1).split("*/")[0].split("\n"))
    if re.match(r"none\b", said):
        return "ok" if re.match(r"none\s+-\s+\w", said) else "quota: none without a reason"
    if re.match(r"open\b", said):
        return "open" if re.match(r"open\s+-\s+[A-Z]+-\d+", said) else "quota: open without its tracker row"
    names = re.findall(r"\b[A-Z][A-Z0-9]*_[A-Z0-9_]+\b", said)
    if not names:
        return "quota: names no limit"
    return "ok" if any(n in compared for n in names) else "no comparison under kernel/ uses " + " or ".join(names)


def self_test():
    tables = ["static foo_t g_x[N];", "foo_t g_x[N];", "static struct foo g_x[4];", "static void *g_p[N];",
              "static volatile foo_t g_x[N];", "static foo_t *g_x[N];"]
    others = ["static uint8_t g_x[N];", "static const foo_t g_x[N] = {", "extern foo_t g_x[N];", "    foo_t x[N];",
              "static int f(foo_t a[N]) {", "static const char *const g_x[] = {"]
    bad = [t for t in tables if not is_table(t)] + [t for t in others if is_table(t)]
    want = [("/* quota: none - a ring */", "ok"), ("/* quota: none */", 0), ("/* quota: a lot */", 0), ("", 0),
            ("/* quota: FOO_EACH a process */", "ok"), ("/* quota: BAR_EACH a process */", 0),
            ("/* quota: open - M-307: x */", "open"), ("/* quota: open */", 0)]
    for text, w in want:
        v = verdict(text, {"FOO_EACH"})
        if v != w and not (w == 0 and v not in ("ok", "open")):
            bad.append(text + " -> " + v)
    for b in bad:
        print("  self-test: " + b)
    return not bad


def tables():
    found = []
    compared = set()
    for d, _, files in os.walk(TOP):
        for name in files:
            if name.endswith(".c"):
                with open(os.path.join(d, name), encoding="utf-8") as f:
                    for line in f:
                        if not line.lstrip().startswith(("#", "*", "/*")):
                            for m in COMPARED.finditer(line):
                                compared.add(m.group(1) or m.group(2) or m.group(3))
    for d, _, files in os.walk(TOP):
        for name in sorted(files):
            if not name.endswith(".c"):
                continue
            path = os.path.join(d, name)
            with open(path, encoding="utf-8") as f:
                lines = f.read().split("\n")
            for i, line in enumerate(lines):
                if not is_table(line):
                    continue
                # The declaration's own line, or the comment block right above it:
                # a neighbour's annotation four lines up is not this table's.
                near = [line]
                j = i - 1
                while j >= 0 and (lines[j].lstrip().startswith(("/*", "*")) or lines[j].rstrip().endswith("*/")):
                    near.append(lines[j])
                    j -= 1
                found.append((os.path.relpath(path, ROOT), i + 1, line.strip(),
                              verdict("\n".join([line] + near[:0:-1]), compared)))
    return found


def main():
    if not self_test():
        print("pool-quota=FAIL the check's own test")
        return 1
    if "--self-test" in sys.argv:
        print("pool-quota=ok self-test")
        return 0
    rows = tables()
    wrong = [r for r in rows if r[3] not in ("ok", "open")]
    opened = [r for r in rows if r[3] == "open"]
    if "--list" in sys.argv:
        for path, n, line, v in rows:
            print("%-5s %s:%d  %s" % (v if v in ("ok", "open") else "WRONG", path, n, line))
    for path, n, line, v in wrong:
        print("  %s: %s:%d  %s" % (v, path, n, line))
    # The advice first and the verdict last: static-checks.sh judges a check
    # by its last line, and with the advice after it a FAIL read as "printed
    # no verdict" - which is how a new table reached CI unreported locally.
    if wrong:
        print("      A table names its per-process share beside it - `quota:` - or says why it has none.")
    if len(opened) < BASELINE:
        print("      Fewer open than the baseline: lower BASELINE in this script to %d, in this change." % len(opened))
    if wrong or len(opened) != BASELINE:
        print("pool-quota=FAIL wrong=%d open=%d baseline=%d" % (len(wrong), len(opened), BASELINE))
        return 1
    print("pool-quota=ok tables=%d open=%d" % (len(rows), len(opened)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
