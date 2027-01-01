#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The install medium puts a system back and leaves the data alone.

    reinstall-boot-test.py <build-dir>

(docs/filesystems/hierarchy/f4.md step 7.) A disk is installed in QEMU and given
a user and a file in /home; then its loader is wiped and its system's programs
are deleted. giano-reinstall runs from the medium and the power goes in the
middle; it runs again. The disk starts, the user is there, and the data volume
is the same, byte for byte. About six minutes; logs in
<build-dir>/install-boot-reinstall*.log.
"""

import hashlib
import importlib.util
import os
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
MB = 1024 * 1024
SLOT_A, DATA = 65 * MB, 1601 * MB       # scripts/disk-layout.txt

_spec = importlib.util.spec_from_file_location("install_boot", os.path.join(HERE, "install-boot-test.py"))
inst = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(inst)
slot, Failed = inst.slot, inst.Failed
ZONE = "/usr/share/zoneinfo/Asia/Tokyo"
USER = "anna:x:1000:1000::/home/anna:/usr/bin/vsh\n"


def debugfs(image, *commands):
    return subprocess.run(["debugfs", "-w", "-f", "-", image], capture_output=True, text=True,
                          input="".join(c + "\n" for c in commands)).stdout


def data_hash(disk):
    h = hashlib.sha256()
    with open(disk, "rb") as f:
        f.seek(DATA)
        for block in iter(lambda: f.read(4 * MB), b""):
            h.update(block)
    return h.hexdigest()


def medium(build, tmp, name, auto):
    out = os.path.join(tmp, name)
    subprocess.run([sys.executable, os.path.join(ROOT, "scripts", "make-install-image.py"),
                    os.path.join(build, "artifacts", "efi_root"), out, auto], check=True)
    return out


def test(build, tmp):
    disk, variables = os.path.join(tmp, "disk.img"), os.path.join(tmp, "vars.fd")
    system, data = "%s?offset=%d" % (disk, SLOT_A), "%s?offset=%d" % (disk, DATA)
    shutil.copy(slot.VARS, variables)
    with open(disk, "wb") as f:
        f.truncate(inst.DISK_MB * MB)
    live = medium(build, tmp, "medium.img", "--auto")
    inst.boot(build, "reinstall-first", [live, disk], variables, "INSTALL done", 600)

    # A user, a file of theirs, and a change that is not kept.
    was = debugfs(system, "cat /etc/passwd")
    passwd = "".join(x + "\n" for x in was.splitlines() if x.startswith("root:")) + USER
    for name, text in (("passwd", passwd), ("hers", "a letter\n"), ("hostname", "studio-1\n"),
                       ("session", "text\n"), ("vconsole.conf", "KEYMAP=us\n")):
        with open(os.path.join(tmp, name), "w") as f:
            f.write(text)
    debugfs(system, "rm /etc/passwd", "write %s/passwd /etc/passwd" % tmp, "write %s/hers /etc/hers" % tmp)
    debugfs(system, "rm /etc/hostname", "write %s/hostname /etc/hostname" % tmp,
            "write %s/session /etc/giano/session" % tmp)
    debugfs(system, "rm /etc/vconsole.conf", "write %s/vconsole.conf /etc/vconsole.conf" % tmp,
            "rm /etc/localtime", "symlink /etc/localtime " + ZONE)
    debugfs(data, "mkdir /anna", "write %s/hers /anna/letter" % tmp)
    # No loader, and no init.
    debugfs(system, "rm /usr/bin/init", "rm /usr/bin/busybox")
    with open(disk, "r+b") as f:
        f.seek(MB)
        f.write(bytes(MB))
    before = data_hash(disk)

    live = medium(build, tmp, "medium.img", "--auto=/usr/bin/giano-reinstall,/dev/vdb")
    said = inst.boot(build, "reinstall-cut", [live, disk], variables, "REINSTALL progress 48", 400)
    if "accounts_from=2" not in said or "REINSTALL system=ok" in said:
        raise Failed("the power did not go where it should have")
    said = inst.boot(build, "reinstall-again", [live, disk], variables, "REINSTALL done", 400)
    if "accounts_from=aside" not in said or "accounts=ok" not in said:
        raise Failed("the accounts did not outlive the power cut")
    os.unlink(live)
    if data_hash(disk) != before:
        raise Failed("the data volume was written to")
    if debugfs(system, "cat /etc/passwd").find(USER) < 0 or "a letter" in debugfs(system, "cat /etc/hers"):
        raise Failed("the new system does not have the accounts, or has more than them")
    if "studio-1" not in debugfs(system, "cat /etc/hostname"):
        raise Failed("the computer lost its name")
    if "text" not in debugfs(system, "cat /etc/giano/session").splitlines():
        raise Failed("the choice between desktop and text was lost")
    if "KEYMAP=us" not in debugfs(system, "cat /etc/vconsole.conf"):
        raise Failed("the keyboard's layout was lost")
    if '"%s"' % ZONE not in debugfs(system, "stat /etc/localtime"):
        raise Failed("the time zone was lost")
    if "Mode:  0600" not in debugfs(system, "stat /etc/shadow") or "Mode:  0644" not in debugfs(system, "stat /etc/passwd"):
        raise Failed("the accounts' files have other modes")
    inst.expect_record(disk, (0, slot.TRIAL, 3, slot.EMPTY, 0), "reinstalled")

    shutil.copy(slot.VARS, variables)
    said = inst.boot(build, "reinstall-boot", [disk], variables, "EXEC] /usr/bin/login", 300, linger=30)
    if "ROOT by=uuid result=found" not in said or "MOUNT_REQUIRED_FAILED" in said:
        raise Failed("the disk did not start with its data")
    inst.expect_record(disk, (0, slot.GOOD, 0, slot.EMPTY, 0), "started")
    if "a letter" not in debugfs(data, "cat /anna/letter"):
        raise Failed("the user's file is gone")


def main():
    if len(sys.argv) != 2:
        print(__doc__.strip().splitlines()[2].strip())
        return 2
    with tempfile.TemporaryDirectory(prefix="giano-reinstall-") as tmp:
        try:
            test(os.path.abspath(sys.argv[1]), tmp)
        except (Failed, OSError, subprocess.SubprocessError) as e:
            print("reinstall-boot=FAIL %s" % e)
            return 1
    print("reinstall-boot=ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
