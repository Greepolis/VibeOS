#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""giano-verify against what tools/boot-sign.py signs, on the host, in seconds.

    verify-tree-test.py

A tree is made, signed with OpenSSL's Ed25519, and spoiled one thing at a time
(docs/filesystems/hierarchy/f4.md step 4): each has to be refused by name.
"""

import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..")
SIGN = [sys.executable, os.path.join(ROOT, "tools", "boot-sign.py")]


def write(path, data):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        f.write(data)


def flip(path, at=-1):
    with open(path, "rb") as f:
        b = bytearray(f.read())
    b[at] ^= 1
    write(path, bytes(b))


def retarget(t):
    os.unlink(t + "/lib/libc.so")
    os.symlink("other.so", t + "/lib/libc.so")


def linked(t):
    # The same bytes through a link: what is listed as a file has to be one.
    os.rename(t + "/bin/tool", t + "/bin/moved")
    os.symlink("moved", t + "/bin/tool")


CASES = (
    ("as signed", None, "VERIFY ok files=4"),
    ("one byte of a library", lambda t: flip(t + "/lib/libc-1.so", 70000), "VERIFY differs "),
    ("a file cut short", lambda t: os.truncate(t + "/bin/tool", 3), "VERIFY differs "),
    ("a file gone", lambda t: os.unlink(t + "/bin/tool"), "VERIFY missing "),
    ("a link to elsewhere", retarget, "VERIFY differs "),
    ("a link for a file", linked, "VERIFY unreadable "),
    ("one byte of the list", lambda t: flip(t + "/MANIFEST", 40), "failed=bad_signature"),
    ("one byte of the signature", lambda t: flip(t + "/MANIFEST.sig"), "failed=bad_signature"),
    ("no signature", lambda t: os.unlink(t + "/MANIFEST.sig"), "failed=no_signature"),
    ("no list", lambda t: os.unlink(t + "/MANIFEST"), "failed=no_manifest"),
    ("/etc changed", lambda t: write(t + "/etc/hosts", b"mine\n"), "VERIFY ok files=4"),
)


def main():
    with tempfile.TemporaryDirectory() as d:
        key, tree, exe = d + "/key.pem", d + "/tree", d + "/giano-verify"
        subprocess.run(SIGN + ["key", key, d + "/boot_key.h"], check=True)
        subprocess.run(["cc", "-Wall", "-Wextra", "-Werror", "-O1", "-g", "-fsanitize=address,undefined",
                        "-I", d, "-I", ROOT + "/boot", "-o", exe, ROOT + "/user/verify/giano_verify.c",
                        ROOT + "/boot/ed25519.c"], check=True)
        write(tree + "/lib/libc-1.so", bytes(range(256)) * 600)
        os.symlink("libc-1.so", tree + "/lib/libc.so")
        write(tree + "/bin/tool", b"a tool\n")
        write(tree + "/bin/empty", b"")
        write(tree + "/etc/hosts", b"theirs\n")

        def verify(t, *names):
            r = subprocess.run([exe, t + "/MANIFEST", t, *names], capture_output=True, text=True)
            assert not r.stderr, r.stderr
            return r.returncode, r.stdout

        subprocess.run(SIGN + ["tree", key, tree, "MANIFEST", "etc"], check=True)
        for name, spoil, want in CASES:
            t = d + "/copy"
            shutil.copytree(tree, t, symlinks=True)
            if spoil:
                spoil(t)
            rc, said = verify(t)
            assert want in said and rc == (0 if " ok " in want else 1), "%s: rc=%d %r" % (name, rc, said)
            shutil.rmtree(t)
        rc, said = verify(tree, "bin/tool", "bin/empty")
        assert rc == 0, said
        write(d + "/elsewhere", b"a tool\n")
        assert verify(tree, "bin/tool=" + d + "/elsewhere")[0] == 0
        flip(d + "/elsewhere")
        rc, said = verify(tree, "bin/tool=" + d + "/elsewhere")
        assert rc == 1 and "elsewhere" in said, "a copy that differs: %r" % said
        rc, said = verify(tree, "bin/tool", "etc/hosts")
        assert rc == 1 and "failed=not_listed" in said, "a file nobody signed: %r" % said
        # Signed by somebody, and not by this build.
        subprocess.run(SIGN + ["key", d + "/other.pem", d + "/other.h"], check=True)
        subprocess.run(SIGN + ["tree", d + "/other.pem", tree, "MANIFEST", "etc"], check=True)
        rc, said = verify(tree)
        assert rc == 1 and "failed=bad_signature" in said, "another key's list: %r" % said
    print("verify-tree=ok cases=%d" % (len(CASES) + 5))


main()
