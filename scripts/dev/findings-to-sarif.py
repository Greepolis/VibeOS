#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Write `file:line:col: warning: message [rule]` lines as one SARIF run.

    scripts/dev/findings-to-sarif.py <tool> <findings.txt> <out.sarif>

Neither clang-tidy nor the Cppcheck that Ubuntu 24.04 ships writes SARIF, and
code scanning reads nothing else. The input is what cppcheck.sh and
clang-tidy.sh printed, after the known files were applied - so what reaches
code scanning is what the script's verdict counted, not the raw output.
"""
import json
import re
import sys

LINE = re.compile(r"^(.+?):(\d+):(\d+): warning: (.*?) \[([^\]]+)\]$")


def main():
    tool, src, dst = sys.argv[1:4]
    results, rules = [], {}
    with open(src, encoding="utf-8", errors="replace") as f:
        for raw in f:
            m = LINE.match(raw.rstrip("\n"))
            if not m:
                continue
            path, line, col, msg, rule = m.groups()
            rules[rule] = {"id": rule}
            results.append({
                "ruleId": rule,
                "level": "warning",
                "message": {"text": msg},
                "locations": [{"physicalLocation": {
                    "artifactLocation": {"uri": path},
                    "region": {"startLine": int(line),
                               "startColumn": max(1, int(col))}}}],
            })
    doc = {
        "version": "2.1.0",
        "$schema": "https://json.schemastore.org/sarif-2.1.0.json",
        "runs": [{"tool": {"driver": {"name": tool,
                                      "rules": list(rules.values())}},
                  "results": results}],
    }
    with open(dst, "w", encoding="utf-8", newline="\n") as f:
        json.dump(doc, f, indent=1)
    print("findings-to-sarif: %d results from %s" % (len(results), tool))
    return 0


if __name__ == "__main__":
    sys.exit(main())
