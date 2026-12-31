#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""An update (docs/filesystems/hierarchy/f4.md step 6).

    make-update.py <efi_root> <directory> [--key=<file.pem>] [--desktop=<dir>]

What giano-update takes: system.img, a system slot as make-install-image.py makes
it; the kernel, INIT.ELF and GIANO.SIG that go with it; ROOT, which names
system.img's UUID; and MANIFEST, the signed list of them. A machine believes the
key its own system was built with, so an update for it is signed with that one.
--desktop is make-install-image.py's: a system with a desktop keeps it only if its
update has one.
"""

import importlib.util
import os
import shutil
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))


def main(argv):
    args = [a for a in argv if not a.startswith("--")]
    if len(args) != 2:
        print(__doc__.strip().splitlines()[2].strip())
        return 2
    efi_root, out = args
    spec = importlib.util.spec_from_file_location("make_install_image", os.path.join(HERE, "make-install-image.py"))
    maker = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(maker)
    key = maker.signing_key(efi_root, argv)
    os.makedirs(out)
    work = tempfile.mkdtemp(prefix="giano-update-")
    try:
        esp, system = maker.build_system(efi_root, work, key, maker.desktop_of(argv))
        for name in ("GIANOKR.ELF", "INIT.ELF", "GIANO.SIG", "ROOT"):
            maker.run("mcopy", "-i", esp, "::/EFI/GIANO/A/" + name, os.path.join(out, name))
        shutil.move(system, os.path.join(out, "system.img"))
        maker.run(sys.executable, maker.SIGNER, "tree", key, out, "MANIFEST")
    finally:
        shutil.rmtree(work, ignore_errors=True)
    print("update=ok system_mb=%d" % (os.path.getsize(os.path.join(out, "system.img")) >> 20))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
