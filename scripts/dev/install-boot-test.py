#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""An installed disk that is given a system that does not work (hierarchy F4 step 3).

    install-boot-test.py <build dir>

In QEMU: an install medium installs onto a blank disk by itself; the disk boots
alone and, once its login has been up for a while, the system calls itself good.
Then this script plays the update that goes wrong: system B is A's kernel with a
root that is not there, on trial. The machine must try it three times and come
back on A, with nobody's help but the power button's.

Last, a system on trial whose root is right and whose login keeps dying: it runs,
and must not call itself good.

Every step reads the record off the disk with mtools and checks it with
slot-boot-test.py's reader, which shares no code with the writer. About two
minutes and a half; logs in <build dir>/install-boot-<step>.log.
"""

import importlib.util
import os
import shutil
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
ESP_AT = 1024 * 1024          # the first partition's start, scripts/disk-layout.txt's
ROOT_AT = 65 * 1024 * 1024    # and the second's, after an ESP of 64 MiB
DISK_MB = 3072
RECORD = "::/EFI/GIANO/BOOTCTL"

_spec = importlib.util.spec_from_file_location("slot_boot", os.path.join(HERE, "slot-boot-test.py"))
slot = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(slot)


class Failed(Exception):
    pass


def boot(build, step, disks, variables, until, limit, linger=0):
    """Until the serial log has `until`, and `linger` seconds more; then the power goes."""
    log = os.path.join(build, "install-boot-%s.log" % step)
    if os.path.exists(log):
        os.remove(log)
    argv = ["qemu-system-x86_64", "-accel", "tcg", "-machine", "q35", "-smp", "4", "-m", "1024M",
            "-display", "none", "-no-reboot", "-net", "none", "-serial", "file:" + log,
            "-drive", "if=pflash,format=raw,readonly=on,file=" + slot.CODE,
            "-drive", "if=pflash,format=raw,file=" + variables]
    for d in disks:
        argv += ["-drive", "if=virtio,format=raw,file=" + d]
    return watch(argv, step, log, (until,), limit, linger)


def production_services():
    spec = importlib.util.spec_from_file_location("make_root_tree", os.path.join(ROOT, "scripts", "make-root-tree.py"))
    tree = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(tree)
    return tree.PRODUCTION_SERVICES


def watch(argv, step, log, until, limit, linger):
    qemu = subprocess.Popen(argv)
    text, start = "", time.time()
    try:
        while not any(u in text for u in until):
            if time.time() - start > limit or qemu.poll() is not None or "PANIC" in text:
                raise Failed("%s: no %r after %d s; see %s" % (step, until, time.time() - start, log))
            time.sleep(0.5)
            if os.path.exists(log):
                with open(log, "rb") as f:
                    text = f.read().decode(errors="replace")
        time.sleep(linger)
    finally:
        qemu.kill()
        qemu.wait()
    print("%s: %d s" % (step, time.time() - start), flush=True)
    with open(log, "rb") as f:
        return f.read().decode(errors="replace")


def mtool(name, disk, *args, **kw):
    return subprocess.run([name, "-i", "%s@@%d" % (disk, ESP_AT), *args], check=True, capture_output=True, **kw).stdout


def expect_record(disk, want, when):
    got = slot.newest(mtool("mtype", disk, RECORD))
    if got != want:
        raise Failed("%s: the record says %s, not %s" % (when, got, want))


def put(disk, tmp, name, data):
    p = os.path.join(tmp, "put")
    with open(p, "wb") as f:
        f.write(data)
    mtool("mcopy", disk, "-o", p, "::/EFI/GIANO/" + name)


def services(disk, tmp, text):
    """Other services on system A's root, written by e2fsprogs. The machine was
    switched off with the volume mounted, so its journal is played back first."""
    root = "%s?offset=%d" % (disk, ROOT_AT)
    subprocess.run(["e2fsck", "-fy", root], capture_output=True)
    p = os.path.join(tmp, "services")
    with open(p, "w") as f:
        f.write(text)
    r = subprocess.run(["debugfs", "-w", "-f", "-", root], capture_output=True, text=True,
                       input="rm /etc/giano/services\nwrite %s /etc/giano/services\n" % p)
    back = subprocess.run(["debugfs", "-R", "cat /etc/giano/services", root], capture_output=True, text=True).stdout
    if back != text:
        raise Failed("could not write the services: %s" % r.stderr[-200:])


def spoil_payload(medium):
    """Changes one byte in the middle of the medium's system.img."""
    at = 33 * 1024 * 1024       # its root, after an ESP of 32 MiB
    root = "%s?offset=%d" % (medium, at)
    r = subprocess.run(["debugfs", "-R", "blocks /usr/lib/giano/install/system.img", root],
                       capture_output=True, text=True).stdout.split()
    r = [int(b) for b in r if b.isdigit() and int(b) != 0]      # it has holes
    if not r:
        raise Failed("could not find the system on the medium")
    with open(medium, "r+b") as f:
        f.seek(at + r[len(r) // 2] * 4096 + 100)
        b = f.read(1)
        f.seek(-1, 1)
        f.write(bytes([b[0] ^ 1]))


def test(build, tmp):
    E, T, G, B = slot.EMPTY, slot.TRIAL, slot.GOOD, slot.BAD
    medium, disk = os.path.join(tmp, "medium.img"), os.path.join(tmp, "disk.img")
    variables = os.path.join(tmp, "vars.fd")
    shutil.copy(slot.VARS, variables)
    subprocess.run([sys.executable, os.path.join(ROOT, "scripts", "make-install-image.py"),
                    os.path.join(build, "artifacts", "efi_root"), medium, "--auto"], check=True)
    with open(disk, "wb") as f:
        f.truncate(DISK_MB * 1024 * 1024)
    # One byte of the system on the medium: nothing may be written (F4 step 4).
    spoiled = os.path.join(tmp, "spoiled.img")
    shutil.copy(medium, spoiled)
    spoil_payload(spoiled)
    text = boot(build, "spoiled", [spoiled, disk], variables, "INSTALL failed=", 400)
    if "failed=medium:" not in text:
        raise Failed("a medium that is not as signed was installed from")
    with open(disk, "rb") as f:
        if any(f.read(4 << 20)):
            raise Failed("a medium that is not as signed wrote to the disk")
    # A filesystem on the whole disk is not a blank disk (M-305).
    subprocess.run(["mkfs.ext4", "-q", "-F", "-L", "mine", disk], check=True)
    text = boot(build, "taken", [medium, disk], variables, "INSTALL failed=", 400)
    if "failed=no_disk" not in text:
        raise Failed("installed by itself over somebody's filesystem")
    with open(disk, "wb") as f:
        f.truncate(DISK_MB * 1024 * 1024)

    text = boot(build, "install", [medium, disk], variables, "INSTALL done", 600)
    expect_record(disk, (0, T, 3, E, 0), "installed")

    shutil.copy(slot.VARS, variables)
    text = boot(build, "first", [disk], variables, "EXEC] /usr/bin/login", 240, linger=35)
    for want in ("SLOT start=a state=trial tries_left=2", "ROOT by=uuid result=found"):
        if want not in text:
            raise Failed("the installed disk's first boot did not say %r" % want)
    expect_record(disk, (0, G, 0, E, 0), "after a boot that came up")

    mtool("mmd", disk, "::/EFI/GIANO/B")
    for n in ("GIANOKR.ELF", "INIT.ELF", "GIANO.SIG"):
        put(disk, tmp, "B/" + n, mtool("mtype", disk, "::/EFI/GIANO/A/" + n))
    put(disk, tmp, "B/ROOT", b"UUID=00000000-0000-4000-8000-000000000000\n")
    put(disk, tmp, "BOOTCTL", slot.copy_of(50, 1, G, 0, T, 3) + bytes(512))
    for left in (2, 1, 0):
        text = boot(build, "broken-%d" % (3 - left), [disk], variables, "ROOT by=uuid result=", 240, linger=2)
        if "SLOT start=b state=trial tries_left=%d" % left not in text or \
                "ROOT by=uuid result=found" in text:
            raise Failed("the broken system's boot was not what it should be")
        expect_record(disk, (1, G, 0, T, left), "after the broken system's boot")
    text = boot(build, "back", [disk], variables, "EXEC] /usr/bin/login", 240)
    if "SLOT start=a state=good" not in text or "ROOT by=uuid result=found" not in text:
        raise Failed("the machine did not come back on the system that works")
    expect_record(disk, (0, G, 0, B, 0), "back")
    with open(os.path.join(build, "install-boot-first.log"), errors="replace") as f:
        if "ext4: read-only" in f.read():
            raise Failed("the installed system cannot write to a volume of its own")

    services(disk, tmp, "false /usr/bin/false 1 2\nboot-good /usr/bin/giano-bootctl 0 3 good\n")
    put(disk, tmp, "BOOTCTL", slot.copy_of(90, 0, T, 3, B, 0) + bytes(512))
    boot(build, "sick", [disk], variables, "NATIVE_INIT_NOT_SETTLED", 240, linger=15)
    expect_record(disk, (0, T, 2, B, 0), "a login that keeps dying")


def main():
    if len(sys.argv) != 2:
        print(__doc__.strip())
        return 2
    for need in (slot.CODE, slot.VARS):
        if not os.path.exists(need):
            print("install-boot=SKIPPED missing=" + need)
            return 3
    build = os.path.abspath(sys.argv[1])
    tmp = tempfile.mkdtemp(prefix="giano-install-")
    try:
        test(build, tmp)
    except (Failed, subprocess.CalledProcessError) as e:
        print("install-boot=FAIL %s" % e)
        return 1
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    print("install-boot=ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
