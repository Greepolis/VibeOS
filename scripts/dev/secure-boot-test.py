#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The chain of trust under a firmware that enforces it (#168).

    secure-boot-test.py <build dir> [case ...]

Boots the build's loader in OVMF with Secure Boot on and the keys Debian's
ovmf package enrols for testing (PkKek-1-snakeoil: published, so a test key and
nothing else), once as built and once for each thing somebody with the disk in
hand would change. Every case but the first must stop before the kernel runs.
Each boot ends as soon as the loader has decided, or after the time below.
"""

import concurrent.futures
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
CODE = "/usr/share/OVMF/OVMF_CODE_4M.secboot.fd"
VARS = "/usr/share/OVMF/OVMF_VARS_4M.snakeoil.fd"
KEY = "/usr/share/ovmf/PkKek-1-snakeoil.key"
CERT = "/usr/share/ovmf/PkKek-1-snakeoil.pem"
LIMIT = 150

STARTED = "[BOOT] BL_HANDOFF_START"
ON = "SECURE_BOOT firmware=on"


def flip(path, at=None):
    with open(path, "r+b") as f:
        f.seek(0, 2)
        at = f.tell() // 2 if at is None else at
        f.seek(at)
        b = f.read(1)
        f.seek(at)
        f.write(bytes([b[0] ^ 1]))


def foreign_signature(boot):
    """A good list, signed by somebody else."""
    tool = os.path.join(ROOT, "tools", "boot-sign.py")
    key = os.path.join(boot, "..", "other.pem")
    subprocess.run([sys.executable, tool, "key", key, key + ".h"], check=True)
    subprocess.run([sys.executable, tool, "sign", key, boot], check=True)


# name: (what is done to EFI/BOOT, whether the loader is signed, what must be
# in the log, what must not)
CASES = {
    "as_built": (lambda b: None, True,
                 [ON, "AUTH file=VIBEOSKR.ELF result=ok action=use",
                  "AUTH file=INIT.ELF result=ok action=use", STARTED], []),
    "kernel_changed": (lambda b: flip(os.path.join(b, "VIBEOSKR.ELF")), True,
                       [ON, "AUTH file=VIBEOSKR.ELF result=content_mismatch action=refuse"],
                       [STARTED]),
    "init_changed": (lambda b: flip(os.path.join(b, "INIT.ELF")), True,
                     [ON, "AUTH file=INIT.ELF result=content_mismatch action=refuse"], [STARTED]),
    "no_signature": (lambda b: os.remove(os.path.join(b, "VIBEOS.SIG")), True,
                     [ON, "AUTH file=VIBEOSKR.ELF result=no_signature action=refuse"], [STARTED]),
    "other_key": (foreign_signature, True,
                  [ON, "AUTH file=VIBEOSKR.ELF result=bad_signature action=refuse"], [STARTED]),
    # The firmware's half: it never starts a loader nobody signed.
    "loader_unsigned": (lambda b: None, False, ["BdsDxe"], ["[BOOT] BL_EFI_OK"]),
}


def run(name, build):
    change, signed, wanted, unwanted = CASES[name]
    src = os.path.join(build, "artifacts", "efi_root", "EFI", "BOOT")
    tmp = tempfile.mkdtemp(prefix="vibeos-sb-")
    try:
        boot = os.path.join(tmp, "esp", "EFI", "BOOT")
        os.makedirs(boot)
        for n in ("BOOTX64.EFI", "VIBEOSKR.ELF", "INIT.ELF", "VIBEOS.SIG"):
            shutil.copy(os.path.join(src, n), boot)
        if signed:
            loader = os.path.join(boot, "BOOTX64.EFI")
            subprocess.run([sys.executable, os.path.join(ROOT, "tools", "efi-sign.py"), KEY, CERT,
                            loader, loader, "--passin", "pass:snakeoil"], check=True)
        change(boot)
        for extra in ("other.pem", "other.pem.h"):
            p = os.path.join(boot, "..", extra)
            if os.path.exists(p):
                os.remove(p)
        img = os.path.join(tmp, "esp.img")
        subprocess.run([sys.executable, os.path.join(ROOT, "scripts", "make_esp_image.py"),
                        os.path.join(tmp, "esp"), img, "64"], check=True, stdout=subprocess.DEVNULL)
        variables = os.path.join(tmp, "vars.fd")
        shutil.copy(VARS, variables)
        log = os.path.join(tmp, "serial.log")
        qemu = subprocess.Popen([
            "qemu-system-x86_64", "-accel", "tcg", "-machine", "q35,smm=on", "-m", "512M",
            "-global", "driver=cfi.pflash01,property=secure,value=on",
            "-display", "none", "-no-reboot", "-net", "none", "-serial", "file:" + log,
            "-drive", "if=pflash,format=raw,readonly=on,file=" + CODE,
            "-drive", "if=pflash,format=raw,file=" + variables,
            "-drive", "if=virtio,format=raw,file=" + img])
        text = ""
        end = time.time() + LIMIT
        try:
            while time.time() < end and qemu.poll() is None:
                time.sleep(0.5)
                if os.path.exists(log):
                    with open(log, "rb") as f:
                        text = f.read().decode(errors="replace")
                # A refusal goes back to the firmware, which says what it
                # tries next: past that line nothing more can happen.
                if STARTED in text or "action=refuse" in text or "Access Denied" in text or \
                        "Security Violation" in text:
                    time.sleep(3)
                    with open(log, "rb") as f:
                        text = f.read().decode(errors="replace")
                    break
        finally:
            qemu.kill()
            qemu.wait()
        text = re.sub(r"\x1b\[[0-9;?]*[A-Za-z]", "", text)
        bad = [f"missing {w!r}" for w in wanted if w not in text]
        bad += [f"unexpected {w!r}" for w in unwanted if w in text]
        with open(os.path.join(build, f"secure-boot-{name}.log"), "w") as f:
            f.write(text)
        return name, bad
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def main():
    if len(sys.argv) < 2 or any(c not in CASES for c in sys.argv[2:]):
        print(__doc__.strip())
        return 2
    for need in (CODE, VARS, KEY, CERT):
        if not os.path.exists(need):
            print(f"secure-boot=SKIPPED missing={need}")
            return 3
    names = sys.argv[2:] or list(CASES)
    failed = 0
    with concurrent.futures.ThreadPoolExecutor(max_workers=3) as pool:
        for name, bad in pool.map(lambda n: run(n, os.path.abspath(sys.argv[1])), names):
            print(f"{name}: " + ("ok" if not bad else "FAILED " + "; ".join(bad)), flush=True)
            failed += bool(bad)
    print(f"secure-boot={'ok' if failed == 0 else 'FAIL'} cases={len(names)}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
