#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""An install medium (docs/filesystems/hierarchy/f4.md step 2).

    make-install-image.py <efi_root> <out.img> [--auto[=<program>,<argument>]] [--key=<file.pem>]
                          [--desktop=<dir>] [--packages=<dir>]

The medium is a boot disk like any other - an ESP and a production root - whose
root carries the system it installs in /usr/lib/giano/install:

  esp.img     the installed disk's ESP: the loader; EFI/GIANO/A with the
              kernel, INIT.ELF, their signature and ROOT, which names
              system.img's UUID; and the boot-control record, system A on trial
              until it has come up once;
  system.img  system slot A: a production root, ext4, whose manifest mounts
              that ESP at /boot/efi and the data volume (LABEL=giano-data,
              which the installer makes) at /home.

Both are listed in MANIFEST beside them, signed with the build's key: the
installer writes nothing until giano-verify has found them as signed. The system
has a list of its own files in /usr/lib/giano/MANIFEST, /etc left out. The key is
the build directory's own unless --key names it.

The installer (/usr/bin/giano-install, every root has it) writes the GPT from
/usr/lib/giano/disk-layout and copies the two images into partitions 1 and 2.
The medium starts the guided installation, giano-setup, which asks and then runs
giano-install. --auto makes the medium's only service `giano-install auto`, so it installs
onto the first disk it is not using and stops: what the VirtualBox test boots.
--auto=/usr/bin/giano-reinstall,/dev/vdb runs that instead.

--desktop=<dir> puts in the installed system what scripts/dev/desktop-build.sh left in
<dir>, and --packages=<dir> what make-root-tree.py's own option does: Xfce. The medium
itself has neither, since the installation is text. With Xfce its payload says so in
`session`, and giano-setup asks whether the system starts the desktop or the shell.

