#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Xfce on Giano OS (phase DE3 of docs/ui-design/desktop-environments.md).

    xfce-test.py fetch <dir>                          about 80 MB, from Alpine's mirror
    xfce-test.py run <build dir> <desktop> <dir>      <desktop>: what desktop-build.sh made

Xfce is Alpine Linux's, its packages checked as compositor-test.py checks them; the
compositor, its seat and Xwayland are our own. Nothing is installed on this machine. A
release's images carry what fetch leaves, and packages.txt beside it is what
fetch-alpine-source.py finds the source by.

run makes a production root with both, logs in as an ordinary user at the keyboard and
asks for what the phase is done by: the panel and the wallpaper are on the screen, a terminal opens and the
shell in it runs a command, the session logs out well, login asks again, the next
login finds none of the session's programs still running, and a third asks Xfce for Shut
Down and the machine goes off. Prints xfce=ok, or xfce=FAILED
and why; the log and the screen are left in the build directory as xfce.log and .ppm."""
import importlib.util
import os
import re
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
WANTED = ("labwc", "libudev-zero", "libseat", "seatd", "xkeyboard-config", "xwayland", "dbus", "dbus-x11",
          "xfce4-session", "xfce4-panel", "xfdesktop", "xfce4-settings", "xfconf", "thunar", "xfce4-terminal",
          "xfce4-appfinder", "exo", "adwaita-icon-theme", "font-dejavu")
LIMIT_MB = 200
# Before 4.20.4 the first drops the word that the workspaces are on a screen when it comes
# before the screen itself does, as it does here, and xfdesktop then never draws its
# wallpaper. The second is what the newer one is linked with.
NEWER, NEWER_FROM = ("libxfce4windowing", "libdisplay-info"), "v3.24"
SESSION = r"""#!/bin/sh
exec > /dev/tty 2>&1
if [ -e /tmp/second ] && [ ! -e /tmp/third ]; then
    > /tmp/third
    echo "XF_MAY" $(dbus-send --system --print-reply=literal --dest=org.freedesktop.ConsoleKit \
        /org/freedesktop/ConsoleKit/Manager org.freedesktop.ConsoleKit.Manager.CanPowerOff 2>&1)
    echo "XF_LEFT" $(ps -o user,comm | sed -n 's/^vibe *//p') "XF_ALL"
    exec sleep 5
fi
> /tmp/second
( until pidof xfce4-panel && pidof xfdesktop; do sleep 1; done > /dev/null; echo XF_UP
  until [ -c /dev/pts/0 ]; do sleep 1; done; echo XF_TERMINAL
  until [ -s /tmp/ran ]; do sleep 1; done; echo "XF_RAN $(cat /tmp/ran)" ) &
