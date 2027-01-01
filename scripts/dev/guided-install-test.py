#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The guided installation, answered on the keyboard in QEMU
(docs/filesystems/hierarchy/f4.md step 3).

    guided-install-test.py <build dir> [--screen [--shots=<directory>]]

A machine starts from an install medium with a blank disk beside it. The
questions are answered, wrong disk name first: that must write nothing. Then the
installation runs, the machine restarts itself, and the installed disk alone has
the user who was asked for, with their password, their home and their id. Both
disks are files in a temporary directory. setup-test.py is the questions alone.

The questions are answered as text, or with --screen as the pages they are on the
screen, one of them with the mouse; --shots keeps a picture of each.
"""
import importlib.util
import os
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
_spec = importlib.util.spec_from_file_location("first_boot", os.path.join(HERE, "verify-first-boot.py"))
first = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(first)

ROOT_PASSWORD, USER, USER_PASSWORD, COMPUTER = "correcthorse", "anna", "batterystaple", "studio-1"
TARGET_MB = 3072


class OnScreen:
    """The pages, each announced on the serial line by its title."""
    def __init__(self, m, tmp, shots):
        self.m, self.tmp, self.shots, self.n = m, tmp, shots, 0
        self.w = self.h = 0

    def picture(self, title):
        """The screen's size, and the page kept if asked."""
        self.n += 1
        path = os.path.join(self.shots or self.tmp, "%02d-%s.ppm" % (self.n, "".join(c for c in title if c.isalnum())))
        time.sleep(1)
        self.m.monitor.sendall(b"screendump %s\n" % path.encode())
        end = time.monotonic() + 20
        while time.monotonic() < end:
            self.m.pump()
            if os.path.exists(path):
                with open(path, "rb") as f:
                    head = f.read(15).split()
                if len(head) >= 3 and os.path.getsize(path) >= int(head[1]) * int(head[2]) * 3:
                    self.w, self.h = int(head[1]), int(head[2])
                    return
            time.sleep(0.1)
        raise RuntimeError("no picture of the screen")

    def page(self, title, keys):
        self.m.expect("[%s]\n" % title)
        if self.shots or not self.w:
            self.picture(title)
        self.m.type(keys)

    def next(self):
        """The button, with the mouse: from under the card to its right corner (window.c)."""
        x, y = self.w // 2 + 360 - 32 - 52, self.h // 2 - 125 + 400 - 36
        for s in ("mouse_move %d %d" % (x - self.w // 2, y - (self.h - 60)), "mouse_button 1", "mouse_button 0"):
            self.m.monitor.sendall(s.encode() + b"\n")
            time.sleep(0.5)
            self.m.pump()

    def answer(self):
        self.page("The keyboard", "1\n")
        self.page("The disk", "")
        self.next()
        self.page("The administrator", ROOT_PASSWORD + "\n" + ROOT_PASSWORD + "\n")
        self.page("Your user", "\n".join((USER, USER_PASSWORD, USER_PASSWORD, "")))
        self.page("This computer", "\x15" + COMPUTER + "\n")
        self.page("The time zone", "\x15new york\n")
        self.page("Summary", "vda\n")


def answer(m, last):
    m.expect("Press T to answer as text")
    m.type("t")
    m.expect("Enter alone for 1. ")
    m.type("\n")
    m.expect("Install on which one? ")
    m.type("1\n")
    for who, password in (("root", ROOT_PASSWORD), (USER, USER_PASSWORD)):
        if who != "root":
            m.expect("Name: ")
            m.type(who + "\n")
        m.expect("Password for %s: " % who)
        m.type(password + "\n")
        m.expect("Again: ")
        m.type(password + "\n")
    m.expect("Computer: ")
    m.type(COMPUTER + "\n")
    m.expect("City (Enter alone for Rome): ")
    m.type("new york\n")
    m.expect("start over: ")
    m.type(last + "\n")


def test(build, tmp, screen, shots):
    live, target = os.path.join(tmp, "live.img"), os.path.join(tmp, "target.img")
    subprocess.run([sys.executable, os.path.join(HERE, "..", "make-install-image.py"),
                    os.path.join(build, "artifacts", "efi_root"), live], check=True)
    with open(target, "wb") as f:
        f.truncate(TARGET_MB << 20)
    m = first.Machine(live, tmp, more=(target,))
    try:
        pages = OnScreen(m, tmp, shots) if screen else None
        if pages:
            pages.answer()
        else:
            answer(m, "vda")
        m.expect("Nothing was written.")
        with open(target, "rb") as f:
            if any(f.read(1 << 20)):
                raise RuntimeError("the disk was written before it was named")
        if pages:
            m.type("vdb\n")
        else:
            answer(m, "vdb")
        done, at = "Giano OS is installed.", m.at
        end = time.monotonic() + 400
        while done not in m.text[at:] and "The installation failed" not in m.text[at:] and time.monotonic() < end:
            m.pump()
            time.sleep(0.05)
        if pages:
            pages.picture("end")
        m.expect(done, 5)
        if not pages:
            m.expect("press Enter to restart. ")
        m.type("\n")
        m.expect("[POWER] restart\n")
    finally:
        with open(os.path.join(build, "guided-install.log"), "w") as f:
            f.write(m.text)
        m.cut_power()
    if ROOT_PASSWORD in m.text or USER_PASSWORD in m.text:
        raise RuntimeError("a password is in the log")

    # What the host's own tools say of it.
    for part, path, want in ((65, "/etc/shadow", ("Mode:  0600", "User:     0")),
                             (65, "/etc/passwd", ("Mode:  0644", "User:     0")),
                             (65, "/etc/vconsole.conf", ("Mode:  0644", "User:     0")),
                             (65, "/etc/hostname", ("Mode:  0644", "User:     0")),
                             (65 + 2 * 768, "/" + USER, ("Mode:  0700", "User:  1000", "Flags: 0x40080000"))):
        r = subprocess.run(["debugfs", "-R", "stat " + path, "%s?offset=%d" % (target, part << 20)],
                           capture_output=True, text=True).stdout
        if any(w not in r for w in want):
            raise RuntimeError("%s is not as it should be: %s" % (path, r[:300]))

    # Another machine's firmware variables: the disk is all there is.
    os.unlink(os.path.join(tmp, "vars.fd"))
    m = first.Machine(target, tmp)
    try:
        for who, password, uid in ((USER, USER_PASSWORD, "1000"), ("root", ROOT_PASSWORD, "0")):
            m.expect(COMPUTER + " login: ")
            m.type(who + "\n")
            m.expect("Password: ")
            m.type(password + "\n")
            m.expect("\x1b[0m ")
            m.type("id -u\n")
            m.expect("ring3): %s\n" % uid)
            if who == "root":
                m.type("giano-verify\n")
                m.expect("VERIFY ok files=", 60)
            if who != "root":
                m.type("readlink /etc/localtime\n")
                m.expect("America/New_York\n")
                m.expect("\x1b[0m ")
                m.type("echo hello > note\n")
                m.type("cat NOTE\n")         # a home's names are alike but for case
                m.expect("ring3): hello\n")
                m.type("pwd\n")
                m.expect("ring3): /home/%s\n" % who)
                m.type("exit\n")
        if "New password" in m.text:
            raise RuntimeError("the installed system asked for a password again")
        m.ends("off")
    finally:
        with open(os.path.join(build, "guided-installed.log"), "w") as f:
            f.write(m.text)
        m.cut_power()


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    shots = "".join(a[8:] for a in sys.argv if a.startswith("--shots="))
    if len(args) != 1:
        print(__doc__.strip().splitlines()[3].strip())
        return 2
    with tempfile.TemporaryDirectory(prefix="giano-guided-") as tmp:
        try:
            test(args[0], tmp, "--screen" in sys.argv, shots)
        except (RuntimeError, OSError, subprocess.SubprocessError) as e:
            print("guided-install=FAILED %s" % e)
            return 1
    print("guided-install=ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
