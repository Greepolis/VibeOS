#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""A compositor on Giano OS (phase DE1 of docs/ui-design/desktop-environments.md).

    compositor-test.py built <build dir> <dir>        labwc as desktop-build.sh made it there
    compositor-test.py x11 <build dir> <dir>          the same, with a program that speaks X11
    compositor-test.py windows <build dir> <dir>      the same, with a Windows program
    compositor-test.py session <build dir> <dir>      the same labwc, by logging in
    compositor-test.py fetch <dir>                    about 20 MB, from Alpine's mirror
    compositor-test.py run <build dir> <dir> [cage|labwc]

built is the one that counts: labwc and seatd from pinned sources, where they will be on
a disk, /usr and /etc. The other two are the trial that came first, with Alpine Linux's
packages: it said what the kernel lacked before any time went into building. The packages are musl's, as our programs are; they
go into <dir> and from there into a disk image of the trial's own, under /alpine.
Nothing is installed on this machine and nothing reaches an image that is shipped.

fetch believes the index if Alpine's key signed it, and a package if the same key signed
it, its checksum is the index's and its data the package's own. The key comes from the
mirror too, in the package alpine-keys, over https. Mesa and LLVM, five sixths of the
whole, are left out: under pixman wlroots calls nothing of theirs and only wants the
names there, so libEGL and libGLESv2 are made here of functions that return 0.

session is a production root with that desktop (make-root-tree.py --desktop), and an
ordinary user at the keyboard. Their first login is a graphic session with the window
in it, that Ctrl+C does not reach through the console; it ends well and login asks
again. The second login's session fails twice, and has to leave them at the shell with
the reason.

x11 is built with tests/linux/x11_pattern.c for its client: labwc starts Xwayland when it
connects, and its window and title are looked for in the same way.

windows is built with user/win/desk/desk.c for its client: its picture, a text in it that gdi32
wrote and its title are looked for, then it is typed to, clicked, written in, a list of it opened
and a row chosen with the mouse, closed by its frame's
key and answered when it asks whether to, and has to say that it heard of each.

