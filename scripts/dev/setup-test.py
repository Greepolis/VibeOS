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

AGAIN = """#!/bin/sh
echo "$@" > %(d)s/again
echo REINSTALL medium=ok disk=$1; echo REINSTALL accounts_from=2
echo REINSTALL progress 1 4; echo REINSTALL progress 4 4; echo REINSTALL system=ok
[ -e %(d)s/break ] && { echo REINSTALL failed=system_unclean; exit 1; }
echo REINSTALL accounts=$(cat %(d)s/accounts); echo REINSTALL esp=ok; echo REINSTALL done disk=$1
"""


class Term:
    def __init__(self, exe, keyboard=""):
        self.pid, self.fd = pty.fork()
        if self.pid == 0:
            os.execv(exe, [exe])
        self.all, self.at = "", 0
        self.until("Enter alone for 1. ")
        self.say(keyboard)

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


def accounts(t, computer="", session=(), zone=("",)):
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
    for bad in ("Studio", "my pc", "-a", "a-", "a/b", "a" * 33):
        t.until("Computer: ")
        t.say(bad)
    t.until("Computer: ")
    t.say(computer)
    for answer in zone:
        t.until("City (")
        t.say(answer)
    for answer in session:
        t.until("Which one? ")
        t.say(answer)


def main():
    os.umask(0)     # a private one would hide an answer that setup left readable
    with tempfile.TemporaryDirectory() as d:
        for n in ("dev", "kept"):
            os.mkdir(os.path.join(d, n))
        for name, mb in (("sda", 4096), ("vdb", 8192), ("sdc", 100), ("sda1", 1), ("sdaa", 4096)):
            with open(os.path.join(d, "dev", name), "wb") as f:
                f.truncate(mb << 20)
        with open(os.open(os.path.join(d, "install"), os.O_CREAT | os.O_WRONLY, 0o700), "w") as f:
            f.write(FAKE % {"d": d})
        with open(os.open(os.path.join(d, "reinstall"), os.O_CREAT | os.O_WRONLY, 0o700), "w") as f:
            f.write(AGAIN % {"d": d})
        exe = os.path.join(d, "setup")
        cc = ["cc", "-Wall", "-Wextra", "-Werror", "-O1", "-g", "-fsanitize=address,undefined",
                        "-DSETUP_TEST", '-DSETUP_DEV="%s/dev"' % d, '-DSETUP_INSTALL="%s/install"' % d,
                        '-DSETUP_REINSTALL="%s/reinstall"' % d,
                        '-DSETUP_ANSWERS="%s/answers"' % d, '-DSETUP_SESSION="%s/session"' % d,
                        '-DSETUP_KEYMAP="%s/keymap"' % d, '-DSETUP_ZONES="%s/zone.tab"' % d, "-o", exe,
                        os.path.join(USER, "setup", "giano_setup.c"), os.path.join(USER, "login", "ask.c"),
                        "-lcrypt"]
        subprocess.run(cc, check=True)
        called = os.path.join(d, "called")
        keymap = os.path.join(d, "keymap")
        open(keymap, "w").close()
        with open(os.path.join(d, "zone.tab"), "w") as f:
            f.write("# tz\tRome\tEurope/Nowhere\nIT\t+4154+01229\tEurope/Rome\nUS\t+404251-0740023\tAmerica/New_York\tEastern\n"
                    "AU\t-3352+15113\tAustralia/Sydney\tNew South Wales\n")

        # Lines that end as Windows ends them are one answer each (#314).
        r = subprocess.run([exe], input="\r\n7\r\n8\r\n", capture_output=True, text=True, timeout=20)
        assert r.stdout.count("Install on which one? ") == 3, r.stdout

        # Refusing at the last question writes nothing.
        t = Term(exe)
        assert "no warranty" in t.all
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

        # The keyboard is the one chosen before a password is typed on it.
        assert open(keymap).read() == "it"
        t = Term(exe, "9")
        t.until("Enter alone for 1. ")
        t.say("2")
        t.until("Install on which one? ")
        assert open(keymap).read() == "us"
        t.say("vdb")
        accounts(t)
        t.until("start over: ")
        t.say("no")
        t.ended()

        # The installer is not started when it could not be listened to (#332).
        with open(os.path.join(d, "deaf.c"), "w") as f:
            f.write("#include <errno.h>\n#include <stdio.h>\nFILE *deaf(int fd, const char *how);\n"
                    "FILE *deaf(int fd, const char *how) { (void)fd; (void)how; errno = ENOMEM; return 0; }\n")
        subprocess.run([a + "-deaf" if a == exe else a for a in cc] + ["-Dfdopen=deaf", os.path.join(d, "deaf.c")],
                       check=True)
        t = Term(exe + "-deaf")
        t.until("Install on which one? ")
        t.say("vdb")
        accounts(t)
        t.until("start over: ")
        t.say("vdb")
        t.until("could not start: Cannot allocate memory")
        t.until("Press Enter")
        t.say("")
        t.ended()
        assert "is installed" not in t.all and not os.path.exists(called), "an installer nobody listens to"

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
        assert kept["passwd"].splitlines()[1:] == ["messagebus:x:81:81::/:/bin/false",
                                                   "anna:x:1000:1000::/home/anna:/usr/bin/vsh"], kept
        assert kept["group"] == "root:x:0:\ninput:x:23:\nseat:x:24:anna\nvideo:x:27:anna\nmessagebus:x:81:\nanna:x:1000:\n", kept
        assert open(os.path.join(d, "kept", "hostname")).read() == "giano\n"
        assert open(os.path.join(d, "kept", "vconsole.conf")).read() == "KEYMAP=it\n"
        assert open(os.path.join(d, "kept", "zone")).read() == "Europe/Rome\n"
        root, bus, anna = kept["shadow"].splitlines()
        assert bus.startswith("messagebus:!:"), "somebody can log in as the message bus: " + bus
        for line, who, pw in ((root, "root", "correct horse"), (anna, "anna", "battery staple")):
            name, h = line.split(":")[:2]
            salt = h.split("$")[2]
            want = subprocess.run(["openssl", "passwd", "-6", "-salt", salt, pw], capture_output=True,
                                  text=True, check=True).stdout.strip()
            assert name == who and h == want, "%s's hash is not the password's" % who
        assert "600 %s/answers/shadow" % d in open(os.path.join(d, "modes")).read()
        assert not os.path.exists(os.path.join(d, "answers")), "the hashes were left behind"

        # A system with a desktop: which of the two starts is asked, and only then.
        assert "Text only" not in t.all and not os.path.exists(os.path.join(d, "kept", "session")), t.all
        with open(os.path.join(d, "session"), "w") as f:
            f.write("xfce-wayland\n")
        for answers, want, shown, cities, zone in (
                (("", "3", "1"), "xfce-wayland\n", "the desktop", ("../../etc/shadow", "new", "Europe", "new york"), "America/New_York\n"),
                (("2",), "text\n", "text only", ("nowhere", "utc"), "Etc/UTC\n")):
            t = Term(exe)
            t.until("Install on which one? ")
            t.say("vdb")
            accounts(t, "studio-1", answers, cities)
            summary = t.until("start over: ")
            assert "Start   " + shown in summary and "Time    " + zone.strip() in summary, summary
            assert ("there is: America/New_York" in t.all) == ("new" in cities), t.all
            t.say("vdb")
            t.until("is installed")
            t.until("restart. ")
            t.say("")
            assert t.ended() == 0
            assert open(os.path.join(d, "kept", "session")).read() == want
            assert open(os.path.join(d, "kept", "zone")).read() == zone
            assert open(os.path.join(d, "kept", "hostname")).read() == "studio-1\n"
        os.unlink(os.path.join(d, "session"))

        # A disk with a Giano OS: its system can be put back, asked by name.
        with open(os.path.join(d, "dev", "vdb4"), "wb") as f:
            f.write(bytes(1144) + b"giano-data" + bytes(100))
        again = os.path.join(d, "again")
        os.unlink(called)
        for name, accounts_say in (("no", "ok"), ("vdb", "ok"), ("vdb", "none")):
            with open(os.path.join(d, "accounts"), "w") as f:
                f.write(accounts_say)
            t = Term(exe)
            assert "Giano OS" in t.until("Install on which one? ").split("vdb")[1]
            t.say("vdb")
            t.until("Which one? ")
            t.say("vdb")
            t.until("Which one? ")
            t.say("1")
            t.until("start over: ")
            t.say(name)
            if name == "no":
                assert t.ended() == 0 and "Nothing was written" in t.all and not os.path.exists(again)
                continue
            t.until("100%")
            t.until("The system is back.")
            t.until("restart. ")
            t.say("")
            assert t.ended() == 0 and open(again).read().split() == [d + "/dev/vdb"]
            assert ("No accounts could be read" in t.all) == (accounts_say == "none"), t.all
        open(os.path.join(d, "break"), "w").close()
        t = Term(exe)
        t.until("Install on which one? ")
        t.say("vdb")
        t.until("Which one? ")
        t.say("1")
        t.until("start over: ")
        t.say("vdb")
        t.until("failed: system_unclean")
        t.until("nothing was written to /home")
        t.until("Press Enter")
        t.say("")
        assert t.ended() == 0 and "is back" not in t.all
        assert not os.path.exists(called), "a reinstallation installed"
        # And it can still be erased, with every question asked.
        t = Term(exe)
        t.until("Install on which one? ")
        t.say("vdb")
        t.until("Which one? ")
        t.say("2")
        t.until("Password for root: ")
        os.close(t.fd)
        if "--show" in sys.argv:
            print(t.all)
    print("setup=ok")


main()
