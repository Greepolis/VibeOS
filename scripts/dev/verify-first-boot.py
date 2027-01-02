#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""A production image's first two boots, typed at its keyboard (docs/shell/s2.md).

    scripts/dev/verify-first-boot.py <image.vdi> [--desktop]

A shipped image has one account, root, and no password. The first boot must
ask for one before anybody can log in, and for no other; the password must then work; and after the
power is cut - no shutdown, the machine simply stops - the second boot must not
ask again and must take the same password. That boot ends with `poweroff` and a
third with `reboot`: the machine must do it, with every volume let go of clean. Works on a copy: the image is left
as it was. The host's first sync of that boot takes seven seconds, as one behind
a busy disk does: at a limit of five the password was not kept (M-363). Keys go in through QEMU's monitor, because a console's input is the
keyboard's. An image whose session is a desktop is told "text" for all that.

--desktop is such an image as it is: the first boot asks for the password, root logs in,
Xfce's panel and wallpaper come on the screen, and Shut Down, asked of Xfce by root, who is
all there is on such an image, turns the machine off. Prints first_boot=ok, or first_boot=FAILED and where.
"""

import importlib.util
import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
PASSWORD = "firstboot1"
# QEMU's sendkey names keys by where they are on a US keyboard, and the
# machine's keyboard is Italian since 2026-11-25: '-' is the key a US
# keyboard calls slash. Letters and digits are where they were.
KEYS = {" ": "spc", "\t": "tab", "\n": "ret", "-": "slash", ">": "shift-less", "/": "shift-7", ".": "dot", "=": "shift-0", "\x15": "ctrl-u"}
KEYS.update((c, "shift-" + c.lower()) for c in "ABCDEFGHIJKLMNOPQRSTUVWXYZ")


def find(paths):
    return next((p for p in paths if os.path.exists(p)), None)


SLOW_SYNC = """
#define _GNU_SOURCE
#include <dlfcn.h>
#include <unistd.h>
int fdatasync(int fd) {
    static int (*real)(int);
    static int n;
    if (!real) real = (int (*)(int))dlsym(RTLD_NEXT, "fdatasync");
    if (__atomic_fetch_add(&n, 1, __ATOMIC_RELAXED) == 0) sleep(7);
    return real(fd);
}
"""


def slow_sync(tmp):
    """QEMU's flush is the host's fdatasync: one that takes its time."""
    src, lib = os.path.join(tmp, "slow.c"), os.path.join(tmp, "slow.so")
    with open(src, "w") as f:
        f.write(SLOW_SYNC)
    subprocess.run(["cc", "-shared", "-fPIC", src, "-o", lib, "-ldl"], check=True)
    return dict(os.environ, LD_PRELOAD=lib)


class Machine:
    def __init__(self, disk, tmp, env=None, more=(), memory="512M"):
        code = find(["/usr/share/OVMF/OVMF_CODE_4M.fd", "/usr/share/OVMF/OVMF_CODE.fd",
                     "/usr/share/ovmf/OVMF_CODE.fd"])
        tmpl = find(["/usr/share/OVMF/OVMF_VARS_4M.fd", "/usr/share/OVMF/OVMF_VARS.fd",
                     "/usr/share/ovmf/OVMF_VARS.fd"])
        if not code or not tmpl:
            raise RuntimeError("OVMF firmware not found")
        vars_fd = os.path.join(tmp, "vars.fd")
        if not os.path.exists(vars_fd):
            shutil.copyfile(tmpl, vars_fd)
        ser, mon = os.path.join(tmp, "serial.sock"), os.path.join(tmp, "monitor.sock")
        for p in (ser, mon):
            if os.path.exists(p):
                os.unlink(p)
        # The same accelerator as every gate here: none (CLAUDE.md).
        self.qemu = subprocess.Popen(
            ["qemu-system-x86_64", "-machine", "q35", "-accel", "tcg", "-smp", "2", "-m", memory, "-display", "none",
             "-chardev", "socket,id=s0,path=%s,server=on,wait=off" % ser, "-serial", "chardev:s0",
             "-monitor", "unix:%s,server=on,wait=off" % mon,
             "-drive", "if=pflash,format=raw,readonly=on,file=%s" % code,
             "-drive", "if=pflash,format=raw,file=%s" % vars_fd,
             "-drive", "file=%s,if=none,id=d0,format=raw" % disk,
             "-device", "virtio-blk-pci,drive=d0,bootindex=1", "-net", "none", "-no-reboot"] +
            [a for i, d in enumerate(more, 1) for a in
             ("-drive", "file=%s,if=none,id=d%d,format=raw" % (d, i), "-device", "virtio-blk-pci,drive=d%d" % i)],
            env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        self.serial = self.connect(ser)
        self.monitor = self.connect(mon)
        self.text = ""
        self.at = 0

    def connect(self, path):
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        end = time.monotonic() + 15
        while True:
            try:
                s.connect(path)
                s.setblocking(False)
                return s
            except OSError:
                if time.monotonic() > end or self.qemu.poll() is not None:
                    raise RuntimeError("QEMU did not open " + path)
                time.sleep(0.05)

    def pump(self):
        for s in (self.serial, self.monitor):
            try:
                data = s.recv(65536)
            except BlockingIOError:
                continue
            if s is self.serial and data:
                self.text += data.decode("utf-8", errors="replace").replace("\r", "")

    def expect(self, word, timeout=240):
        """Past what has been matched already: each prompt is a new one."""
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            self.pump()
            i = self.text.find(word, self.at)
            if i >= 0:
                self.at = i + len(word)
                return
            if self.qemu.poll() is not None:
                break
            time.sleep(0.05)
        # Since the last thing that did appear, and not 300 characters: what a
        # program said before it gave up was just above them.
        raise RuntimeError("never saw %r; the console since what was seen last:\n%s"
                           % (word, self.text[self.at:][:6000]))

    def type(self, line):
        for c in line:
            self.monitor.sendall(("sendkey %s\n" % KEYS.get(c, c)).encode())
            time.sleep(0.12)
            self.pump()

    def ends(self, how):
        """The machine ends itself: QEMU goes, a reset included (-no-reboot)."""
        if how == "button":
            self.monitor.sendall(b"system_powerdown\n")     # what a hypervisor's "ACPI shutdown" is
            self.expect("[POWER] button\n", 30)
            how = "off"
        elif how == "desktop":                              # typed already
            self.type("\n")
            how = "off"
            self.expect("[FS] SHUTDOWN", 90)
            self.at -= len("[FS] SHUTDOWN")
        else:
            self.type({"off": "poweroff", "restart": "reboot"}[how] + "\n")
        self.expect("[FS] SHUTDOWN volumes=0x")
        self.expect("[POWER] %s\n" % how)
        said = self.text[self.text.rfind("[FS] SHUTDOWN"):]
        r = re.match(r"\[FS\] SHUTDOWN volumes=0x([0-9a-f]+) clean=0x([0-9a-f]+)", said)
        if not r or r.group(1) != r.group(2):
            raise RuntimeError("a volume was not let go of clean: %r" % said[:120])
        try:
            self.qemu.wait(30)
        except subprocess.TimeoutExpired:
            raise RuntimeError("the machine did not end itself: " + how) from None

    def cut_power(self):
        self.qemu.kill()
        self.qemu.wait()
        self.serial.close()
        self.monitor.close()


def check_names(disk, tmp):
    """What a production root has, read off its partition by debugfs: the
    system's programs under their names, and none of the gate's test programs
    (docs/shell/s3.md)."""
    esp, root = os.path.join(tmp, "esp.part"), os.path.join(tmp, "root.part")
    tool = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "make-boot-disk.py")
    subprocess.run([sys.executable, tool, "extract", disk, esp, root], check=True, stdout=subprocess.DEVNULL)

    def there(path):
        r = subprocess.run(["debugfs", "-R", "stat %s" % path, root], stdout=subprocess.PIPE,
                           stderr=subprocess.PIPE, universal_newlines=True)
        return "Inode:" in r.stdout
    for path in ("/usr/bin/busybox", "/usr/bin/login", "/usr/bin/sh", "/usr/bin/ls", "/usr/lib/giano/init"):
        if not there(path):
            raise RuntimeError("a production root has no " + path)
    for path in ("/usr/lib/giano/test", "/usr/bin/BUSYBOX.ELF", "/usr/bin/INIT.ELF"):
        if there(path):
            raise RuntimeError("a production root has " + path)
    os.unlink(esp)
    os.unlink(root)


def session_is(disk, name):
    """Writes the session everybody gets on the root partition. -> the one that was there"""
    with open(disk, "rb") as f:
        f.seek(446)
        table = f.read(64)
    part = next(table[i:i + 16] for i in range(0, 64, 16) if table[i + 4] == 0x83)
    at = "%s?offset=%d" % (disk, int.from_bytes(part[8:12], "little") * 512)

    def ask(how, *commands):
        text = "".join(c + "\n" for c in commands)
        return subprocess.run(["debugfs", *how, "-f", "-", at], input=text, check=True,
                              stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True).stdout
    was = ask([], "cat /etc/giano/session").replace("debugfs: cat /etc/giano/session", "").strip()
    if was and name:
        with tempfile.NamedTemporaryFile("w", suffix=".session") as f:
            f.write(name + "\n")
            f.flush()
            ask(["-w"], "rm /etc/giano/session", "write %s /etc/giano/session" % f.name)
        if name not in ask([], "cat /etc/giano/session"):
            raise RuntimeError("the session was not written")
    return was


def desktop(image, tmp):
    """The image as somebody starts it who has just downloaded it."""
    spec = importlib.util.spec_from_file_location("xfce", os.path.join(HERE, "xfce-test.py"))
    x = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(x)
    disk, shot = os.path.join(tmp, "disk.raw"), os.path.abspath("first-boot-desktop.ppm")
    subprocess.run(["qemu-img", "convert", "-O", "raw", image, disk], check=True)
    if os.path.exists(shot):
        os.unlink(shot)             # the last run's shows a desktop already
    if "xfce" not in session_is(disk, None):
        raise RuntimeError("the image's session is not Xfce")
    m = Machine(disk, tmp, memory="2048M")
    try:
        for asked in ("New password for root: ", "Again: "):
            m.expect(asked)
            m.type(PASSWORD + "\n")
        m.expect("giano login: ")
        m.type("roo\t")                                 # Tab: to the password, back, and on
        m.expect("Password: ")
        m.type("x\t")
        m.expect("giano login: ")
        m.type("t\t")                                   # what was there is there still
        m.expect("Password: ")
        m.type(PASSWORD + "\n")
        end = time.monotonic() + 420
        while not (x.panel_shown(shot) and x.wallpaper_shown(shot)):
            if time.monotonic() > end:
                raise RuntimeError("Xfce is not on the screen: " + shot)
            m.monitor.sendall(b"screendump %s\n" % shot.encode())
            x.nap(m, 3)
        x.nap(m, 10)                                    # the panel is drawn before the keys are anybody's
        m.monitor.sendall(b"sendkey meta_l-ret\n")      # a terminal, as in xfce-test.py
        m.expect("[EXEC] /usr/bin/xfce4-terminal", 60)
        x.nap(m, 15)                                    # its window takes the keyboard
        m.type("xfce4-session-logout --halt")
        m.monitor.sendall(b"screendump %s\n" % shot.encode())
        x.nap(m, 1)
        m.ends("desktop")
    finally:
        m.cut_power()


def run(image, tmp):
    disk = os.path.join(tmp, "disk.raw")
    subprocess.run(["qemu-img", "convert", "-O", "raw", image, disk], check=True)
    check_names(disk, tmp)
    session_is(disk, "text")

    # Written a moment ago and not on the disk yet: the guest's first flush would
    # carry all of it, however long that takes here.
    with open(disk, "rb") as f:
        os.fsync(f.fileno())

    m = Machine(disk, tmp, slow_sync(tmp))
    try:
        m.expect("New password for root: ")
        m.type("short\n")                           # refused: under eight characters
        m.expect("At least 8 characters")
        m.expect("New password for root: ")
        m.type(PASSWORD + "\n")
        m.expect("Again: ")
        m.type(PASSWORD + "\n")
        m.expect("giano login: ")
        m.type("root\n")
        m.expect("Password: ")
        m.type("wrongpassword\n")
        m.expect("Login incorrect")
        m.expect("giano login: ")
        m.type("root\n")
        m.expect("Password: ")
        m.type(PASSWORD + "\n")
        m.expect("#\x1b[0m ")
        m.type("id -u\n")
        m.expect("ring3): 0\n")   # the output, whole: the typed echo goes a byte at a time
    finally:
        m.cut_power()     # no shutdown: what fsync promised is what survives

    for how, computer in (("off", "giano"), ("restart", "studio-1"), ("button", "studio-1")):
        m = Machine(disk, tmp)
        try:
            m.expect(computer + " login: ")
            if "New password" in m.text:
                raise RuntimeError("a later boot asked for a password again")
            m.type("root\n")
            m.expect("Password: ")
            m.type(PASSWORD + "\n")
            m.expect("#\x1b[0m ")
            if how == "button":     # the key beside the right Shift, - to an Italian keyboard (M-364)
                m.type("echo a-b\n")
                m.expect("ring3): a/b\n")
            else:
                m.type("id -u\n")
                m.expect("ring3): 0\n")
            m.expect("#\x1b[0m ")
            if how == "off":        # the time zones are there (M-365)
                m.type("ln -sf /usr/share/zoneinfo/Asia/Tokyo /etc/localtime\n")
                m.expect("#\x1b[0m ")
                m.type("date\n")
                m.expect(" JST ")
                m.expect("#\x1b[0m ")
            if how == "restart":    # and the keyboard, from the next one
                m.type("echo KEYMAP=us > /etc/vconsole.conf\n")
                m.expect("#\x1b[0m ")
            if how == "off":        # the name it has from the next boot on (M-366)
                m.type("echo studio-1 > /etc/hostname\n")
                m.expect("#\x1b[0m ")
            m.ends(how)
        finally:
            m.cut_power()


def main():
    if len(sys.argv) not in (2, 3) or sys.argv[2:] not in ([], ["--desktop"]):
        print(__doc__.strip().splitlines()[2].strip())
        return 2
    with tempfile.TemporaryDirectory(prefix="vibeos-first-boot-") as tmp:
        try:
            (desktop if sys.argv[2:] else run)(sys.argv[1], tmp)
        except (RuntimeError, OSError, subprocess.SubprocessError) as e:
            print("first_boot=FAILED %s" % e)
            return 1
    print("first_boot=ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