The other two boot the image with seatd and the compositor, which starts tests/linux/wl_pattern.c.
Its four colours are looked for on the screen, and with our own labwc its title too, in
the letters of the font that is shipped; then it is killed, and the compositor has
to be there still. Prints compositor=ok, or compositor=FAILED and why; the serial log
and the screen are left in the build directory as compositor-<name>.log and .ppm."""
import base64
import collections
import hashlib
import importlib.util
import io
import os
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import time
import urllib.request
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.join(HERE, "..", "..")
MIRROR = "https://dl-cdn.alpinelinux.org/alpine/%s/x86_64/%s"
RELEASE = "v3.22"
KEY = "alpine-devel@lists.alpinelinux.org-6165ee59.rsa.pub"
WANTED = ("cage", "labwc", "libudev-zero", "libseat", "seatd", "xkeyboard-config")
LEFT_OUT = ("mesa", "llvm20-libs")
LIMIT_MB = 60
FONT = "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf"
BUILT = r"""#!/bin/sh
export XDG_RUNTIME_DIR=/tmp/xdg HOME=/root WLR_RENDERER=pixman WLR_BACKENDS=drm,libinput LIBSEAT_BACKEND=seatd
mkdir -p /run $XDG_RUNTIME_DIR; chmod 700 $XDG_RUNTIME_DIR
al() { p=$1; shift; exec /usr/bin/$p "$@"; }
"""
SESSION = r"""#!/bin/sh
exec 3> /dev/tty                        # what the test reads: the rest goes to a file
if [ -e /tmp/second ]; then cat $XDG_RUNTIME_DIR/session.log >&3; echo "the trial breaks"; exit 3; fi
> /tmp/second
exec labwc -s "/bin/sh /trial/client.sh"
"""
SESSION_CLIENT = r"""#!/bin/sh
/trial/wl_pattern 60 >&3 & p=$!
sleep 10                                # the screen is looked at, and Ctrl+C typed
kill -0 $p && echo "DE2_ALIVE $(id -un) $XDG_SESSION_TYPE" >&3
kill $p $LABWC_PID
"""
COLOURS = {"ff0000", "00ff00", "0000ff", "ffff00"}
TITLE = {"wl_pattern": "Giano OS", "x11_pattern": "Giano X11", "desk.exe": "Giano Win"}
SHOWN = {"wl_pattern": "WL_SHOWN", "x11_pattern": "X11_SHOWN", "desk.exe": "WIN_SHOWN"}

RUN = r"""#!/bin/sh
A=/alpine
export XDG_RUNTIME_DIR=/tmp/xdg XDG_DATA_DIRS=$A/usr/share XDG_CONFIG_DIRS=$A/etc/xdg HOME=/root
export XKB_CONFIG_ROOT=$A/usr/share/X11/xkb FONTCONFIG_FILE=$A/etc/fonts/fonts.conf FONTCONFIG_PATH=$A/etc/fonts
export WLR_RENDERER=pixman WLR_BACKENDS=drm,libinput LIBSEAT_BACKEND=seatd
mkdir -p /run $XDG_RUNTIME_DIR; chmod 700 $XDG_RUNTIME_DIR
al() { p=$1; shift; exec $A/lib/ld-musl-x86_64.so.1 --library-path $A/usr/lib:$A/lib $A/usr/bin/$p "$@"; }
stty -isig                              # Ctrl+C is the desktop's: giano-session turns the keyboard off
( SEATD_VTBOUND=0 al seatd ) &
i=0; while [ ! -S /run/seatd.sock ] && [ $i -lt 20 ]; do sleep 1; i=$((i+1)); done
( al @COMPOSITOR@ ) & c=$!
i=0; while [ ! -e /tmp/killed ] && [ $i -lt 120 ]; do sleep 1; i=$((i+1)); done
sleep 1; kill -0 $c && echo "DE1_ALIVE"
kill $c; wait $c; echo "DE1_END rc=$?"
"""
# cage ends with its program, which is why the pattern is not that program.
CLIENT = r"""#!/bin/sh
/trial/@CLIENT@ 60 & p=$!
sleep 8                                 # the screen is looked at meanwhile
kill -9 $p; wait $p; echo "DE1_KILLED rc=$?"; > /tmp/killed
sleep 5
"""
# This one is closed by who looks at it.
CLIENT_WINDOWS = r"""#!/bin/sh
/trial/desk.exe; echo "DE1_KILLED rc=$?"; > /tmp/killed
sleep 5
"""
START = {"cage": "cage -- /bin/sh /trial/client.sh", "labwc": 'labwc -s "/bin/sh /trial/client.sh"'}


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, os.path.join(REPO, path))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def get(repo, name):
    with urllib.request.urlopen(MIRROR % (repo, name), timeout=60) as r:
        return r.read()


def members(blob):
    """An apk is gzip members one after another: its signature, its control, its data."""
    out = []
    while blob:
        d = zlib.decompressobj(31)
        raw = d.decompress(blob) + d.flush()
        out.append((blob[:len(blob) - len(d.unused_data)], raw))
        blob = d.unused_data
    return out


def untar(raw):
    return tarfile.open(fileobj=io.BytesIO(raw + bytes(1024)), mode="r:")


def check_signature(sig, data, key, what):
    t = untar(sig)
    found = [m for m in t if m.name == ".SIGN.RSA." + KEY]
    if len(found) != 1:
        raise SystemExit("%s: not signed by %s" % (what, KEY))
    with tempfile.TemporaryDirectory() as d:
        for n, b in (("sig", t.extractfile(found[0]).read()), ("data", data), ("key", key)):
            with open(os.path.join(d, n), "wb") as f:
                f.write(b)
        r = subprocess.run(["openssl", "dgst", "-sha1", "-verify", "key", "-signature", "sig", "data"], cwd=d,
                           capture_output=True, text=True)
    if r.returncode != 0:
        raise SystemExit("%s: bad signature" % what)


def index(repo):
    blob = get(repo, "APKINDEX.tar.gz")
    parts = members(blob)
    text = untar(b"".join(p[1] for p in parts[1:])).extractfile("APKINDEX").read().decode()
    return parts, [{l[0]: l[2:] for l in rec.split("\n") if l[1:2] == ":"} for rec in text.split("\n\n") if rec]


def closure(recs):
    """Every package WANTED needs, LEFT_OUT and what only it needs apart."""
    by, prov = {}, collections.defaultdict(list)
    for r in recs:
        by[r["P"]] = r
        for p in [r["P"]] + r.get("p", "").split():
            prov[re.split("[<>=~]", p)[0]].append(r["P"])
    got, todo = {}, list(WANTED)
    while todo:
        want = re.split("[<>=~]", todo.pop(0))[0]
        have = prov.get(want, [])
        if want.startswith("!") or any(p in got for p in have):
            continue
        if not have:
            raise SystemExit("nothing provides " + want)
        p = want if want in by else max(have, key=lambda x: int(by[x].get("k", "0")))
        got[p] = by[p]
        if p not in LEFT_OUT:
            todo += by[p].get("D", "").split()
    return [r for p, r in sorted(got.items()) if p not in LEFT_OUT]


def stand_ins(root):
    lib = os.path.join(root, "usr", "lib")
    syms = subprocess.run(["readelf", "-Ws", "--dyn-syms", os.path.join(lib, "libwlroots-0.18.so")], check=True,
                          capture_output=True, text=True, env=dict(os.environ, LC_ALL="C")).stdout
    missing = {f[7].split("@")[0] for f in (l.split() for l in syms.splitlines()) if len(f) > 7 and f[6] == "UND"}
    for so, prefix in (("libEGL.so.1", "egl"), ("libGLESv2.so.2", "gl")):
        for n in os.listdir(lib):
            if n.startswith(so):
                os.unlink(os.path.join(lib, n))
        text = "".join("void *%s(void) { return 0; }\n" % s for s in sorted(missing)
                       if re.match(prefix + "[A-Z]", s))
        subprocess.run(["cc", "-shared", "-fPIC", "-nostdlib", "-Wl,-soname," + so, "-o", os.path.join(lib, so),
                        "-xc", "-"], input=text.encode(), check=True)


def fetch(where, newer=(), release=None):
    """WANTED and what it needs; then, over them, the packages in newer of a later release."""
    root = os.path.join(where, "root")
    if os.path.exists(root):
        raise SystemExit(root + " is there already")
    base = RELEASE + "/main"
    parsed = {"%s/%s" % (v, r): index("%s/%s" % (v, r))
              for v in (RELEASE, release) if v for r in ("main", "community")}
    keys = next(r for r in parsed[base][1] if r["P"] == "alpine-keys")
    blob = members(get(base, "alpine-keys-%s.apk" % keys["V"]))
    key = untar(b"".join(p[1] for p in blob[2:])).extractfile("etc/apk/keys/" + KEY).read()
    recs = []
    for repo, (parts, rs) in parsed.items():
        check_signature(parts[0][1], b"".join(p[0] for p in parts[1:]), key, "the index of " + repo)
        recs += [dict(r, repo=repo) for r in rs]
    need = closure([r for r in recs if r["repo"].startswith(RELEASE)])
    over = [r for r in recs if r["repo"].startswith(str(release) + "/") and r["P"] in newer]
    if sorted(r["P"] for r in over) != sorted(newer):
        raise SystemExit("not all in %s: %s" % (release, " ".join(newer)))
    need += over
    mb = sum(int(r["S"]) for r in need) / 1048576
    print("packages=%d download_mb=%.1f" % (len(need), mb))
    if mb > LIMIT_MB:
        raise SystemExit("more than %d MB: not fetched" % LIMIT_MB)
    os.makedirs(root)
    for r in need:
        name = "%s-%s.apk" % (r["P"], r["V"])
        parts = members(get(r["repo"], name))
        control, data = parts[1], b"".join(p[0] for p in parts[2:])
        # Alpine's index names a package by SHA-1; its data is held to SHA-256 below.
        q1 = hashlib.sha1(control[0]).digest()  # nosemgrep: python.lang.security.insecure-hash-algorithms.insecure-hash-algorithm-sha1
        if "Q1" + base64.b64encode(q1).decode() != r["C"]:
            raise SystemExit(name + ": not the package of the index")
        check_signature(parts[0][1], control[0], key, name)
        if "datahash = " + hashlib.sha256(data).hexdigest() not in control[1].decode(errors="replace"):
            raise SystemExit(name + ": not the package's data")
        untar(b"".join(p[1] for p in parts[2:])).extractall(root, filter="tar")
    # What fetch-alpine-source.py finds their source by: the recipe and the commit it was built at.
    with open(os.path.join(where, "packages.txt"), "w", newline="\n") as f:
        f.write("".join("%s %s %s %s %s\n" % (r["P"], r["V"], r["o"], r["c"], r["repo"]) for r in need))
    stand_ins(root)
    print("compositor-fetch=ok")
    return 0


def put(tree, name, text):
    path = os.path.join(tree, name)
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", newline="\n") as out:
        out.write(text)


def image(build, where, name, tmp, built, client):
    ins, disk = load("ins", "scripts/make-install-image.py"), load("disk", "scripts/make-boot-disk.py")
    efi, tree, py = os.path.join(build, "artifacts", "efi_root"), os.path.join(tmp, "tree"), sys.executable
    desktop = ["--desktop=" + os.path.join(where, "desktop")] if name == "session" else []
    ins.run(py, os.path.join(REPO, "scripts", "make-root-tree.py"), efi, tree, "--production", *desktop)
    if name == "session":
        root = load("root", "scripts/make-root-tree.py")
        root.write_accounts(tree, False)       # an ordinary user, and nobody asked for a password
        root.normalise_modes(tree)
        put(tree, "etc/giano/session", "trial\n")
        put(tree, "usr/share/wayland-sessions/trial.desktop",
            "[Desktop Entry]\nName=Trial\nExec=/bin/sh /trial/session.sh\nType=Application\n")
        put(tree, "trial/session.sh", SESSION)
        put(tree, "trial/client.sh", SESSION_CLIENT)
    elif built:
        load("root", "scripts/make-root-tree.py").add_desktop(tree, os.path.join(where, "desktop"))
        script = BUILT + RUN[RUN.index("stty -isig"):]
    else:
        shutil.copytree(os.path.join(where, "root"), os.path.join(tree, "alpine"), symlinks=True)
        script = RUN
        # Alpine's labwc does not start without one, and never starts it here.
        os.symlink("/alpine/usr/bin/Xwayland", os.path.join(tree, "usr", "bin", "Xwayland"))
    trial = os.path.join(tree, "trial")
    if name != "session":
        put(tree, "trial/run.sh", script.replace("@COMPOSITOR@", START[name]))
        put(tree, "trial/client.sh", CLIENT_WINDOWS if client == "desk.exe" else CLIENT.replace("@CLIENT@", client))
        put(tree, "etc/giano/services", "sh /usr/bin/sh 0 1 /trial/run.sh\n")
    if client == "desk.exe":
        shutil.copyfile(os.path.join(build, "win", client), os.path.join(trial, client))
        os.chmod(os.path.join(trial, client), 0o700)  # nosemgrep: python.lang.security.audit.insecure-file-permissions.insecure-file-permissions
    else:
        subprocess.run(["musl-gcc", "-static", "-O2", "-Wall", "-Wextra", "-Werror", "-o",
                        os.path.join(trial, client), os.path.join(REPO, "tests", "linux", client + ".c")],
                       check=True)
    # A window's title is drawn and takes a font, and so does a Windows program that asks for Arial.
    if (name == "labwc" and not built) or client == "desk.exe":
        if not os.path.exists(FONT):
            raise SystemExit(name + " needs a font: " + FONT)
        os.makedirs(os.path.join(tree, "usr", "share", "fonts"), exist_ok=True)
        shutil.copyfile(FONT, os.path.join(tree, "usr", "share", "fonts", "sans.ttf"))
    esp_tree, esp, img = (os.path.join(tmp, n) for n in ("esp-tree", "esp.img", "disk.img"))
    ins.run(py, os.path.join(REPO, "scripts", "make-root-tree.py"), "--esp", efi, esp_tree)
    ins.run(py, os.path.join(REPO, "scripts", "make_esp_image.py"), esp_tree, esp, "32")
    if disk.make(esp, tree, img, ins.tree_mb(tree) * 5 // 4 + 64) != 0:
        raise SystemExit("no disk image")
    return img


def colours(path):
    """How much of the screen each colour of the pattern covers, in percent."""
    with open(path, "rb") as f:
        head = [f.readline() for _ in range(3)]
        px = f.read()
    w, h = map(int, head[1].split())
    seen = collections.Counter(px[i:i + 3].hex() for i in range(0, w * h * 3, 3))
    return {c: 100 * seen[c] // (w * h) for c in COLOURS}


def says(path, text):
    """Is the text on the screen, pixel for pixel in the console's font? One colour for
    the letters and another behind them, whatever they are."""
    glyphs = load("font", "scripts/dev/make-font.py")
    font = glyphs.glyphs(glyphs.BDF)
    with open(path, "rb") as f:
        head = [f.readline() for _ in range(3)]
        px = f.read()
    w, h = map(int, head[1].split())
    ink, paper = [], []
    for y in range(16):
        for x in range(8 * len(text)):
            on = font[ord(text[x // 8])][y] >> x % 8 & 1
            (ink if on else paper).append(3 * (y * w + x))
    for y in range(h - 15):
        for at in range(3 * y * w, 3 * (y * w + w - 8 * len(text) + 1), 3):
            i, p = px[at + ink[0]:at + ink[0] + 3], px[at + paper[0]:at + paper[0] + 3]
            if i != p and all(px[at + o:at + o + 3] == i for o in ink) and \
                    all(px[at + o:at + o + 3] == p for o in paper):
                return True
    return False


def log_in(m):
    root = load("root", "scripts/make-root-tree.py")
    m.expect("giano login: ", 120)
    m.type(root.USER_NAME + "\n")
    m.expect("Password: ", 60)
    m.type("vibeos\n")


def in_the_session(m):
    time.sleep(1)                              # the picture first
    m.monitor.sendall(b"sendkey ctrl-c\n")
    m.expect("DE2_ALIVE vibe wayland", 60)
    log_in(m)                           # it ended well: login asks who is next
    m.expect('"trial" failed twice, with status 3', 60)
    m.expect("the trial breaks", 10)
    m.expect("session.log", 10)
    time.sleep(2)
    m.type("id -u\n")
    m.expect("ring3): 1000\n", 60)             # the shell, theirs, and its keyboard


def shoot(m, path):
    if os.path.exists(path):
        os.unlink(path)
    m.monitor.sendall(b"screendump %s\n" % path.encode())
    end = time.monotonic() + 20
    while time.monotonic() < end and not (os.path.exists(path) and os.path.getsize(path) > 100000):
        m.pump()
        time.sleep(0.2)
    time.sleep(0.5)


def use_menus(m, menu):
    """The bar with the keys, down to a menu in a menu; a key for a row; and one at the pointer,
    which the other button asks for and the mouse chooses from."""
    for k in ("alt-f", "down", "down", "right"):
        m.monitor.sendall(b"sendkey %s\n" % k.encode())
        time.sleep(0.5)
    m.expect("WIN_MARK 21", 20)
    time.sleep(1)
    shoot(m, menu)
    for k in ("t", "ctrl-o"):
        m.monitor.sendall(b"sendkey %s\n" % k.encode())
        time.sleep(0.5)
    m.expect("WIN_MENU 22 0", 20)
    m.expect("WIN_MENU 11 1", 20)
    for c in ("mouse_button 2", "mouse_button 0"):  # the right one, whatever QEMU's help says
        m.monitor.sendall(b"%s\n" % c.encode())
        time.sleep(0.5)
    m.expect("WIN_ASKED", 20)
    time.sleep(0.5)
    for _ in range(60):
        if "WIN_MARK 42" in m.text:
            break
        m.monitor.sendall(b"mouse_move 1 4\n")
        time.sleep(0.15)
        m.pump()
    m.expect("WIN_MARK 42", 5)
    for c in ("mouse_button 1", "mouse_button 0"):
        m.monitor.sendall(b"%s\n" % c.encode())
        time.sleep(0.3)
    m.expect("WIN_TOOK 42", 20)


def use_clipboard(m):
    """Copied in one program and pasted in another, and back, through the compositor. What the
    control holds is chosen, so that what is pasted takes its place."""
    for keys, said in ((("ctrl-a", "ctrl-c", "ctrl-n"), "WIN2_SHOWN"), (("ctrl-v",), "WIN2_EDIT 2 n"),
                       (("x",), "WIN2_EDIT 3 x"), (("ctrl-a", "ctrl-x"), "WIN2_EDIT 0 -"), (("f3",), None),
                       (("ctrl-v",), "WIN_EDIT 3 x")):
        for k in keys:
            m.monitor.sendall(b"sendkey %s\n" % k.encode())
            time.sleep(0.5)
        if said:
            m.expect(said, 30)
        time.sleep(0.5)


def use_it(m, asked, opened, menu):
    """The program is typed to, clicked and closed with the key labwc has for that. The pointer
    starts at 100, 100 and is moved towards the middle until the child there says it came."""
    m.expect("WIN_SYSTEM 15", 20)
    m.expect("WIN_FONT 7", 20)
    m.expect("WIN_WAITS 15", 20)
    for k in ("shift-g", "i"):
        m.monitor.sendall(b"sendkey %s\n" % k.encode())
    m.expect("WIN_CHAR G", 20)
    m.expect("WIN_CHAR i", 20)
    for _ in range(300):
        if "WIN_OVER" in m.text:
            break
        m.monitor.sendall(b"mouse_move 9 5\n")
        time.sleep(0.05)
        m.pump()
    m.expect("WIN_OVER 5", 5)
    m.expect("WIN_CURSOR 1", 5)   # a picture of its own, which the compositor took
    for c in ("mouse_button 1", "mouse_button 0"):
        m.monitor.sendall(b"%s\n" % c.encode())
        time.sleep(0.3)
    m.expect("WIN_CLICK 5", 20)
    for k in ("shift-o", "k", "backspace", "n"):    # into an edit control, which has the focus now
        m.monitor.sendall(b"sendkey %s\n" % k.encode())
        time.sleep(0.3)
    m.expect("WIN_EDIT 2 k", 20)
    m.expect("WIN_EDIT 2 n", 20)
    use_clipboard(m)
    for k in ("f2", "down", "f4"):                  # a combo box: its first row, and then its list
        m.monitor.sendall(b"sendkey %s\n" % k.encode())
        time.sleep(0.3)
    m.expect("WIN_DROP", 20)
    time.sleep(1)
    shoot(m, opened)
    for _ in range(100):                           # from the button above it, down to another row
        if "WIN_ROW" in m.text:
            break
        m.monitor.sendall(b"mouse_move 0 5\n")
        time.sleep(0.15)
        m.pump()
    m.expect("WIN_ROW", 5)
    for c in ("mouse_button 1", "mouse_button 0"):
        m.monitor.sendall(b"%s\n" % c.encode())
        time.sleep(0.3)
    m.expect("WIN_PICK 1", 20)
    use_menus(m, menu)
    m.monitor.sendall(b"sendkey alt-f4\n")
    m.expect("WIN_ASKS", 20)
    shoot(m, asked)                                # a message box, which is a dialog of user32's
    m.monitor.sendall(b"sendkey y\n")
    m.expect("WIN_ANSWER 6", 20)


def run(build, where, name, built=False, client="wl_pattern"):
    first = load("first_boot", "scripts/dev/verify-first-boot.py")
    shot, log = (os.path.abspath(os.path.join(build, "compositor-%s.%s" % ({"x11_pattern": "x11", "desk.exe": "windows"}[client] if client != "wl_pattern" else "built" if built else name, e))) for e in ("ppm", "log"))
    asked, opened, menu = (shot[:-4] + e for e in ("-asked.ppm", "-list.ppm", "-menu.ppm"))
    if os.path.exists(shot):
        os.unlink(shot)
    with tempfile.TemporaryDirectory() as tmp:
        m = first.Machine(image(build, where, name, tmp, built, client), tmp)
        try:
            if name == "session":
                log_in(m)
            m.expect(SHOWN[client], 120)
            time.sleep(1 if client == "x11_pattern" else 0)   # said by the X server, not by the compositor
            m.monitor.sendall(b"screendump %s\n" % shot.encode())
            if name == "session":
                in_the_session(m)
            else:
                if client == "desk.exe":
                    time.sleep(1)                  # the picture first
                    use_it(m, asked, opened, menu)
                m.expect("DE1_KILLED rc=%d" % (7 if client == "desk.exe" else 137), 60)
                m.expect("DE1_ALIVE", 60)
                m.expect("DE1_END", 60)
        except RuntimeError as e:
            print("compositor=FAILED name=%s %s" % (name, str(e).splitlines()[0]))
            return 1
        finally:
            with open(log, "w") as f:
                f.write(m.text)
            m.cut_power()
    seen = colours(shot)
    # cage gives its window the screen; labwc's is 640 by 480 with a title.
    least = 24 if name == "cage" else 6 if client == "wl_pattern" else 3
    if min(seen.values()) < least:
        print("compositor=FAILED name=%s the pattern is not on the screen: %s" % (name, seen))
        return 1
    if (built or name == "session") and not says(shot, TITLE[client]):
        print("compositor=FAILED name=%s the window's title is not in the font that is shipped" % name)
        return 1
    if client == "desk.exe" and not says(shot, "Windows on Giano OS"):
        print("compositor=FAILED name=%s what gdi32 wrote is not on the screen" % name)
        return 1
    # Its first letter may be under the pointer, which is where the click left it.
    if client == "desk.exe" and not says(asked, "this window?"):
        print("compositor=FAILED name=%s the message box is not on the screen" % name)
        return 1
    if client == "desk.exe" and not says(opened, "The third row"):
        print("compositor=FAILED name=%s the combo box's list is not on the screen" % name)
        return 1
    if client == "desk.exe" and not (says(menu, "ore of them") and says(menu, "Deeper")):   # not the letters with a line under them
        print("compositor=FAILED name=%s the menus are not on the screen" % name)
        return 1
    print("compositor=ok name=%s each_colour_percent=%s" % (name, sorted(seen.values())))
    return 0


def main(argv):
    os.umask(0o022)     # what is put on the image is read by its user, whoever makes it
    if len(argv) == 3 and argv[1] == "fetch":
        return fetch(argv[2])
    if len(argv) == 4 and argv[1] == "built":
        return run(argv[2], argv[3], "labwc", built=True)
    if len(argv) == 4 and argv[1] == "x11":
        return run(argv[2], argv[3], "labwc", built=True, client="x11_pattern")
    if len(argv) == 4 and argv[1] == "windows":
        return run(argv[2], argv[3], "labwc", built=True, client="desk.exe")
    if len(argv) == 4 and argv[1] == "session":
        return run(argv[2], argv[3], "session")
    if len(argv) in (4, 5) and argv[1] == "run" and argv[-1 if len(argv) == 5 else 1] in ("run", *START):
        return max(run(argv[2], argv[3], n) for n in (argv[4:] or START))
    print(__doc__)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv))
