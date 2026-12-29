#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Run the screen and input test on a Linux kernel, under QEMU.

    scripts/dev/de0-on-linux.py <kernel-tree> [build-dir]

DE0's exit (docs/ui-design/desktop-environments.md): the program the boot gate
runs in the guest, tests/linux/drm_de0.c, passes on Linux too, so what it asks of
/dev/dri and /dev/input is Linux's and not this project's idea of it. The same
binary, the same commands to QEMU's monitor and the same reading of the screen as
the gate's, whose functions these are.

<kernel-tree> is where a distribution's kernel packages were unpacked, holding
boot/vmlinuz-* and lib/modules/: Ubuntu's linux-image and linux-modules, say
(dpkg-deb -x; nothing is installed). Nothing of the host is touched: the machine
has no disk, and its memory file is all it boots from.
"""

import ctypes
import glob
import importlib.util
import os
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
MODULES = ("virtio_dma_buf", "virtio-gpu", "psmouse")
INIT = """#!/bin/busybox sh
/bin/busybox mount -t devtmpfs none /dev
for m in %s; do /bin/busybox insmod /$m.ko || echo "DE0_FAIL: insmod $m"; done
/bin/busybox sleep 1
/drm_de0
/bin/busybox sleep 30
""" % " ".join(MODULES)


def gate():
    spec = importlib.util.spec_from_file_location("gate", os.path.join(HERE, "..", "qemu-cli-smoke-linux.py"))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def unzstd(path):
    """A module as the kernel loads it; the packages carry them compressed."""
    with open(path, "rb") as f:
        data = f.read()
    if not path.endswith(".zst"):
        return data
    z = ctypes.CDLL("libzstd.so.1")
    z.ZSTD_getFrameContentSize.restype = ctypes.c_ulonglong
    z.ZSTD_decompress.restype = ctypes.c_size_t
    z.ZSTD_decompress.argtypes = [ctypes.c_char_p, ctypes.c_size_t, ctypes.c_char_p, ctypes.c_size_t]
    size = z.ZSTD_getFrameContentSize(data, ctypes.c_size_t(len(data)))
    if size > 1 << 28:                       # no size in the frame, or not a frame
        raise SystemExit("cannot tell how large %s is" % path)
    out = ctypes.create_string_buffer(size)
    if z.ZSTD_decompress(out, size, data, len(data)) != size:
        raise SystemExit("cannot decompress %s" % path)
    return out.raw


def cpio(entries):
    """An initramfs: (name, mode, bytes) in cpio's "newc" form."""
    out = b""
    for ino, (name, mode, data) in enumerate(list(entries) + [("TRAILER!!!", 0, b"")], 1):
        head = "070701" + "".join("%08X" % v for v in (
            ino, mode, 0, 0, 1, 0, len(data), 0, 0, 0, 0, len(name) + 1, 0))
        out += head.encode() + name.encode() + b"\0"
        out += b"\0" * (-len(out) % 4) + data
        out += b"\0" * (-len(out) % 4)
    return out


def module_file(tree, name):
    found = glob.glob(os.path.join(tree, "lib/modules/*/kernel/**", name + ".ko*"), recursive=True)
    if not found:
        raise SystemExit("no module %s under %s" % (name, tree))
    return found[0]


def main():
    if len(sys.argv) < 2:
        raise SystemExit(__doc__)
    tree = sys.argv[1]
    build = sys.argv[2] if len(sys.argv) > 2 else "build-gcc-Release"
    kernels = glob.glob(os.path.join(tree, "boot/vmlinuz-*"))
    if not kernels:
        raise SystemExit("no boot/vmlinuz-* under %s" % tree)
    files = [("dev", 0o040755, b""), ("bin", 0o040755, b""), ("init", 0o100755, INIT.encode())]
    for name, path in (("drm_de0", os.path.join(build, "drm_de0")), ("bin/busybox", "/usr/bin/busybox")):
        with open(path, "rb") as f:
            files.append((name, 0o100755, f.read()))
    files += [(m + ".ko", 0o100644, unzstd(module_file(tree, m))) for m in MODULES]

    smoke = gate()
    state = {"http_started": True, "nc_started": True, "screen": {}}
    with tempfile.TemporaryDirectory(prefix="de0-linux-") as tmp:
        initrd, serial = os.path.join(tmp, "initrd"), os.path.join(tmp, "serial.log")
        state["monitor"] = os.path.join(tmp, "monitor.sock")
        with open(initrd, "wb") as f:
            f.write(cpio(files))
        qemu = subprocess.Popen([
            "qemu-system-x86_64", "-accel", "tcg", "-machine", "q35", "-m", "1024M", "-smp", "2",
            "-kernel", kernels[0], "-initrd", initrd,
            "-append", "console=tty0 console=ttyS0 panic=-1",
            "-vga", "none", "-device", "virtio-gpu-pci", "-nic", "none", "-display", "none",
            "-serial", "file:" + serial, "-monitor", "unix:" + state["monitor"] + ",server,nowait",
            "-no-reboot"])
        try:
            deadline, text = time.monotonic() + 180, ""
            while time.monotonic() < deadline and qemu.poll() is None and "DE0_FAIL" not in text \
                    and not isinstance(state["screen"].get(3), list):
                time.sleep(0.2)
                if os.path.exists(serial):
                    with open(serial, "rb") as f:
                        text = f.read().decode("utf-8", "replace")
                smoke.drive_guest_programs(text, state)
        finally:
            qemu.kill()
            qemu.wait()
    for line in text.splitlines():
        if "Linux version" in line or "DE0_" in line:
            print(line.strip()[:160])
    print("screens: %s" % state["screen"])
    # The gate's own two buffers, and then anything but the second of them.
    red, green, blue, yellow = "ff0000", "00ff00", "0000ff", "ffff00"
    seen = state["screen"]
    ok = ("DE0_OK: " in text and seen.get(1) == [red, green, blue, yellow]
          and seen.get(2) == [green, blue, yellow, red]
          and isinstance(seen.get(3), list) and seen[3] != seen[2])
    if not ok:
        print("\n".join(text.splitlines()[-25:]))
    print("de0-on-linux=" + ("ok" if ok else "FAIL"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
