#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Does every file say its licence, and is each licence's text here?

REUSE's two questions (reuse.software), for what a script can judge without
its tool: every C, assembly, Python and shell file carries an SPDX header,
everything else is covered by REUSE.toml, and LICENSES/ holds exactly the
texts that are named. Code adapted from Wine said LGPL in a comment and GPL
alone in its header, which is what nobody reading headers would have found:
a file that says it was adapted from Wine has to name the LGPL.
"""
import os
import re
import subprocess
import sys

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..")
# REUSE-IgnoreStart
TAG = re.compile(r"^\W*SPDX-License-Identifier: ([^*\n>]+?)\s*(?:\*/|-->)?$", re.M)
# Every mention in a file, as reuse reads them: a generator that writes a header
# has the tag in a string, and the string's end was taken for the licence
# (2026-12-29). Such a line goes between the two marks.
ANY = re.compile(r"SPDX-License-Identifier: (.*)$", re.M)
# REUSE-IgnoreEnd
EXPRESSION = re.compile(r"[A-Za-z0-9.+() -]+?\s*(?:\*/|-->)?\s*")
IGNORED = re.compile("REUSE-Ignore" "Start.*?REUSE-Ignore" "End", re.S)
NEED = (".c", ".h", ".S", ".s", ".py", ".sh", ".yml", ".cmake")


def main():
    os.chdir(ROOT)
    files = subprocess.run(["git", "ls-files", "-z"], capture_output=True,
                           check=True).stdout.decode().split("\0")
    bad, named, count = [], set(), 0
    for path in files:
        if not path or not os.path.isfile(path) or path.startswith("LICENSES/"):
            continue
        count += 1
        with open(path, encoding="utf-8", errors="replace") as f:
            text = f.read().replace("\r", "")
        head = text[:4096]
        for x in ANY.findall(IGNORED.sub("", text)):
            if not EXPRESSION.fullmatch(x):
                bad.append("%s: not a licence expression: %s" % (path, x[:60]))
        m = TAG.search(head)
        if m:
            named.update(re.findall(r"[A-Za-z0-9.+-]+", re.sub(r"\b(AND|OR|WITH)\b", "", m[1])))
        elif path.endswith(NEED):
            bad.append("%s: no SPDX-License-Identifier" % path)
        if path.endswith((".c", ".h")) and re.search(r"adapted\s+(\*\s+)?from\s+(\*\s+)?Wine", head) \
                and not (m and "LGPL" in m[1]):
            bad.append("%s: adapted from Wine, and its header does not say LGPL" % path)
    with open("REUSE.toml", encoding="utf-8") as f:
        named.update(re.findall(r'SPDX-License-Identifier = "([^"]+)"', f.read()))
    texts = {os.path.splitext(n)[0] for n in os.listdir("LICENSES")}
    bad += ["LICENSES/%s.txt is missing" % n for n in sorted(named - texts)]
    bad += ["LICENSES/%s.txt: no file names it" % n for n in sorted(texts - named)]
    for b in bad:
        print("  " + b)
    print("licences=%s files=%d named=%d" % ("FAILED" if bad else "ok", count, len(named)))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
