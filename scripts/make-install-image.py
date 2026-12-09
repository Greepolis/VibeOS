#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""An install medium (docs/filesystems/hierarchy/f4.md step 2).

    make-install-image.py <efi_root> <out.img> [--auto]

The medium is a boot disk like any other - an ESP and a production root - whose
root carries the system it installs in /usr/lib/vibeos/install:

  esp.img     the installed disk's ESP: the loader, the kernel, INIT.ELF, and
              EFI/VIBEOS/ROOT naming system.img's UUID;
  system.img  system slot A: a production root, ext4, whose manifest mounts
              that ESP at /boot/efi and the data volume (LABEL=vibeos-data,
              which the installer makes) at /home.

The installer (/usr/bin/vibeos-install, every root has it) writes the GPT from
/usr/lib/vibeos/disk-layout and copies the two images into partitions 1 and 2.
--auto makes the medium's only service `vibeos-install auto`, so it installs
onto the first disk it is not using and stops: what the VirtualBox test boots.

system.img is sized to what it holds, not to the slot: the slot is larger, and
the filesystem says how much of it is its own. Growing it is resize2fs's,
which the guest does not have yet.
"""

import importlib.util
import os
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ESP_MB = 32


def load(name, file):
    spec = importlib.util.spec_from_file_location(name, os.path.join(HERE, file))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def run(*argv):
    subprocess.run(list(argv), check=True, stdout=subprocess.DEVNULL)


def tree_mb(path):
    total = 0
    for d, _, names in os.walk(path):
        for n in names:
            p = os.path.join(d, n)
            if not os.path.islink(p):
                total += (os.path.getsize(p) + 4095) // 4096 * 4096
    return total // (1024 * 1024)


def main(argv):
    args = [a for a in argv if not a.startswith("--")]
    if len(args) != 2:
        print(__doc__.strip().splitlines()[2].strip())
        return 2
    efi_root, out = args
    auto = "--auto" in argv
    disk = load("make_boot_disk", "make-boot-disk.py")
    py = sys.executable
    work = tempfile.mkdtemp(prefix="vibeos-install-")
    try:
        # The installed system: its ESP and its root, slot A.
        esp_tree = os.path.join(work, "esp-tree")
        run(py, os.path.join(HERE, "make-root-tree.py"), "--esp", efi_root, esp_tree)
        esp = os.path.join(work, "esp.img")
        run(py, os.path.join(HERE, "make_esp_image.py"), esp_tree, esp, str(ESP_MB))
        sys_tree = os.path.join(work, "system")
        run(py, os.path.join(HERE, "make-root-tree.py"), efi_root, sys_tree, "--production")
        disk.write_manifest(esp, sys_tree)
        with open(os.path.join(sys_tree, "etc", "vibeos", "mounts"), "a", newline="\n") as f:
            f.write("LABEL=vibeos-data /home      ext4      rw                               required\n")
        system = os.path.join(work, "system.img")
        with open(system, "wb") as f:
            f.truncate((tree_mb(sys_tree) * 3 // 2 + 64) * 1024 * 1024)
        run(shutil.which("mkfs.ext4"), "-q", "-F", "-L", "vibeos-a", "-b", "4096", "-O", "casefold",
            "-d", sys_tree, system)
        disk.owned_by_root(system, sys_tree)
        disk.casefolded(system)
        disk.name_root(esp, system)
        disk.root_format(system)

        # The medium: a production root that carries both, and its own ESP.
        live_tree = os.path.join(work, "live")
        run(py, os.path.join(HERE, "make-root-tree.py"), efi_root, live_tree, "--production")
        payload = os.path.join(live_tree, "usr", "lib", "vibeos", "install")
        os.makedirs(payload, exist_ok=True)
        shutil.copyfile(esp, os.path.join(payload, "esp.img"))
        shutil.copyfile(system, os.path.join(payload, "system.img"))
        if auto:
            with open(os.path.join(live_tree, "etc", "vibeos", "services"), "w", newline="\n") as f:
                f.write("# The install medium's only service (make-install-image.py --auto)\n"
                        "install /usr/bin/vibeos-install 0 1 auto\n")
        live_esp = os.path.join(work, "live-esp.img")
        run(py, os.path.join(HERE, "make_esp_image.py"), esp_tree, live_esp, str(ESP_MB))
        rc = disk.make(live_esp, live_tree, out, tree_mb(live_tree) * 5 // 4 + 64)
        if rc != 0:
            return rc
        print("install-image=ok system_mb=%d" % (os.path.getsize(system) // (1024 * 1024)))
        return 0
    finally:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
