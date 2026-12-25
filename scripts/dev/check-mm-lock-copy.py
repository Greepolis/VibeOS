#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""What runs while a process's address-space lock is held (M-211, M-222).

A copy to or from user memory can fault, and the fault takes the lock the
caller holds: for a page not there yet that is a panic (hw_stack_grow says so).
A pipe copies user memory under its own lock, so the order is pipe, then
address space, and nothing that holds the address space may enter a pipe.

Both were rules in a comment. This follows every call made between ks_mm_lock
(or ks_mm_lock_other) and ks_mm_unlock, through the kernel's functions by name,
to a user copy or a pipe. A call through a pointer is not followed, and an
unlock is taken as the end of the region only at the end of the function's
text, so a region is read as longer than it is, never shorter.
"""
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SINK = re.compile(r"^(vibeos_uaccess_\w+|ks_copy_\w*user\w*|ks_user_cmpxchg32|nt_copy_in|nt_copy_out|"
                  r"hw_copy_\w*user\w*|vibeos_pipe_(?:read|write|peek|splice)\w*)$")
CALL = re.compile(r"\b([A-Za-z_]\w*)\s*\(")
FUNC = re.compile(r"^(?!typedef|struct|enum|union|#)[A-Za-z_][\w \*]*?\b([A-Za-z_]\w*)\s*\(")
LOCK = re.compile(r"\b(ks_mm_lock|ks_mm_lock_other|ks_mm_lock_exiting|nt_mm_lock)\s*\(")

# "function -> callee": why the path does not touch user memory there.
ALLOWED = {
    "map_data_view -> nt_copy_out": "after the unlock; the lock is taken once more to undo the view",
}
# Taking the lock is not holding it: what the wait does, it does before.
LOCKS = ("ks_mm_lock", "ks_mm_lock_other", "ks_mm_lock_exiting", "nt_mm_lock")


def strip(text):
    text = re.sub(r"/\*.*?\*/", lambda m: re.sub(r"[^\n]", " ", m.group(0)), text, flags=re.S)
    text = re.sub(r"//[^\n]*", "", text)
    return re.sub(r'"(?:\\.|[^"\\\n])*"', '""', text)


def functions(text):
    name, body, start = None, [], 0
    for no, line in enumerate(text.split("\n"), 1):
        if name is None:
            m = FUNC.match(line)
            if m and not line.rstrip().endswith(";"):
                name, body, start = m.group(1), [line], no
        else:
            body.append(line)
            if line.startswith("}"):
                yield name, "\n".join(body), start
                name = None
            elif line.rstrip().endswith(";") and not any("{" in b for b in body):
                name = None   # a prototype over several lines


def main():
    calls, held = {}, []
    for base, _, files in os.walk(os.path.join(ROOT, "kernel")):
        for f in sorted(files):
            if not f.endswith(".c"):
                continue
            path = os.path.join(base, f)
            with open(path, encoding="utf-8") as fh:
                text = strip(fh.read())
            for name, body, start in functions(text):
                inner = body.split("{", 1)[-1]
                calls.setdefault(name, set()).update(CALL.findall(inner))
                m = LOCK.search(inner)
                if m and name not in LOCKS:
                    end = inner.rfind("ks_mm_unlock")
                    held.append((os.path.relpath(path, ROOT), start, name,
                                 inner[m.end():end if end > m.end() else len(inner)]))

    def path_to_sink(fn, seen):
        if SINK.match(fn):
            return [fn]
        if fn in seen or fn in LOCKS or fn not in calls:
            return None
        seen.add(fn)
        for c in sorted(calls[fn]):
            p = path_to_sink(c, seen)
            if p:
                return [fn] + p
        return None

    bad = 0
    for rel, start, name, region in sorted(held):
        for callee in sorted(set(CALL.findall(region)) - set(LOCKS)):
            p = path_to_sink(callee, set())
            if p and "%s -> %s" % (name, callee) not in ALLOWED:
                bad += 1
                print("  %s:%d %s holds the address-space lock: %s" % (rel, start, name, " -> ".join(p)))
    if bad or len(held) < 20:
        print("mm-lock-copy=FAIL paths=%d regions=%d" % (bad, len(held)))
        return 1
    print("mm-lock-copy=ok regions=%d" % len(held))
    return 0


if __name__ == "__main__":
    sys.exit(main())
