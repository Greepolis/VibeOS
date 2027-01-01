#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""giano-update on an installed disk, and the power cut at its writes.

    update-boot-test.py <build-dir> [--keep=<directory>]

(docs/filesystems/hierarchy/f4.md step 6.) A disk is installed in QEMU, a file
of its own is changed on it, and system A updates system B while QEMU's
blklogwrites keeps every write in order. Then:

- the updated disk starts B, with what was the machine's own still there;
- after every write to the ESP, and after whole stretches of the others, what the
  loader would start is looked at with the host's tools: a system whose kernel,
  INIT.ELF and root are all there, the old one or the new one;
- the same with only what had been flushed when the record was written, since a
  disk may keep the last write and lose the ones before it;
- some of those disks are booted, to login.

An update that is not as signed is refused before anything is written, and so is
the one already running. From B the machine goes back to A when told to, and by
itself when B never says it works.

Needs mtools, e2fsprogs, OVMF. Logs in <build-dir>/update-boot-*.log.
"""

import concurrent.futures
import hashlib
import importlib.util
import os
import shutil
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
MB = 1024 * 1024
ESP = (1 * MB, 65 * MB)
SLOT = (65 * MB, 833 * MB)          # where A and B begin, scripts/disk-layout.txt's
DATA = 1601 * MB
NAMES = ("GIANOKR.ELF", "INIT.ELF", "GIANO.SIG", "ROOT")
SCRIPT = "sh /bin/sh 0 0 /home/try.sh\n"
MARK = "this machine's own\n"

_spec = importlib.util.spec_from_file_location("install_boot", os.path.join(HERE, "install-boot-test.py"))
inst = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(inst)
slot, Failed = inst.slot, inst.Failed
GOOD, TRIAL, EMPTY = slot.GOOD, slot.TRIAL, slot.EMPTY


def debugfs(image, *commands, write=False):
    r = subprocess.run(["debugfs"] + (["-w"] if write else []) + ["-f", "-", image], capture_output=True, text=True,
                       input="".join(c + "\n" for c in commands))
    return r.stdout


def writes(log):
    """Each write of a dm-log-writes log: (sector, bytes, whether it is a flush)."""
    with open(log, "rb") as f:
        magic, version, _, size = struct.unpack("<QQQI", f.read(28))
        if magic != 0x6A736677736872 or version != 1:
            raise Failed("QEMU's log of the writes is not one")
        at, end = size, os.path.getsize(log)
        while at + size <= end:
            f.seek(at)
            sector, count, flags, _ = struct.unpack("<QQQQ", f.read(32))
            f.seek(at + size)
            data = b"" if flags & 4 else f.read(count * size)
            if not flags & 4 and len(data) < count * size:
                return
            at += size + len(data)
            yield sector * size, data, bool(flags & 1)


def uuid_at(disk, at):
    with open(disk, "rb") as f:
        f.seek(at + 1024 + 0x68)
        return f.read(16).hex()


def whole(disk, systems):
    """The system the loader starts on this disk, or why there is none. `systems` is
    what each slot has to be: its four files by hash and its root's UUID."""
    r = slot.newest(inst.mtool("mtype", disk, inst.RECORD))
    if not r:
        return "no record"
    active, state = r[0], (r[1], r[3])
    if state[active] not in (GOOD, TRIAL):
        return "the record starts a system that is %d" % state[active]
    want_files, want_uuid = systems[active]
    for n in NAMES:
        try:
            data = inst.mtool("mtype", disk, "::/EFI/GIANO/%s/%s" % ("AB"[active], n))
        except subprocess.CalledProcessError:
            data = b""      # not there
        if hashlib.sha256(data).digest() != want_files[n]:
            return "%s of system %s is not whole" % (n, "AB"[active])
    if uuid_at(disk, SLOT[active]) != want_uuid:
        return "system %s has no root" % "AB"[active]
    return active


def files_of(read):
    return {n: hashlib.sha256(read(n)).digest() for n in NAMES}


