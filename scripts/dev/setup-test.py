#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The guided installation's questions, answered through a pseudo-terminal
(docs/filesystems/hierarchy/f4.md step 3).

    setup-test.py [--keep]

Runs on the host and touches no disk: the program is built with SETUP_TEST, which
takes /dev, giano-install and the answers' directory from a temporary one. Its
"disks" are sparse files there and its giano-install is a script that writes down
how it was called."""
import os
import pty
import re
import select
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
USER = os.path.join(HERE, "..", "..", "user") if os.path.basename(HERE) == "dev" else HERE
ANSI = re.compile(r"\x1b\[[0-9;]*[A-Za-z]")
FAKE = """#!/bin/sh
echo "$@" > %(d)s/called
cp %(d)s/answers/* %(d)s/kept/ && stat -c '%%a %%n' %(d)s/answers/* > %(d)s/modes
echo INSTALL disk=$1
[ -e %(d)s/spoiled ] && { echo INSTALL failed=medium:x; exit 1; }
echo INSTALL medium=ok; echo INSTALL table=ok
[ -e %(d)s/break ] && { echo INSTALL failed=system_differs; exit 1; }
echo INSTALL progress 1 4; echo INSTALL progress 4 4
for w in system data accounts esp; do echo INSTALL $w=ok; done
echo INSTALL done disk=$1
"""


class Term:
    def __init__(self, exe):
        self.pid, self.fd = pty.fork()
        if self.pid == 0:
            os.execv(exe, [exe])
        self.all, self.at = "", 0

    def until(self, what, limit=10):
        end = time.time() + limit
        while True:
            i = self.all.find(what, self.at)
            if i >= 0:
                got = self.all[self.at:i + len(what)]
                self.at = i + len(what)
                return got
            if time.time() > end:
                raise AssertionError("no %r after %r" % (what, self.all[self.at:][-300:]))
            if select.select([self.fd], [], [], 0.2)[0]:
                try:
                    self.all += ANSI.sub("", os.read(self.fd, 4096).decode())
                except OSError:
                    if what not in self.all[self.at:]:
                        raise AssertionError("ended before %r: %r" % (what, self.all[self.at:][-300:]))

    def say(self, line):
        os.write(self.fd, line.encode() + b"\n")

    def ended(self):
        end = time.time() + 15
        while True:
            if not select.select([self.fd], [], [], max(0, end - time.time()))[0]:
                raise AssertionError("still asking: %r" % self.all[-200:])
            try:
                b = os.read(self.fd, 4096)
            except OSError:
                break
            if not b:
                break
            self.all += ANSI.sub("", b.decode())
        return os.waitstatus_to_exitcode(os.waitpid(self.pid, 0)[1])


def accounts(t):
    """Questions 2 and 3, with every answer that has to be refused."""
    t.until("Password for root: ")
    t.say("short")
    t.until("At least 8")
    t.until("Password for root: ")
    t.say("correct horse")
    t.until("Again: ")
    t.say("correct hose")
    t.until("They differ")
    t.until("Password for root: ")
    t.say("correct horse")
    t.until("Again: ")
    t.say("correct horse")
    for bad in ("Anna", "an:na", "../x", "root", "", "a" * 32):
        t.until("Name: ")
        t.say(bad)
    t.until("Name: ")
    t.say("anna")
    t.until("Password for anna: ")
    t.say("battery staple")
    t.until("Again: ")
    t.say("battery staple")


def main():
    with tempfile.TemporaryDirectory() as d:
        for n in ("dev", "kept"):
            os.mkdir(os.path.join(d, n))
        for name, mb in (("sda", 4096), ("vdb", 8192), ("sdc", 100), ("sda1", 1), ("sdaa", 4096)):
            with open(os.path.join(d, "dev", name), "wb") as f:
                f.truncate(mb << 20)
        with open(os.path.join(d, "install"), "w") as f:
            f.write(FAKE % {"d": d})
        os.chmod(os.path.join(d, "install"), 0o700)
        exe = os.path.join(d, "setup")
        subprocess.run(["cc", "-Wall", "-Wextra", "-Werror", "-O1", "-g", "-fsanitize=address,undefined",
                        "-DSETUP_TEST", '-DSETUP_DEV="%s/dev"' % d, '-DSETUP_INSTALL="%s/install"' % d,
                        '-DSETUP_ANSWERS="%s/answers"' % d, "-o", exe,
                        os.path.join(USER, "setup", "giano_setup.c"), os.path.join(USER, "login", "ask.c"),
                        "-lcrypt"], check=True)
        called = os.path.join(d, "called")

        # Refusing at the last question writes nothing.
        t = Term(exe)
        t.until("no warranty")
        listed = t.until("Install on which one? ")
        assert "sda" in listed and "1 partition" in listed and "vdb" in listed, listed
        assert "sdc" not in listed and "sdaa" not in listed, listed
        t.say("7")
        t.until("no such disk")
        t.until("Install on which one? ")
        t.say("2")
        accounts(t)
        summary = t.until("Type vdb to install")
        assert "Everything on vdb will be erased" in summary and "anna" in summary, summary
        t.say("yes")
        assert t.ended() == 0 and "Nothing was written" in t.all
        assert not os.path.exists(called), "installed without the disk's name"
        for secret in ("correct horse", "battery staple"):
            assert secret not in t.all, "a password was echoed"

        # An installation that fails says so, and never that it is done.
        open(os.path.join(d, "break"), "w").close()
        t = Term(exe)
        t.until("Install on which one? ")
        t.say("vdb")
        accounts(t)
        t.until("start over: ")
        t.say("vdb")
        t.until("failed: system_differs")
        t.until("vdb cannot start a system")
        t.until("Press Enter")
        t.say("")
        assert t.ended() == 0 and "is installed" not in t.all
        assert not os.path.exists(os.path.join(d, "answers")), "the hashes were left behind"
        os.rename(os.path.join(d, "break"), os.path.join(d, "spoiled"))
        os.unlink(called)

        # A medium that is not as signed: the disk is as it was, and it says so.
        t = Term(exe)
        t.until("Install on which one? ")
        t.say("vdb")
        accounts(t)
        t.until("start over: ")
        t.say("vdb")
        t.until("failed: medium:x")
        t.until("Nothing was written on vdb")
        t.until("Press Enter")
        t.say("")
        assert t.ended() == 0 and "is installed" not in t.all
        os.unlink(os.path.join(d, "spoiled"))
        os.unlink(called)

        t = Term(exe)
        t.until("Install on which one? ")
        t.say("vdb")
        accounts(t)
        t.until("start over: ")
        t.say("vdb")
        t.until("100%")
        t.until("is installed")
        t.until("restart. ")
        t.say("")
        assert t.ended() == 0
        assert open(called).read().split() == [d + "/dev/vdb", d + "/answers"], open(called).read()
        kept = {n: open(os.path.join(d, "kept", n)).read() for n in ("passwd", "group", "shadow")}
        assert kept["passwd"].splitlines()[1] == "anna:x:1000:1000::/home/anna:/usr/bin/vsh", kept
        assert kept["group"] == "root:x:0:\nanna:x:1000:\n", kept
        for line, who, pw in zip(kept["shadow"].splitlines(), ("root", "anna"), ("correct horse", "battery staple")):
            name, h = line.split(":")[:2]
            salt = h.split("$")[2]
            want = subprocess.run(["openssl", "passwd", "-6", "-salt", salt, pw], capture_output=True,
                                  text=True, check=True).stdout.strip()
            assert name == who and h == want, "%s's hash is not the password's" % who
        assert "600 %s/answers/shadow" % d in open(os.path.join(d, "modes")).read()
        assert not os.path.exists(os.path.join(d, "answers")), "the hashes were left behind"
        if "--show" in sys.argv:
            print(t.all)
    print("setup=ok")


main()