system.img is sized to what it holds, not to the slot: the slot is larger, and
the filesystem says how much of it is its own. Growing it is resize2fs's,
which the guest does not have yet.
"""

import importlib.util
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
ESP_MB = 32
DESKTOP = "xfce-wayland"        # the session an installation offers, if the system has it
SIGNER = os.path.join(HERE, "..", "tools", "boot-sign.py")


def load(name, file):
    spec = importlib.util.spec_from_file_location(name, os.path.join(HERE, file))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def run(*argv):
    subprocess.run(list(argv), check=True, stdout=subprocess.DEVNULL)


def first_record():
    """EFI/GIANO/BOOTCTL of a new disk, in kernel/io/bootctl.c's format: the first
    of two copies, sequence 1, system A on trial with three tries, B empty."""
    body = b"GIANOBC\0" + bytes([1, 0, 1, 3, 0, 0, 0, 0]) + struct.pack("<I", 1)
    body += bytes(508 - len(body))
    return body + struct.pack("<I", zlib.crc32(body)) + bytes(512)


def tree_mb(path):
    total = 0
    for d, _, names in os.walk(path):
        for n in names:
            p = os.path.join(d, n)
            if not os.path.islink(p):
                total += (os.path.getsize(p) + 4095) // 4096 * 4096
    return total // (1024 * 1024)


def signing_key(efi_root, argv):
    key = os.path.join(efi_root, "..", "..", "boot-signing-key.pem")
    for a in argv:
        if a.startswith("--key="):
            key = a[6:]
    if not os.path.exists(key):
        raise SystemExit("no signing key at %s: --key=<file.pem>" % key)
    return key


def desktop_of(argv):
    """--desktop and --packages as make-root-tree.py takes them, or nothing at all."""
    return [a for a in argv if a.startswith(("--desktop=", "--packages="))]


def build_system(efi_root, work, key, desktop=()):
    """An installed disk's ESP and its system, as images in work."""
    disk = load("make_boot_disk", "make-boot-disk.py")
    py = sys.executable
    esp_tree = os.path.join(work, "esp-tree")
    run(py, os.path.join(HERE, "make-root-tree.py"), "--esp", "--slot-a", efi_root, esp_tree)
    with open(os.path.join(esp_tree, "EFI", "GIANO", "BOOTCTL"), "wb") as f:
        f.write(first_record())
    esp = os.path.join(work, "esp.img")
    run(py, os.path.join(HERE, "make_esp_image.py"), esp_tree, esp, str(ESP_MB))
    sys_tree = os.path.join(work, "system")
    run(py, os.path.join(HERE, "make-root-tree.py"), efi_root, sys_tree, "--production", *desktop)
    disk.write_manifest(esp, sys_tree)
    with open(os.path.join(sys_tree, "etc", "giano", "mounts"), "a", newline="\n") as f:
        f.write("LABEL=giano-data /home      ext4      rw                               required\n")
    # /etc as it comes: giano-update carries over what is no longer like it.
    shutil.copytree(os.path.join(sys_tree, "etc"), os.path.join(sys_tree, "usr", "lib", "giano", "etc"), symlinks=True)
    run(py, SIGNER, "tree", key, sys_tree, "usr/lib/giano/MANIFEST", "etc", "home", "root", "var", "tmp", "run")
    system = os.path.join(work, "system.img")
    with open(system, "wb") as f:
        f.truncate((tree_mb(sys_tree) * 3 // 2 + 64) * 1024 * 1024)
    run(shutil.which("mkfs.ext4"), "-q", "-F", "-L", "giano-a", "-b", "4096", "-O", "casefold",
        "-d", sys_tree, system)
    disk.owned_by_root(system, sys_tree)
    disk.casefolded(system)
    disk.name_root(esp, system, "EFI/GIANO/A")
    disk.root_format(system)
    return esp, system


def main(argv):
    args = [a for a in argv if not a.startswith("--")]
    if len(args) != 2:
        print(__doc__.strip().splitlines()[2].strip())
        return 2
    efi_root, out = args
    auto = ""
    for a in argv:
        if a == "--auto":
            auto = "/usr/bin/giano-install,auto"
        elif a.startswith("--auto="):
            auto = a[7:]
    key = signing_key(efi_root, argv)
    disk = load("make_boot_disk", "make-boot-disk.py")
    py = sys.executable
    work = tempfile.mkdtemp(prefix="vibeos-install-")
    try:
        esp, system = build_system(efi_root, work, key, desktop_of(argv))

        # The medium: a production root that carries both, and its own ESP.
        live_tree = os.path.join(work, "live")
        run(py, os.path.join(HERE, "make-root-tree.py"), efi_root, live_tree, "--production")
        payload = os.path.join(live_tree, "usr", "lib", "giano", "install")
        os.makedirs(payload, exist_ok=True)
        shutil.copyfile(esp, os.path.join(payload, "esp.img"))
        shutil.copyfile(system, os.path.join(payload, "system.img"))
        if os.path.exists(os.path.join(work, "system", "usr", "share", "wayland-sessions", DESKTOP + ".desktop")):
            with open(os.path.join(payload, "session"), "w", newline="\n") as f:
                f.write(DESKTOP + "\n")
        run(py, SIGNER, "tree", key, payload, "MANIFEST")
        if not auto:
            with open(os.path.join(live_tree, "etc", "giano", "services"), "w", newline="\n") as f:
                f.write("# The install medium's only service: the guided installation, again and\n"
                        "# again until one is done (make-install-image.py)\n"
                        "setup /usr/bin/giano-setup 8 2\n")
        if auto:
            with open(os.path.join(live_tree, "etc", "giano", "services"), "w", newline="\n") as f:
                f.write("# The install medium's only service (make-install-image.py --auto)\n"
                        "install %s 0 1 %s\n" % tuple(auto.split(",")))
        live_esp = os.path.join(work, "live-esp.img")
        # The medium has one system, in EFI/BOOT.
        live_esp_tree = os.path.join(work, "live-esp-tree")
        run(py, os.path.join(HERE, "make-root-tree.py"), "--esp", efi_root, live_esp_tree)
        run(py, os.path.join(HERE, "make_esp_image.py"), live_esp_tree, live_esp, str(ESP_MB))
        rc = disk.make(live_esp, live_tree, out, tree_mb(live_tree) * 5 // 4 + 64)
        if rc != 0:
            return rc
        print("install-image=ok system_mb=%d" % (os.path.getsize(system) // (1024 * 1024)))
        return 0
    finally:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