export GDK_GL=disable XDG_CONFIG_DIRS=/etc/xdg
startxfce4 --wayland
echo "XF_END rc=$?"
"""


# What Xfce itself starts at every login: at the third it asks for Shut Down.
HALT = r"""#!/bin/sh
[ -e /tmp/third ] || exit 0
until pidof xfce4-panel; do sleep 1; done > /dev/null
sleep 5
echo XF_HALT > /dev/tty
exec xfce4-session-logout --halt > /dev/tty 2>&1
"""


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, os.path.join(HERE, path))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def settle(root):
    """What the desktop is told about the system it is on: the console's keyboard, which
    startxfce4 reads there, and Xfce for whoever has chosen nothing. And its lower panel
    stays where it is: Xfce hides it as soon as a window is over it, which looks like a
    panel that is gone (user, 2026-12-31)."""
    for name, text in (("vconsole.conf", "KEYMAP=it\n"), ("giano/session", "xfce-wayland\n")):
        os.makedirs(os.path.dirname(os.path.join(root, "etc", name)), exist_ok=True)
        with open(os.path.join(root, "etc", name), "w", newline="\n") as f:
            f.write(text)
    panel = os.path.join(root, "etc", "xdg", "xfce4", "panel", "default.xml")
    hides, stays = ('name="autohide-behavior" type="uint" value="%d"' % n for n in (1, 0))
    with open(panel) as f:
        text = f.read()
    if hides not in text and stays not in text:
        raise SystemExit("xfce-test: the lower panel's setting is not where it was")
    with open(panel, "w", newline="\n") as f:
        f.write(text.replace(hides, stays))


def fetch(where):
    c = load("compositor", "compositor-test.py")
    c.WANTED, c.LIMIT_MB = WANTED, LIMIT_MB
    c.fetch(where, NEWER, NEWER_FROM)
    # What Alpine's installer would have made on the machine, by the packages' own tools.
    root = os.path.join(os.path.abspath(where), "root")
    share, loaders = os.path.join(root, "usr", "share"), os.path.join(root, "usr/lib/gdk-pixbuf-2.0/2.10.0")
    env = dict(os.environ, XDG_DATA_DIRS=share, GDK_PIXBUF_MODULEDIR=os.path.join(loaders, "loaders"))

    def tool(name, *args):
        return subprocess.run([root + "/lib/ld-musl-x86_64.so.1", "--library-path", "%s/usr/lib:%s/lib" % (root, root),
                               os.path.join(root, "usr", "bin", name), *args],
                              check=True, env=env, stdout=subprocess.PIPE, text=True).stdout
    tool("glib-compile-schemas", os.path.join(share, "glib-2.0", "schemas"))
    tool("update-mime-database", os.path.join(share, "mime"))
    with open(os.path.join(loaders, "loaders.cache"), "w") as f:
        f.write(tool("gdk-pixbuf-query-loaders").replace(root, ""))
    for theme in ("Adwaita", "hicolor"):
        tool("gtk-update-icon-cache", "-q", "-t", "-f", os.path.join(share, "icons", theme))
    settle(root)
    print("xfce-fetch=ok")
    return 0


def image(c, build, desktop, where, tmp):
    root, ins = c.load("root", "scripts/make-root-tree.py"), c.load("ins", "scripts/make-install-image.py")
    disk, py = c.load("disk", "scripts/make-boot-disk.py"), sys.executable
    make_tree = os.path.join(HERE, "..", "make-root-tree.py")
    efi, tree = os.path.join(build, "artifacts", "efi_root"), os.path.join(tmp, "tree")
    ins.run(py, make_tree, efi, tree, "--production", "--desktop=" + os.path.join(desktop, "desktop"),
            "--packages=" + os.path.join(where, "root"))
    root.write_accounts(tree, False)
    root.normalise_modes(tree)
    c.put(tree, "etc/giano/session", "trial\n")
    c.put(tree, "usr/share/wayland-sessions/trial.desktop",
          "[Desktop Entry]\nName=Trial\nExec=/bin/sh /trial/xfce.sh\nType=Application\n")
    c.put(tree, "trial/xfce.sh", SESSION)
    c.put(tree, "trial/halt.sh", HALT)
    c.put(tree, "etc/xdg/autostart/trial.desktop",
          "[Desktop Entry]\nType=Application\nName=Trial\nExec=/bin/sh /trial/halt.sh\n")
    esp_tree, esp, img = (os.path.join(tmp, n) for n in ("esp-tree", "esp.img", "disk.img"))
    ins.run(py, make_tree, "--esp", efi, esp_tree)
    ins.run(py, os.path.join(HERE, "..", "make_esp_image.py"), esp_tree, esp, "32")
    if disk.make(esp, tree, img, ins.tree_mb(tree) * 5 // 4 + 128) != 0:
        raise SystemExit("no disk image")
    return img


def panel_shown(path):
    """The top of the screen is the panel's grey from side to side, its buttons apart:
    the console's own bar is blue there, and a screen nobody draws on is black."""
    try:
        with open(path, "rb") as f:
            head = [f.readline() for _ in range(3)]
            w = int(head[1].split()[0])
            row = f.read(w * 3)
    except (IndexError, OSError, ValueError):
        return False
    grey = sum(1 for i in range(0, len(row) - 2, 3) if 16 < min(row[i:i + 3]) and max(row[i:i + 3]) < 96 and
               max(row[i:i + 3]) - min(row[i:i + 3]) <= 8)
    return grey * 4 >= w * 3


def wallpaper_shown(path):
    """The lowest rows, where there is no icon and no window, are not black, nor the
    dark ground of the picture that says it is loading."""
    try:
        with open(path, "rb") as f:
            low = f.read()[-1280 * 3 * 20:]
    except OSError:
        return False
    return sum(1 for b in low if b > 0x20) * 4 > len(low)