def update(build, disk, log, variables):
    out = os.path.join(build, "update-boot-update.log")
    if os.path.exists(out):
        os.remove(out)
    open(log, "wb").close()
    argv = ["qemu-system-x86_64", "-accel", "tcg", "-machine", "q35", "-smp", "4", "-m", "1024M", "-display", "none",
            "-no-reboot", "-net", "none", "-serial", "file:" + out,
            "-drive", "if=pflash,format=raw,readonly=on,file=" + slot.CODE,
            "-drive", "if=pflash,format=raw,file=" + variables,
            "-blockdev", "driver=raw,node-name=disk,file.driver=file,file.filename=" + disk,
            "-blockdev", "driver=raw,node-name=log,file.driver=file,file.filename=" + log,
            "-blockdev", "driver=blklogwrites,node-name=logged,file=disk,log=log",
            "-device", "virtio-blk-pci,drive=logged"]
    return inst.watch(argv, "update", out, ("SCRIPT END",), 400, 3)


def test(build, tmp, keep):
    efi_root = os.path.join(build, "artifacts", "efi_root")
    medium, disk = os.path.join(tmp, "medium.img"), os.path.join(tmp, "disk.img")
    variables, new = os.path.join(tmp, "vars.fd"), os.path.join(tmp, "update")
    shutil.copy(slot.VARS, variables)
    for argv in (("make-install-image.py", efi_root, medium, "--auto"), ("make-update.py", efi_root, new)):
        subprocess.run([sys.executable, os.path.join(ROOT, "scripts", argv[0]), *argv[1:]], check=True)
    with open(disk, "wb") as f:
        f.truncate(inst.DISK_MB * MB)
    inst.boot(build, "update-install", [medium, disk], variables, "INSTALL done", 600)
    os.unlink(medium)

    # A works; the update is in /home; and the machine has files of its own.
    inst.put(disk, tmp, "BOOTCTL", slot.copy_of(50, 0, GOOD, 0, EMPTY, 0) + bytes(512))
    mark = os.path.join(tmp, "mark")
    with open(mark, "w") as f:
        f.write(MARK)
    data = "%s?offset=%d" % (disk, DATA)
    debugfs(data, "mkdir /new", *("write %s/%s /new/%s" % (new, n, n) for n in os.listdir(new)), write=True)
    a = "%s?offset=%d" % (disk, SLOT[0])
    debugfs(a, "mkdir /etc/mine", "sif /etc/mine mode 040750", "write %s /etc/mine/file" % mark,
            "sif /etc/mine/file mode 0100640", "sif /etc/mine/file uid 7", "write %s /root/note" % mark,
            "rm /etc/localtime", "symlink /etc/localtime /usr/share/zoneinfo/Asia/Tokyo", write=True)
    inst.services(disk, tmp, SCRIPT)
    # What must not be possible, first: the system in use takes no writer, and an
    # update with one file changed is not begun.
    script = os.path.join(tmp, "try.sh")
    with open(script, "w") as f:
        f.write("for p in /dev/vda /dev/vda1 /dev/vda2 /dev/vda4; do ( : >> $p ) 2>/dev/null && echo TOOK $p; done\n"
                "echo TRIED\n"
                "mkdir /home/bad; cp /home/new/[A-Z]* /home/bad; ln -s /home/new/system.img /home/bad/system.img\n"
                "echo >> /home/bad/ROOT; giano-update /home/bad; giano-bootctl status\n"
                "giano-update /home/new\necho SCRIPT END\n")
    debugfs(data, "write %s /try.sh" % script, write=True)

    systems = [(files_of(lambda n: inst.mtool("mtype", disk, "::/EFI/GIANO/A/" + n)), uuid_at(disk, SLOT[0])), None]

    def from_update(n):
        with open(os.path.join(new, n), "rb") as f:
            return f.read()
    systems[1] = (files_of(from_update), uuid_at(os.path.join(new, "system.img"), 0))
    before, log = os.path.join(tmp, "before.img"), os.path.join(tmp, "writes.log")
    subprocess.run(["cp", "--sparse=always", disk, before], check=True)
    text = update(build, disk, log, variables)
    if "UPDATE done slot=B" not in text:
        raise Failed("the update did not finish")
    if "TRIED" not in text or "TOOK" in text:
        raise Failed("a partition in use took a writer")
    refused = text.find("UPDATE failed=not_as_signed")
    if refused < 0 or not refused < text.find("UPDATE signed=ok") or text.count("UPDATE begun") != 1:
        raise Failed("an update that is not as signed was not refused")
    inst.expect_record(disk, (1, GOOD, 0, TRIAL, 3), "updated")

    # The update has everything that was the machine's, and it as it was.
    b = "%s?offset=%d" % (disk, SLOT[1])
    for path, want in (("/etc/mine", "Mode:  0750"), ("/etc/mine/file", "Mode:  0640"), ("/etc/mine/file", "User:     7"),
                       ("/root/note", "Mode:"), ("/etc/localtime", '"/usr/share/zoneinfo/Asia/Tokyo"')):
        if want not in debugfs(b, "stat " + path):
            raise Failed("%s was not carried over as it was" % path)
    if "/home/try.sh" not in debugfs(b, "cat /etc/giano/services") or MARK not in debugfs(b, "cat /etc/mine/file"):
        raise Failed("a file of /etc that was changed was not carried over")

    # Every state the disk was in.
    cut = os.path.join(tmp, "cut.img")
    subprocess.run(["cp", "--sparse=always", before, cut], check=True)
    looked, flushed, pending, first_b, picks = 0, 0, [], None, []
    entries = list(writes(log))
    if len(entries) < 100:
        raise Failed("QEMU logged %d writes of an update" % len(entries))
    esp_writes = [i for i, (at, d, _) in enumerate(entries) if d and ESP[0] <= at < ESP[1]]
    system = [i for i, (at, d, _) in enumerate(entries) if d and at >= SLOT[1] and at < DATA]
    if not esp_writes or not system:
        raise Failed("the log has no write to the ESP, or none to system B")
    # What was on the disk for certain, for the cut that loses the rest.
    safe = os.path.join(tmp, "safe.img")
    subprocess.run(["cp", "--sparse=always", before, safe], check=True)
    look_at = set(esp_writes) | set(system[::200])
    images = {}
    with open(cut, "r+b") as f, open(safe, "r+b") as s:
        for i, (at, d, flush) in enumerate(entries):
            if flush:
                for p_at, p in pending:
                    s.seek(p_at)
                    s.write(p)
                s.flush()
                pending, flushed = [], flushed + 1
            if not d:
                continue
            f.seek(at)
            f.write(d)
            pending.append((at, d))
            if i not in look_at:
                continue
            f.flush()
            got = whole(cut, systems)
            looked += 1
            if got not in (0, 1):
                raise Failed("cut after write %d of %d: %s" % (i, len(entries), got))
            if got == 0 and first_b is not None:
                raise Failed("cut after write %d: system A again" % i)
            if got == 1 and first_b is None:
                first_b = i
                if any(SLOT[1] <= p_at < DATA for p_at, _ in pending):
                    raise Failed("the record was written before system B was flushed")
                # This write alone, on top of what had been flushed.
                s.flush()
                s.seek(at)
                old = s.read(len(d))
                s.seek(at)
                s.write(d)
                s.flush()
                if whole(safe, systems) != 1:
                    raise Failed("the record was written before what it names was flushed")
                images["flushed"] = os.path.join(tmp, "boot-flushed.img")
                subprocess.run(["cp", "--sparse=always", safe, images["flushed"]], check=True)
                s.seek(at)
                s.write(old)
            picks.append(i)
    if first_b is None:
        raise Failed("no write made system B the one that starts")
    print("cuts=%d writes=%d flushes=%d switched_at=%d" % (looked, len(entries), flushed, first_b), flush=True)

    # And some of them, to login.
    wanted = {"begun": esp_writes[2], "files": esp_writes[len(esp_writes) // 2], "system": system[len(system) // 2],
              "last_of_a": max(i for i in picks if i < first_b)}
    subprocess.run(["cp", "--sparse=always", before, cut], check=True)
    with open(cut, "r+b") as f:
        for i, (at, d, _) in enumerate(entries):
            f.seek(at)
            f.write(d)
            for name in [n for n in wanted if wanted[n] == i]:
                f.flush()
                images[name] = os.path.join(tmp, "boot-%s.img" % name)
                subprocess.run(["cp", "--sparse=always", cut, images[name]], check=True)
    images["updated"] = disk

    def start(name):
        system_of = 1 if name in ("flushed", "updated") else 0
        # Its own services back: the update must not run again.
        for i in (0, 1):
            if i == system_of:
                put_services(images[name], tmp, i, name)
        v = os.path.join(tmp, name + ".fd")
        shutil.copy(slot.VARS, v)
        said = inst.boot(build, "update-" + name, [images[name]], v, "EXEC] /usr/bin/login", 300, linger=30)
        want = "SLOT start=b state=trial tries_left=2" if system_of else "SLOT start=a state=good"
        if want not in said or "ROOT by=uuid result=found" not in said:
            raise Failed("%s: did not start %r" % (name, want))
        inst.expect_record(images[name], (1, GOOD, 0, GOOD, 0) if system_of else (0, GOOD, 0, EMPTY, 0), name)

    with concurrent.futures.ThreadPoolExecutor(3) as pool:
        for r in [pool.submit(start, n) for n in images]:
            r.result()
    go_back(build, tmp, disk, data)
    if keep:
        shutil.copy(disk, keep)


def go_back(build, tmp, disk, data):
    """From B, which works, to A: when told to, and when B never says it works."""
    variables = os.path.join(tmp, "back.fd")
    shutil.copy(slot.VARS, variables)
    script = os.path.join(tmp, "back.sh")
    with open(script, "w") as f:
        f.write("giano-update /home/new\ngiano-bootctl back\necho SCRIPT END\n")
    subprocess.run(["e2fsck", "-fy", data], capture_output=True)
    debugfs(data, "rm /try.sh", "write %s /try.sh" % script, write=True)
    put_services(disk, tmp, 1, "back", SCRIPT)
    said = inst.boot(build, "update-back", [disk], variables, "SCRIPT END", 300, linger=3)
    if "UPDATE failed=already_running" not in said:
        raise Failed("the running system was taken for an update")
    inst.expect_record(disk, (0, GOOD, 0, GOOD, 0), "told to go back")
    # B again, on its last try, and it says nothing.
    inst.put(disk, tmp, "BOOTCTL", slot.copy_of(90, 1, GOOD, 0, TRIAL, 1) + bytes(512))
    put_services(disk, tmp, 1, "silent", "login /usr/bin/login 8 2\n")
    put_services(disk, tmp, 0, "after")
    for step, want in (("silent", "SLOT start=b state=trial tries_left=0"), ("after", "SLOT start=a state=good")):
        said = inst.boot(build, "update-" + step, [disk], variables, "EXEC] /usr/bin/login", 300, linger=3)
        if want not in said:
            raise Failed("%s: did not start %r" % (step, want))


def put_services(disk, tmp, which, name, text=None):
    root = "%s?offset=%d" % (disk, SLOT[which])
    subprocess.run(["e2fsck", "-fy", root], capture_output=True)
    p = os.path.join(tmp, "services-" + name)
    with open(p, "w") as f:
        f.write(text or inst.production_services())
    debugfs(root, "rm /etc/giano/services", "write %s /etc/giano/services" % p, write=True)


def main():
    if len(sys.argv) < 2:
        print(__doc__.strip().splitlines()[2].strip())
        return 2
    keep = [a[7:] for a in sys.argv[2:] if a.startswith("--keep=")]
    with tempfile.TemporaryDirectory(prefix="giano-update-") as tmp:
        try:
            test(sys.argv[1], tmp, keep[0] if keep else None)
        except (Failed, OSError, subprocess.SubprocessError) as e:
            print("update-boot=FAIL %s" % e)
            return 1
    print("update-boot=ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
