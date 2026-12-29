#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Two systems on one disk, and which one the loader starts (hierarchy F4 step 3).

    slot-boot-test.py <build dir> [case ...]

Boots the build's loader in OVMF from an ESP laid out as an installed disk's -
EFI/GIANO/A, EFI/GIANO/B and the record - and switches the machine off as soon
as the kernel has been handed over, which is what a system that never comes up
looks like to the next boot. What the host's own tests cannot say is whether a
real firmware's FAT driver writes the record where it is read from.

The record is read back with mtools and checked here against the format in
kernel/io/bootctl.c, by code that is not the code that wrote it.
"""

import concurrent.futures
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
CODE = "/usr/share/OVMF/OVMF_CODE_4M.fd"
VARS = "/usr/share/OVMF/OVMF_VARS_4M.fd"
LIMIT = 90
STARTED = "[BOOT] BL_HANDOFF_START"
EMPTY, TRIAL, GOOD, BAD = range(4)


def copy_of(seq, active, a, a_tries, b, b_tries):
    body = b"GIANOBC\0" + bytes([1, active, a, a_tries, b, b_tries, 0, 0]) + struct.pack("<I", seq)
    body += bytes(508 - len(body))
    return body + struct.pack("<I", zlib.crc32(body))


def newest(data):
    found = []
    for at in (0, 512):
        c = data[at:at + 512]
        if c[:8] == b"GIANOBC\0" and struct.unpack("<I", c[508:])[0] == zlib.crc32(c[:508]):
            found.append((struct.unpack("<I", c[16:20])[0], tuple(c[9:14])))
    return max(found)[1] if found else None


def spoil_elf(slot):
    with open(os.path.join(slot, "GIANOKR.ELF"), "r+b") as f:
        f.write(b"\0")


# name: (the record, what is done to slot B, what each boot must say, and the
# record after them: active, state and tries of a, state and tries of b)
CASES = {
    "never_comes_up": (copy_of(7, 1, GOOD, 0, TRIAL, 3) + bytes(512), None,
                       ["SLOT start=b state=trial tries_left=2", "SLOT start=b state=trial tries_left=1",
                        "SLOT start=b state=trial tries_left=0", "SLOT start=a state=good",
                        "SLOT start=a state=good"],
                       (0, GOOD, 0, BAD, 0)),
    "kernel_missing": (bytes(512) + copy_of(7, 1, GOOD, 0, TRIAL, 3),
                       lambda b: os.remove(os.path.join(b, "GIANOKR.ELF")),
                       ["SLOT fallback=a"], (1, GOOD, 0, TRIAL, 2)),
    "kernel_spoiled": (copy_of(7, 1, GOOD, 0, TRIAL, 3) + bytes(512), spoil_elf,
                       ["SLOT fallback=a"], (1, GOOD, 0, TRIAL, 2)),
    "init_missing": (copy_of(7, 1, GOOD, 0, TRIAL, 3) + bytes(512),
                     lambda b: os.remove(os.path.join(b, "INIT.ELF")),
                     ["SLOT fallback=a"], (1, GOOD, 0, TRIAL, 2)),
    "record_spoiled": (b"\xe7" * 1024, None, ["SLOT record=unreadable"], None),
}


def boot(img, variables, log):
    if os.path.exists(log):
        os.remove(log)
    qemu = subprocess.Popen([
        "qemu-system-x86_64", "-accel", "tcg", "-machine", "q35", "-m", "512M", "-display", "none",
        "-no-reboot", "-net", "none", "-serial", "file:" + log,
        "-drive", "if=pflash,format=raw,readonly=on,file=" + CODE,
        "-drive", "if=pflash,format=raw,file=" + variables,
        "-drive", "if=virtio,format=raw,file=" + img])
    text = ""
    end = time.time() + LIMIT
    try:
        while time.time() < end and qemu.poll() is None and STARTED not in text:
            time.sleep(0.3)
            if os.path.exists(log):
                with open(log, "rb") as f:
                    text = f.read().decode(errors="replace")
    finally:
        qemu.kill()
        qemu.wait()
    return text


def run(name, build):
    record, spoil, says, after = CASES[name]
    src = os.path.join(build, "artifacts", "efi_root", "EFI", "BOOT")
    tmp = tempfile.mkdtemp(prefix="giano-slot-")
    bad = []
    try:
        esp = os.path.join(tmp, "esp", "EFI")
        os.makedirs(os.path.join(esp, "BOOT"))
        shutil.copy(os.path.join(src, "BOOTX64.EFI"), os.path.join(esp, "BOOT"))
        for slot in "AB":
            os.makedirs(os.path.join(esp, "GIANO", slot))
            for n in ("GIANOKR.ELF", "INIT.ELF", "GIANO.SIG"):
                shutil.copy(os.path.join(src, n), os.path.join(esp, "GIANO", slot))
        if spoil:
            spoil(os.path.join(esp, "GIANO", "B"))
        with open(os.path.join(esp, "GIANO", "BOOTCTL"), "wb") as f:
            f.write(record)
        img = os.path.join(tmp, "esp.img")
        subprocess.run([sys.executable, os.path.join(ROOT, "scripts", "make_esp_image.py"),
                        os.path.join(tmp, "esp"), img, "64"], check=True, stdout=subprocess.DEVNULL)
        variables = os.path.join(tmp, "vars.fd")
        shutil.copy(VARS, variables)
        whole = ""
        for i, want in enumerate(says):
            text = boot(img, variables, os.path.join(tmp, "serial.log"))
            whole += "==== boot %d\n%s\n" % (i + 1, text)
            if STARTED not in text:
                bad.append("boot %d started nothing" % (i + 1))
            if want not in text:
                bad.append("boot %d did not say %r" % (i + 1, want))
        with open(os.path.join(build, "slot-boot-%s.log" % name), "w") as f:
            f.write(whole)
        got = subprocess.run(["mtype", "-i", img, "::/EFI/GIANO/BOOTCTL"], capture_output=True, check=True).stdout
        if len(got) != 1024 or newest(got) != after:
            bad.append("the record is %d bytes, %s, not %s" % (len(got), newest(got), after))
        r = subprocess.run([sys.executable, os.path.join(HERE, "fat-fsck.py"), img], capture_output=True, text=True)
        if r.returncode != 0:
            bad.append("the volume is not consistent: " + r.stdout.strip()[-200:])
        return name, bad
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def main():
    if len(sys.argv) < 2 or any(c not in CASES for c in sys.argv[2:]):
        print(__doc__.strip())
        return 2
    for need in (CODE, VARS):
        if not os.path.exists(need):
            print("slot-boot=SKIPPED missing=" + need)
            return 3
    names = sys.argv[2:] or list(CASES)
    failed = 0
    with concurrent.futures.ThreadPoolExecutor(max_workers=3) as pool:
        for name, bad in pool.map(lambda n: run(n, os.path.abspath(sys.argv[1])), names):
            print("%s: %s" % (name, "FAILED " + "; ".join(bad) if bad else "ok"), flush=True)
            failed += bool(bad)
    print("slot-boot=%s cases=%d" % ("FAIL" if failed else "ok", len(names)))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