def nap(m, seconds):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        m.pump()
        time.sleep(0.02)


def drawn(m, shot, what, colours):
    """login's own screen: its ground in the corner, and `colours` somewhere on it."""
    shot = shot.replace("xfce.ppm", what + ".ppm")
    end = time.monotonic() + 20
    while True:
        m.monitor.sendall(b"screendump %s\n" % shot.encode())
        nap(m, 0.2)
        try:
            with open(shot, "rb") as f:
                px = f.read().split(b"\n", 3)[3]
        except (IndexError, OSError):
            px = b""
        if px[:3] == b"\x0a\x0b\x14" and all(c in px for c in colours):
            return
        if time.monotonic() > end:
            raise RuntimeError("the %s screen is not drawn" % what)


def session(c, m, shot):
    m.expect("giano login: ", 120)
    drawn(m, shot, "login", (b"\x19\xe3\xff" * 40, b"\x14\x16\x2a" * 40))
    m.type("vibe\n")
    m.expect("Password: ", 60)
    m.type("wrong")
    nap(m, 1)
    drawn(m, shot, "password", (b"\x19\xe3\xff" * 40,))
    m.type("\n")
    m.expect("Login incorrect", 60)
    drawn(m, shot, "refused", (b"\xff\x6b\x6b",))
    c.log_in(m)
    began = time.monotonic()
    drawn(m, shot, "loading", (b"\x19\xe3\xff" * 100,))      # giano-splash: only its picture has a bar
    m.expect("XF_UP", 180)
    end = time.monotonic() + 120
    while not (panel_shown(shot) and wallpaper_shown(shot)):
        if time.monotonic() > end:
            raise RuntimeError("the %s is not on the screen" % ("wallpaper" if panel_shown(shot) else "panel"))
        m.monitor.sendall(b"screendump %s\n" % shot.encode())
        nap(m, 2)
    print("xfce-up=%ds" % (time.monotonic() - began))
    m.monitor.sendall(b"sendkey meta_l-ret\n")          # what Xfce's own labwc settings open it with
    m.expect("XF_TERMINAL", 120)
    nap(m, 5)                                          # its window takes the keyboard
    m.type("tty >/tmp/ran\n")
    m.expect("XF_RAN /dev/pts/0", 60)
    m.monitor.sendall(b"screendump %s\n" % shot.encode())
    nap(m, 1)
    m.type("xfce4-session-logout --logout\n")
    m.expect("XF_END rc=0", 90)
    c.log_in(m)
    m.expect("XF_MAY yes", 60)
    m.expect("XF_LEFT", 60)
    m.expect("XF_ALL", 10)
    left = set(re.search(r"XF_LEFT(.*?)XF_ALL", m.text, re.S).group(1).split())
    ours = {"giano-session", "splash", "sh", "ps", "sed", "exe"}      # exe: the sed, before BusyBox has named itself
    if not left or left - ours:
        raise RuntimeError("still running after the logout: %s" % sorted(left))
    c.log_in(m)
    m.expect("XF_HALT", 180)
    end = time.monotonic() + 90
    while m.qemu.poll() is None:
        if time.monotonic() > end:
            raise RuntimeError("Shut Down, asked of Xfce, left the machine on")
        nap(m, 0.5)


def run(build, desktop, where):
    c, first = load("compositor", "compositor-test.py"), load("first_boot", "verify-first-boot.py")
    first.KEYS["/"] = "shift-7"
    shot, log = (os.path.abspath(os.path.join(build, "xfce." + e)) for e in ("ppm", "log"))
    if os.path.exists(shot):
        os.unlink(shot)
    with tempfile.TemporaryDirectory() as tmp:
        m = first.Machine(image(c, build, desktop, where, tmp), tmp, memory="1536M")
        try:
            session(c, m, shot)
        except RuntimeError as e:
            print("xfce=FAILED " + str(e).splitlines()[0])
            return 1
        finally:
            with open(log, "w") as f:
                f.write(m.text)
            m.cut_power()
    print("xfce=ok")
    return 0


def main(argv):
    os.umask(0o022)     # what is put on the image is read by its user, whoever makes it
    if len(argv) == 3 and argv[1] == "fetch":
        return fetch(argv[2])
    if len(argv) == 5 and argv[1] == "run":
        return run(*argv[2:])
    print(__doc__)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv))
