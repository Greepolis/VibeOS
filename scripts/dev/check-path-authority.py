#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Is every walk with the kernel's authority one somebody decided?

`vibeos_path_walk` resolves a name from a root with no credentials: no search
permission is asked on the way, and "/" is the system's root, not the caller's.
Twice that was the defect - H-044, an ELF's interpreter walked as the kernel,
and M-163, the same name checked as the caller and loaded as the kernel, which
found two files for one relative PT_INTERP. The v11 review asked for the class
to be a gate, as `check-user-access.py` is for user pointers (M-172).

So: under kernel/, outside the path layer itself, every function that calls
`vibeos_path_walk(` is listed below with why its walk is the kernel's to make -
nearly always "the name is one already resolved as the caller, walked again to
find its node". A new call in a function that is not listed fails here; so
does a listed function that no longer has one, so the list cannot rot.

Usage: check-path-authority.py
"""

import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
TOP = os.path.join(ROOT, "kernel")
SKIP = {os.path.join("kernel", "fs", "path.c")}
WALK = re.compile(r"\bvibeos_path_walk\s*\(")
FUNC = re.compile(r"^(?:static\s+)?[A-Za-z_][A-Za-z0-9_ \*]*?\b([A-Za-z_][A-Za-z0-9_]*)\s*\([^;]*$")

ALLOWED = {
    ("kernel/abi/files/regular.c", "dir_readdir"):
        "the description's own path plus \"/..\", for the parent's inode: the "
        "directory was opened as the caller",
    ("kernel/abi/files/unixsock.c", "ux_node"):
        "the personality walked the socket's name as the caller, asked write "
        "permission, and rewrote the address to the absolute path "
        "(linux_unix_walk); this finds that node again",
    ("kernel/abi/linux/fs.c", "linux_walk_fd"):
        "the working directory's stored path, and a description's path with "
        "NOFOLLOW: both resolved as the caller when they were set or opened",
    ("kernel/abi/linux/fs.c", "linux_parent_of"):
        "the parent of a path just walked as the caller, for its node",
    ("kernel/abi/linux/fs.c", "linux_sys_fchdir"):
        "a directory descriptor's own path, to check it is still that "
        "directory before it becomes the working directory (#181)",
    ("kernel/abi/mem/umem.c", "vibeos_umem_hidden_file"):
        "a kernel-made name for memfd's hidden file, which no program names",
    ("kernel/abi/nt/file.c", "nt_case_resolve"):
        "case folding of a name the NT layer then opens as the caller; the "
        "walk only finds which spelling exists",
    ("kernel/abi/nt/file.c", "nt_parent_of"):
        "the parent of a path just walked as the caller, for its node",
    ("kernel/abi/nt/file.c", "nt_may_remove_path"):
        "the node a credential question is then put to: the walk feeds the "
        "check, it does not replace it",
    ("kernel/abi/nt/file.c", "nt_query_directory_file"):
        "an entry of a directory the handle was opened on as the caller, for "
        "its attributes",
    ("kernel/arch/x86_64/task_life.c", "hw_proc_create"):
        "the interpreter's path execve's check resolved as the caller, walked "
        "again to confirm the same node before and after the read (M-163); "
        "only an absolute name when the kernel itself started the exec",
}


def functions_with_walks():
    found = {}
    for d, _, files in os.walk(TOP):
        for name in sorted(files):
            if not name.endswith(".c"):
                continue
            path = os.path.join(d, name)
            rel = os.path.relpath(path, ROOT).replace(os.sep, "/")
            if rel.replace("/", os.sep) in SKIP:
                continue
            fn = None
            with open(path, encoding="utf-8") as f:
                for line in f:
                    m = FUNC.match(line)
                    if m and not line.startswith((" ", "\t")):
                        fn = m.group(1)
                    # A comment line is "/*", "//" or " * ..." - not "*err = ...",
                    # a statement through a pointer, which the first version
                    # skipped and so missed a real call in umem.c.
                    stripped = line.lstrip()
                    if WALK.search(line) and not stripped.startswith(("/*", "//", "* ")):
                        found.setdefault((rel, fn), 0)
                        found[(rel, fn)] += 1
    return found


def main():
    found = functions_with_walks()
    bad = []
    for key, n in sorted(found.items()):
        if key not in ALLOWED:
            bad.append("  %s: %s walks with the kernel's authority (%d call%s) and is not listed - "
                       "walk as the caller (vibeos_path_walk_as), or list it with why it may not"
                       % (key[0], key[1], n, "" if n == 1 else "s"))
    for key in sorted(ALLOWED):
        if key not in found:
            bad.append("  %s: %s is listed and no longer walks - take it off the list" % key)
    for line in bad:
        print(line)
    print("path-authority=%s functions=%d" % ("FAIL" if bad else "ok", len(found)))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
