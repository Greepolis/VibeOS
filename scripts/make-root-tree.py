#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The native root's tree, from a build's EFI tree (docs/filesystems/hierarchy/
hierarchy.md, ext4.md step 4).

    make-root-tree.py <efi_root> <out_dir> [--marker] [--production] [--desktop=<dir>] [--packages=<dir>]
    make-root-tree.py --esp <efi_root> <out_dir> [--test-images]

The root is "/": the programs go to /usr/bin, and the rest of the EFI tree -
/corpus, /lib, /lib64, /win, /etc - comes along as it is. What stays on the
ESP alone is what the firmware and the kernel read from it themselves: the
loader, the kernel, the loop images and the swap file. Every directory the
hierarchy names is made, empty where nothing goes yet.

--marker writes /etc/giano/root, which the boot gate reads back to prove the
guest is reading this volume and not another one.

--production is the tree an image for people carries (E4-023): no test
programs, no /corpus fixtures, no Windows test programs (/win), and an
/etc/giano/services that has init start the shell and nothing else. Without
that file init runs its built-in table, which is the boot gate's self-test -
two minutes of stress before a prompt, on every boot of every VM image, until
this flag existed. hierarchy.md: "A production build MUST omit them."

--desktop=<dir> adds what scripts/dev/desktop-build.sh left in <dir>: labwc, Xwayland
and seatd, which init then starts. Which session a user gets is still "text", until
/etc/giano/session or their own ~/.config/giano/session names another.

--packages=<dir> lays a distribution's packages under all that, as xfce-test.py fetch
leaves Xfce's: a file the system has already stays the system's. /lib apart: the C
library and its loader are the ones those programs were built against.

/lib, /lib64, /bin, /sbin and /usr/sbin are symbolic links into /usr, as the
hierarchy requires for the Linux personality's merged /usr (hierarchy.md;
E4-023): the loaders and libraries live in /usr/lib, once, and a program that
names /lib/ld-musl-x86_64.so.1 or /lib64/ld-linux-x86-64.so.2 reaches them
through the link. The kernel follows it when it opens an interpreter.

--esp builds the ESP beside such a root instead (E4-022): what the firmware
and the kernel read from it themselves - the loader, the kernel, INIT.ELF for
a disk with no root, the swap file - and, with --test-images, the filesystem
images the kernel mounts as loop devices for the boot gate. Not the programs:
they are on the root, and two copies of /usr/bin is one too many.

One script, because two callers build this tree - the boot gate's disk and
the VM images - and two copies of the list would drift.
"""

import os
import shutil
import subprocess
import sys

# The hierarchy's directories (hierarchy.md). /dev, /proc, /run and /tmp are
# mount points.
ROOT_TREE_DIRS = ("boot/efi", "dev", "etc/giano", "home", "mnt", "opt", "proc", "root",
                  "run", "sys", "tmp", "usr/bin", "usr/lib/windows", "usr/share",
                  "var/cache", "var/lib/windows", "var/log", "var/tmp")

# The merged /usr: each of these is a symbolic link, never a directory.
ALIASES = (("lib", "usr/lib"), ("lib64", "usr/lib"), ("bin", "usr/bin"),
           ("sbin", "usr/bin"), ("usr/sbin", "bin"))

# What the firmware and the kernel read from the ESP themselves, so not a
# program for /usr/bin.
ESP_ONLY = ("GIANOKR.ELF", "GIANO.SIG", "SWAPFILE.BIN")

# Where each program lives on the root (docs/shell/s3.md, E4-021). The ESP's
# names are 8.3 and stay; on the root, the system's programs have the names
# Linux programs expect, and everything else in EFI/BOOT is a test program the
# boot gate runs, in a directory of its own that a production root does not
# have. A list of what is the system's rather than of what is not, so that a
# new test program is left out of production by default.
SYSTEM_PROGRAMS = {
    "BUSYBOX.ELF": "usr/bin/busybox",
    "LOGIN.ELF": "usr/bin/login",
    "VSH.ELF": "usr/bin/vsh",
    "BASH.ELF": "usr/bin/bash",
    "FCMD.ELF": "usr/bin/fcmd",
    # e2fsprogs (F3 step 4): /usr/sbin is /usr/bin here (ALIASES).
    "E2FSCK.ELF": "usr/bin/e2fsck",
    "MKE2FS.ELF": "usr/bin/mke2fs",
    "DEBUGFS.ELF": "usr/bin/debugfs",
    # The installer's table writer (hierarchy F4 step 2).
    "VGPT.ELF": "usr/bin/giano-gpt",
    "BCTL.ELF": "usr/bin/giano-bootctl",
    "SETUP.ELF": "usr/bin/giano-setup",
    "SESSION.ELF": "usr/bin/giano-session",
    "SPLASH.ELF": "usr/lib/giano/splash",
    "POWERD.ELF": "usr/bin/giano-powerd",
    "VERIFY.ELF": "usr/bin/giano-verify",
    "INIT.ELF": "usr/lib/giano/init",
}
TEST_DIR = "usr/lib/giano/test"

# F3 step 1 (docs/filesystems/hierarchy/f3.md): what one boot writes and the
# next boot on the same disk reads back. The self-test runs it once, with no
# state, and it writes; the manifest it leaves makes init run it again on the
# second boot, which finds the state and checks it. Each kind of change a root
# lives by - a rename over a file, a symbolic link, a removal, a directory -
# in each place that is meant to persist.
# How far into the cut workload's writes the cut may fall (F3 step 5): about
# the root disk writes the workload makes, with its syncs: 290 measured on
# 2026-12-28, so every cut falls inside it. It was 1925 with a cache of 64
# sectors, most of them blocks put out to make room and dirtied again (M-353).
CUT_RANGE = 250

PERSIST_SCRIPT = """# Written by make-root-tree.py: F3 step 1, docs/filesystems/hierarchy/f3.md
P=/var/lib/persist
if [ ! -e $P/state ]; then
    mkdir -p $P /usr/local/persist /home/persist /etc/giano
    echo first > /etc/persist.conf
    echo second > /etc/persist.conf.new
    mv /etc/persist.conf.new /etc/persist.conf
    echo state-$((6*7)) > $P/state
    ln -s state $P/link
    echo doomed > $P/gone
    rm $P/gone
    mkdir $P/dir
    echo local > /usr/local/persist/file
    echo home > /home/persist/doc
    # Named sh: init gives a service its name as argv[0], and BusyBox is
    # whichever applet argv[0] names - "persist" was none, exit 127.
    echo "sh /bin/sh 0 1 /usr/lib/giano/test/persist.sh" > /etc/giano/services
    sync
    echo PERSIST_WRITTEN_$((1+1))
    exit 0
fi
bad=
[ "$(cat /etc/persist.conf)" = second ] || bad="$bad,rename"
[ ! -e /etc/persist.conf.new ] || bad="$bad,rename_source"
[ "$(cat $P/state)" = state-42 ] || bad="$bad,state"
[ "$(readlink $P/link)" = state ] && [ "$(cat $P/link)" = state-42 ] || bad="$bad,symlink"
[ ! -e $P/gone ] || bad="$bad,removal"
[ -d $P/dir ] || bad="$bad,directory"
[ "$(cat /usr/local/persist/file)" = local ] || bad="$bad,usr_local"
[ "$(cat /home/persist/doc)" = home ] || bad="$bad,home"
echo PERSIST_CHECK bad=${bad:-none}
# F3 step 5: the second boot cuts the power under a write-heavy load, once.
# The point is a count of the root disk's writes, chosen here and printed, or
# read from /etc/giano/cut-at to replay one. $P/cut says it was done, so the
# boot after the cut only checks.
C=/usr/lib/giano/test/CUTARM.ELF
if [ ! -e $P/cut ] && [ -x $C ]; then
    # The disk the root is on: one the kernel is using - it refuses a
    # writer, EBUSY - that is not the log disk, whose sector 0 is its label.
    # The repair disk takes the writer (and is written nothing).
    D=
    for d in /dev/vda /dev/vdb /dev/sda; do
        [ -e $d ] || continue
        # In a subshell: a failed redirection of a special builtin ends a
        # non-interactive shell.
        ( : >> $d ) 2>/dev/null && continue
        [ "$(dd if=$d bs=10 count=1 2>/dev/null)" = GIANO-KLOG ] && continue
        D=$d
        break
    done
    at=$(cat /etc/giano/cut-at 2>/dev/null)
    [ -n "$at" ] || at=$((RANDOM % CUT_RANGE + 1))
    echo $at > $P/cut
    sync
    echo PERSIST_CUT at=$at disk=$D
    $C $D $at
    mkdir -p $P/load
    i=0
    while [ $i -lt 24 ]; do
        echo "load $i $i $i $i $i $i $i $i" > $P/load/f$i
        mkdir $P/load/d$i
        mv $P/load/f$i $P/load/d$i/g
        ln -s d$i/g $P/load/l$i
        i=$((i+1))
        [ $((i % 2)) = 0 ] && sync
    done
    rm -r $P/load/d1 $P/load/l1
    sync
    $C $D 0
    echo PERSIST_CUT_NOT_REACHED
fi
"""

# The installer (docs/filesystems/hierarchy/f4.md step 2): puts the system an
# install medium carries in /usr/lib/giano/install onto a disk, as
# /usr/lib/giano/disk-layout lays it out - the GPT by giano-gpt, the ESP and
# system slot A copied from their images, the data volume made here. Every
# system has it; only an install medium has the images it copies.
INSTALL_SCRIPT = """#!/bin/sh
# giano-install <disk>|auto [<answers>] - written by make-root-tree.py (F4)
# It asks nothing: giano-setup does, and <answers> is its directory, with the
# passwd, group and shadow of the system to be, and its hostname, session,
# vconsole.conf and zone (Europe/Rome) if it has them. Without it that system has
# root alone, who chooses a password at the first boot.
P=/usr/lib/giano/install
say() { echo "INSTALL $*"; }
fail() { say "failed=$1"; exit 1; }
D=${1:-}
A=${2:-}
# Before the first byte is written.
for f in passwd group shadow; do
    [ -z "$A" ] || [ -s "$A/$f" ] || fail no_answer:$f
done
if [ "$D" = auto ]; then
    # The first whole disk the kernel is not using: a disk the system runs
    # from refuses a writer (EBUSY), and the log disk is labelled.
    D=
    for d in /dev/sd? /dev/vd?; do
        [ -b "$d" ] || continue
        ( : >> "$d" ) 2>/dev/null || continue
        [ "$(dd if=$d bs=10 count=1 2>/dev/null)" = GIANO-KLOG ] && continue
        # Only a blank disk (M-305): unattended, nobody is there to say that a
        # partition table, or a filesystem on the whole disk, is nothing they
        # want. Naming the disk is how to install over one.
        [ "$(head -c 1048576 $d | tr -d '\\000' | wc -c)" -eq 0 ] || continue
        D=$d
        break
    done
fi
[ -n "$D" ] && [ -b "$D" ] || fail no_disk
( : >> "$D" ) 2>/dev/null || fail disk_in_use
for f in esp.img system.img; do
    [ -r $P/$f ] || fail no_payload:$f
done
# The images are the build's, or nothing is written (F4 step 4).
say disk=$D
V=$(giano-verify $P/MANIFEST $P esp.img system.img) || fail "medium:$(echo "$V" | tail -n 1)"
say medium=ok
giano-gpt "$D" /usr/lib/giano/disk-layout || fail table
say table=ok
case $D in *[0-9]) S=${D}p ;; *) S=$D ;; esac
for n in 1 2 4; do
    [ -b $S$n ] || fail no_partition:$S$n
done
# Read back what was written (M-305): dd's status says the writes were
# accepted, not that the partition holds the image.
same() { sync; head -c "$(wc -c < "$1")" "$2" | cmp -s - "$1"; }
# The loader goes last: until then no machine starts this disk, so one whose
# installation stopped half-way is not taken for a system (M-305). An older
# installation's goes first.
dd if=/dev/zero of=${S}1 bs=1048576 count=1 conv=notrunc 2>/dev/null || fail esp
sync
# In pieces, to say how far it is.
N=$((($(stat -c %s $P/system.img) + 1048575) / 1048576))
i=0
while [ $i -lt $N ]; do
    say progress $i $N
    dd if=$P/system.img of=${S}2 bs=1048576 skip=$i seek=$i count=16 conv=notrunc 2>/dev/null || fail system
    i=$((i + 16))
done
say progress $N $N
same $P/system.img ${S}2 || fail system_differs
say system=ok
# By path: BusyBox's shell runs its own applet for a bare name it has, and
# its mke2fs makes ext2 and knows no -t.
/usr/bin/mke2fs -q -F -t ext4 -O casefold -L giano-data ${S}4 || fail data
say data=ok
if [ -n "$A" ]; then
    # Through debugfs: the kernel mounts volumes of the disk it started from.
    # It answers 0 whatever a command came to, so everything is read back.
    L="passwd group shadow"
    for f in hostname session vconsole.conf; do
        [ ! -s "$A/$f" ] || L="$L $f"
    done
    to() { [ $1 = session ] && echo /etc/giano/session || echo /etc/$1; }
    for f in $L; do
        echo "rm $(to $f)"
        echo "write $A/$f $(to $f)"
    done | debugfs -w -f - ${S}2 >/dev/null 2>&1
    for f in $L; do
        debugfs -R "cat $(to $f)" ${S}2 2>/dev/null | cmp -s - "$A/$f" || fail account_file:$f
    done
    if [ -s "$A/zone" ]; then       # a link, which every C library follows
        Z=/usr/share/zoneinfo/$(cat "$A/zone")
        printf 'rm /etc/localtime\\nsymlink /etc/localtime %s\\n' "$Z" | debugfs -w -f - ${S}2 >/dev/null 2>&1
        debugfs -R "stat /etc/localtime" ${S}2 2>/dev/null | grep -qF "\\"$Z\\"" || fail time_zone
    fi
    # The user's home, whose names are alike but for case, as in every /home:
    # 0x40000000 is +F, beside the extents every directory has.
    U=$(sed -n '/:x:1000:/s/:.*//p' "$A/passwd")    # by its number: accounts of the system's come first
    printf 'mkdir /%s\\nsif /%s mode 040700\\nsif /%s uid 1000\\nsif /%s gid 1000\\nsif /%s flags 0x40080000\\n' \\
        $U $U $U $U $U | debugfs -w -f - ${S}4 >/dev/null 2>&1
    e2fsck -fn ${S}2 >/dev/null 2>&1 || fail system_unclean
    e2fsck -fn ${S}4 >/dev/null 2>&1 || fail data_unclean
    say accounts=ok
fi
sync
dd if=$P/esp.img of=${S}1 bs=65536 2>/dev/null || fail esp
same $P/esp.img ${S}1 || fail esp_differs
say esp=ok
say done disk=$D
"""

# BusyBox's applets that are not BusyBox's to answer for here: login is ours,
# and init is what the kernel starts.
NOT_APPLETS = ("login", "init", "linuxrc", "busybox")


def add_zones(out, source="/usr/share/zoneinfo"):
    """The time zones, as compiled by the system this is built on - IANA's database,
    in the public domain - and UTC, until the installation is told another (M-365)."""
    if not os.path.exists(os.path.join(source, "zone.tab")):
        print("make-root-tree: no time zones in %s: UTC alone" % source)
        return
    to = os.path.join(out, "usr", "share", "zoneinfo")
    # posix and right are the same zones again; the last two are that system's own.
    shutil.copytree(source, to, symlinks=True, dirs_exist_ok=True,
                    ignore=shutil.ignore_patterns("posix", "right", "localtime", "posixrules"))
    for d, dirs, files in os.walk(to):
        for name in files + dirs:
            p = os.path.join(d, name)
            if os.path.islink(p) and not os.path.exists(p):
                raise SystemExit("make-root-tree: %s is a link to nothing" % p)
    os.symlink("/usr/share/zoneinfo/Etc/UTC", os.path.join(out, "etc", "localtime"))


def busybox_links(out):
    """Every applet, as a link in /usr/bin: BusyBox becomes the command it is
    invoked as. Asked of the binary, so the list is what this build has."""
    bb = os.path.join(out, "usr", "bin", "busybox")
    if not os.path.exists(bb):
        return
    r = subprocess.run([bb, "--list"], stdout=subprocess.PIPE, universal_newlines=True)
    names = r.stdout.split()
    if r.returncode != 0 or "sh" not in names:
        raise SystemExit("make-root-tree: BusyBox did not list its applets")
    for name in names:
        link = os.path.join(out, "usr", "bin", name)
        if name not in NOT_APPLETS and not os.path.lexists(link):
            os.symlink("busybox", link)


# /win holds the Windows test programs; the system's own files are in
# /usr/lib/windows (C:\Windows), which a production root keeps.

# What init starts on a production root: login on the console, which starts
# each user's session and asks again when it ends (docs/shell/s2.md). There is
# no stage at which a shell runs as root because nobody asked who was there.
PRODUCTION_SERVICES = """\
# Services init starts (user/prog/init.c): <name> <path> <restart_limit> <oneshot> [<arg>]
# oneshot 2 is respawn: started again whenever it ends cleanly (M-153).
# oneshot 3 is settled: started once the others have been up for ten seconds.
login /usr/bin/login 8 2
boot-good /usr/bin/giano-bootctl 0 3 good
"""

# With a desktop (docs/ui-design/desktop-environments.md, DE2): the one program that
# opens the screen and the input devices, for whoever is in group seat. There are no
# virtual terminals for it to switch.
SEATD_SERVICE = "seatd /usr/lib/giano/seatd 8 0\n"
SEATD_SCRIPT = """\
#!/bin/sh
mkdir -m 1777 /tmp/.X11-unix    # where every user's X server puts its socket
SEATD_VTBOUND=0 exec /usr/bin/seatd -g seat -l error
"""

# With packages that have it (DE3): the system's message bus, and the one service on it,
# giano-powerd, which a desktop asks to turn the machine off or start it again. Whoever is
# in group seat may, and root, who is in no group here and the only user of an image just
# downloaded; the bus's own rule for everybody else is no. What the bus says goes to
# a file: login is asking for a password on the console just then.
BUS_SERVICES = "system-bus /usr/lib/giano/system-bus 8 0\npower /usr/bin/giano-powerd 8 0\n"
BUS_SCRIPT = """\
#!/bin/sh
mkdir -p /run/dbus
/usr/bin/dbus-uuidgen --ensure=/etc/machine-id
exec /usr/bin/dbus-daemon --config-file=/usr/share/dbus-1/system.conf --nofork --nopidfile 2> /run/dbus/log
"""
POWER_POLICY = """\
<!DOCTYPE busconfig PUBLIC "-//freedesktop//DTD D-BUS Bus Configuration 1.0//EN"
 "http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd">
<busconfig>
  <policy user="root">
    <allow own="org.freedesktop.ConsoleKit"/>
    <allow send_destination="org.freedesktop.ConsoleKit"/>
  </policy>
  <policy group="seat"><allow send_destination="org.freedesktop.ConsoleKit"/></policy>
</busconfig>
"""


def add_bus(out):
    for name, text in (("usr/lib/giano/system-bus", BUS_SCRIPT),
                       ("usr/share/dbus-1/system.d/org.giano.power.conf", POWER_POLICY)):
        os.makedirs(os.path.dirname(os.path.join(out, name)), exist_ok=True)
        with open(os.path.join(out, name), "w", newline="\n") as f:
            f.write(text)
    with open(os.path.join(out, "etc", "giano", "services"), "a", newline="\n") as f:
        f.write(BUS_SERVICES)


# The desktop's one font is the console's (make-desktop-font.py). Twelve points are
# sixteen pixels, where it is drawn to the pixel: compositor-test.py reads a title back.
LABWC_RC = """\
<?xml version="1.0"?>
<labwc_config>
  <theme><font><name>Spleen</name><size>12</size></font></theme>
</labwc_config>
"""


def add_desktop(out, desktop):
    """What desktop-build.sh left in a directory, its font and its configuration."""
    here = os.path.dirname(os.path.abspath(__file__))
    shutil.copytree(desktop, out, symlinks=True, dirs_exist_ok=True)
    for d in ("usr/share/fonts", "etc/xdg/labwc", "usr/lib/giano"):
        os.makedirs(os.path.join(out, d), exist_ok=True)
    subprocess.run([sys.executable, os.path.join(here, "make-desktop-font.py"),
                    os.path.join(out, "usr", "share", "fonts", "spleen.ttf")], check=True)
    for name, text in (("etc/xdg/labwc/rc.xml", LABWC_RC), ("usr/lib/giano/seatd", SEATD_SCRIPT)):
        with open(os.path.join(out, name), "w", newline="\n") as f:
            f.write(text)


# The accounts (docs/shell/s2.md). The development image's password is
# "vibeos", for the boot gate and whoever is working on the system; it is a
# fixture, in the repository, and never reaches a production root, whose
# accounts have none until login asks for them at the first boot.
DEV_PASSWORD_HASH = "$6$abcdefgh$0US6Mv0G3alNupRNbIpFDp5qniJQRJgD/25LfUV4hNeiK70XRH/GfamO35Lg2EGF286hrC0S8NtsXThuO0GJq/"
FIRST_BOOT_HASH = "!firstboot"
USER_NAME = "vibe"
USER_ID = 1000


# What mke2fs makes when it is not told. Its built-in answer has orphan_file and
# metadata_csum_seed, which the kernel reads and does not write: a volume made
# inside Giano OS mounted read-only, an installed disk's /home among them (M-368).
MKE2FS_CONF = """\
[defaults]
    base_features = sparse_super,large_file,filetype,resize_inode,dir_index,ext_attr
    default_mntopts = acl,user_xattr
    enable_periodic_fsck = 0
    blocksize = 4096
    inode_size = 256
    inode_ratio = 16384

[fs_types]
    ext3 = {
        features = has_journal
    }
    ext4 = {
        features = has_journal,extent,huge_file,flex_bg,metadata_csum,64bit,dir_nlink,extra_isize
    }
"""

# What a program reads to learn which system this is, as on any Linux.
OS_RELEASE = """\
NAME="Giano OS"
ID=giano
VERSION_ID=0.1.0
PRETTY_NAME="Giano OS 0.1.0"
"""


UPDATE_SCRIPT = r"""#!/bin/sh
# giano-update <directory> - written by make-root-tree.py (F4 step 6)
# Puts another version of the system in the place that is not running, and has the
# next boot try it. Until its last line the machine starts the system it has now;
# after it, the new one, and this one again if that does not come up.
# <directory> is make-update.py's: system.img, the kernel, INIT.ELF, their
# signature, ROOT, and the signed list of them.
E=/boot/efi/EFI/GIANO
T=/run/giano-update
FILES="GIANOKR.ELF INIT.ELF GIANO.SIG ROOT"
say() { echo "UPDATE $*"; }
fail() { say "failed=$1"; rm -rf $T; exit 1; }
U=${1:-}
[ "$(id -u)" = 0 ] || fail not_root
[ -d "$U" ] || fail no_update
case $(cat /proc/cmdline) in
    *giano.slot=a*) R=A N=2 O=B M=3 ;;
    *giano.slot=b*) R=B N=3 O=A M=2 ;;
    *) fail one_system ;;
esac
# The list is kept where nobody else writes: what is checked at the end is
# checked against the list that was believed at the beginning.
umask 077
rm -rf $T && mkdir $T && cp "$U/MANIFEST" "$U/MANIFEST.sig" $T/ || fail no_manifest
V=$(giano-verify $T/MANIFEST "$U" system.img $FILES) || fail "not_as_signed:$(echo "$V" | tail -n 1)"
say signed=ok
# Two systems with one UUID, and the kernel could not tell which is its root.
cmp -s "$U/ROOT" $E/$R/ROOT && fail already_running
# The disk is the one whose partition holds the running system's UUID.
W=$(sed 's/^UUID=//' $E/$R/ROOT | tr -d '\n-')
D=
for d in /dev/sd? /dev/vd?; do
    [ -b $d$N ] || continue
    [ "$(dd if=$d$N bs=1 skip=1128 count=16 2>/dev/null | od -An -tx1 | tr -d ' \n')" = "$W" ] && D=$d$M
done
[ -n "$D" ] && [ -b "$D" ] || fail no_partition
# From here the other system is not one to fall back on.
giano-bootctl begin || fail record
say begun=$D
mkdir -p $E/$O || fail esp
for f in $FILES; do
    cp "$U/$f" $E/$O/$f || fail esp
done
K=$((($(stat -c %s "$U/system.img") + 1048575) / 1048576))
i=0
while [ $i -lt $K ]; do
    say progress $i $K
    dd if="$U/system.img" of=$D bs=1048576 skip=$i seek=$i count=16 conv=notrunc 2>/dev/null || fail system
    i=$((i + 16))
done
say progress $K $K
sync
# What was written, and not what it was written from.
V=$(giano-verify $T/MANIFEST "$U" system.img=$D GIANOKR.ELF=$E/$O/GIANOKR.ELF INIT.ELF=$E/$O/INIT.ELF \
    GIANO.SIG=$E/$O/GIANO.SIG ROOT=$E/$O/ROOT) || fail "written_wrong:$(echo "$V" | tail -n 1)"
say written=ok
# What is this machine's and not the version's: the files of /etc that are not as
# they came (/usr/lib/giano/etc has them as they came), /root and /var. Through
# debugfs, as the installer writes the accounts.
mine() {
    case $1 in
        *\"*) return 1 ;;
        /var/tmp/*) return 1 ;;
        /etc/*) ! cmp -s "$1" "/usr/lib/giano$1" ;;
    esac
}
owner() { echo "sif \"$1\" uid $(stat -c %u "$1")"; echo "sif \"$1\" gid $(stat -c %g "$1")"; }
find /etc /root /var -xdev -type d | while IFS= read -r p; do
    case $p in *\"*) continue ;; esac
    echo "mkdir \"$p\""
    printf 'sif "%s" mode 04%04o\n' "$p" "0$(stat -c %a "$p")"
    owner "$p"
done > $T/commands
find /etc /root /var -xdev -type f | while IFS= read -r p; do
    mine "$p" || continue
    echo "rm \"$p\""
    echo "write \"$p\" \"$p\""
    printf 'sif "%s" mode 010%04o\n' "$p" "0$(stat -c %a "$p")"
    owner "$p"
    case $p in /var/*) ;; *) echo "$p" >> $T/carried ;; esac     # /var is still being written
done >> $T/commands
# The time zone is a link, the only one of /etc that is the machine's (M-365).
Z=$(readlink /etc/localtime) && printf 'rm /etc/localtime\nsymlink /etc/localtime %s\n' "$Z" >> $T/commands
debugfs -w -f $T/commands $D > /dev/null 2>&1
if [ -f $T/carried ]; then
    while IFS= read -r p; do
        debugfs -R "cat \"$p\"" $D 2>/dev/null | cmp -s - "$p" || { echo "$p" > $T/lost; break; }
    done < $T/carried
fi
[ -f $T/lost ] && fail "not_carried:$(cat $T/lost)"
e2fsck -fn $D > /dev/null 2>&1 || fail unclean
sync
say carried=ok
giano-bootctl try || fail record
rm -rf $T
say done slot=$O
"""


REINSTALL_SCRIPT = r"""#!/bin/sh
# giano-reinstall <disk> - written by make-root-tree.py (F4 step 7)
# From the install medium: puts the medium's system back on a disk that has one,
# with the accounts, the name, the session and the keyboard it had, and does not write to the
# data volume. What else was changed in /etc is not kept: it may be why the
# machine does not start.
P=/usr/lib/giano/install
T=/run/giano-reinstall
say() { echo "REINSTALL $*"; }
fail() { say "failed=$1"; rm -rf $T; exit 1; }
D=${1:-}
[ -n "$D" ] && [ -b "$D" ] || fail no_disk
( : >> "$D" ) 2>/dev/null || fail disk_in_use
case $D in *[0-9]) S=${D}p ;; *) S=$D ;; esac
for n in 1 2 3 4; do
    [ -b $S$n ] || fail not_giano
done
# The label of the ext4 on the fourth partition, as the installer gave it.
[ "$(dd if=${S}4 bs=1 skip=1144 count=16 2>/dev/null | tr -d '\000')" = giano-data ] || fail not_giano
V=$(giano-verify $P/MANIFEST $P esp.img system.img) || fail "medium:$(echo "$V" | tail -n 1)"
say medium=ok disk=$D
umask 077
rm -rf $T && mkdir -p $T/etc/giano || fail space
# The accounts: the ones an interrupted reinstallation had put aside, or those of
# the first system that still has them. They wait at the end of the system's
# partition, which no image reaches, so that a power cut does not lose them.
AT=$((($(blockdev --getsize64 ${S}2) / 1048576) - 1))
[ $AT -gt $((($(stat -c %s $P/system.img) + 1048575) / 1048576)) ] || fail no_room
have() {
    for f in passwd group shadow; do [ -s $T/etc/$f ] || return 1; done
    grep -q '^root:' $T/etc/passwd && grep -q '^root:' $T/etc/shadow
}
dd if=${S}2 bs=1048576 skip=$AT count=1 2>/dev/null | tar -x -C $T etc/passwd etc/group etc/shadow etc/hostname etc/giano/session etc/vconsole.conf etc/zone 2>/dev/null
F=aside
for n in 2 3; do
    have && break
    F=$n
    for f in passwd group shadow hostname giano/session vconsole.conf; do
        debugfs -R "cat /etc/$f" $S$n > $T/etc/$f 2>/dev/null
    done
    # Where the link of the time zone goes.
    debugfs -R "stat /etc/localtime" $S$n 2>/dev/null | sed -n 's/^Fast link dest: "\(.*\)"$/\1/p' > $T/etc/zone
done
if have; then
    if [ $F != aside ]; then
        tar -c -C $T etc > $T/aside || fail space
        dd if=$T/aside of=${S}2 bs=1048576 seek=$AT conv=notrunc 2>/dev/null || fail aside
        sync
        dd if=${S}2 bs=1048576 skip=$AT count=1 2>/dev/null | head -c "$(stat -c %s $T/aside)" | cmp -s - $T/aside || fail aside
    fi
    say accounts_from=$F
else
    F=none
    say accounts_from=none      # root chooses a password at the first boot
fi
# As in giano-install: no loader until everything else is there.
dd if=/dev/zero of=${S}1 bs=1048576 count=1 conv=notrunc 2>/dev/null || fail esp
sync
N=$((($(stat -c %s $P/system.img) + 1048575) / 1048576))
i=0
while [ $i -lt $N ]; do
    say progress $i $N
    dd if=$P/system.img of=${S}2 bs=1048576 skip=$i seek=$i count=16 conv=notrunc 2>/dev/null || fail system
    i=$((i + 16))
done
say progress $N $N
same() { sync; head -c "$(stat -c %s "$1")" "$2" | cmp -s - "$1"; }
same $P/system.img ${S}2 || fail system_differs
say system=ok
if [ $F != none ]; then
    L="passwd group shadow"
    for f in hostname giano/session vconsole.conf; do
        [ ! -s $T/etc/$f ] || L="$L $f"
    done
    for f in $L; do
        echo "rm /etc/$f"
        echo "write $T/etc/$f /etc/$f"
        [ $f = shadow ] || echo "sif /etc/$f mode 0100644"
    done | debugfs -w -f - ${S}2 >/dev/null 2>&1
    for f in $L; do
        debugfs -R "cat /etc/$f" ${S}2 2>/dev/null | cmp -s - $T/etc/$f || fail account_file:$f
    done
    [ ! -s $T/etc/zone ] || printf 'rm /etc/localtime\nsymlink /etc/localtime %s\n' "$(cat $T/etc/zone)" |
        debugfs -w -f - ${S}2 >/dev/null 2>&1
    e2fsck -fn ${S}2 >/dev/null 2>&1 || fail system_unclean
    say accounts=ok
else
    say accounts=none
fi
sync
# The system has them now, and the next reinstallation asks the system.
dd if=/dev/zero of=${S}2 bs=1048576 seek=$AT count=1 conv=notrunc 2>/dev/null || fail aside
sync
dd if=$P/esp.img of=${S}1 bs=65536 2>/dev/null || fail esp
same $P/esp.img ${S}1 || fail esp_differs
rm -rf $T
say done disk=$D
"""


def write_accounts(out, production):
    """A production root has root alone, so the first boot asks for one
    password. The second user is the gate's: what it is for is being refused
    things, and somebody trying the system has nothing to do as it."""
    h = FIRST_BOOT_HASH if production else DEV_PASSWORD_HASH
    user = not production
    with open(os.path.join(out, "etc", "passwd"), "w", newline="\n") as f:
        # The second is whom the system's message bus runs as: nobody logs in as it.
        f.write("root:x:0:0:root:/root:/usr/bin/vsh\nmessagebus:x:81:81::/:/bin/false\n")
        if user:
            f.write("%s:x:%d:%d:Giano OS user:/home/%s:/usr/bin/vsh\n" % (USER_NAME, USER_ID, USER_ID, USER_NAME))
    with open(os.path.join(out, "etc", "group"), "w", newline="\n") as f:
        # /dev/input, seatd's socket and /dev/dri. user/setup/giano_setup.c writes them too.
        # The user is in video as well as seat: wlroots opens the screen a second time, itself.
        f.write("root:x:0:\ninput:x:23:\nseat:x:24:{0}\nvideo:x:27:{0}\nmessagebus:x:81:\n".format(USER_NAME if user else ""))
        if user:
            f.write("%s:x:%d:\n" % (USER_NAME, USER_ID))
    with open(os.path.join(out, "etc", "shadow"), "w", newline="\n") as f:
        f.write("root:%s:20000:0:99999:7:::\nmessagebus:!:20000:0:99999:7:::\n" % h)
        if user:
            f.write("%s:%s:20000:0:99999:7:::\n" % (USER_NAME, h))
    os.makedirs(os.path.join(out, "home", USER_NAME) if user else os.path.join(out, "home"), exist_ok=True)
    # What runs a script with no #! (docs/shell/s5.md).
    with open(os.path.join(out, "etc", "giano", "binfmt"), "w", newline="\n") as f:
        sh = "/usr/bin/bash" if os.path.exists(os.path.join(out, "usr", "bin", "bash")) else "/bin/sh"
        f.write("# .extension interpreter\n.vsh /usr/bin/vsh\n.sh %s\n" % sh)


def lay(src, dst, over):
    """One tree under another; with `over`, on top of it."""
    for d, dirs, files in os.walk(src):
        to = os.path.join(dst, os.path.relpath(d, src))
        os.makedirs(to, exist_ok=True)
        for f in files + [x for x in dirs if os.path.islink(os.path.join(d, x))]:
            t = os.path.join(to, f)
            if os.path.lexists(t):
                if not over or os.path.isdir(t):
                    continue
                os.unlink(t)        # and not written through, if it is a link
            shutil.copy2(os.path.join(d, f), t, follow_symlinks=False)


def add_packages(out, packages):
    # The directory above it was given once, and the image came out well formed and without them.
    if not os.path.isdir(os.path.join(packages, "usr")):
        raise SystemExit("make-root-tree: no packages in " + packages)
    lay(os.path.join(packages, "lib"), os.path.join(out, "usr", "lib"), True)
    for d in ("usr", "etc"):
        lay(os.path.join(packages, d), os.path.join(out, d), False)


def make(efi_root, out, marker, production, desktop=None, packages=None):
    ignore = ["*.tmp", "EFI", "startup.nsh"]
    if production:
        ignore.append("corpus")
        ignore.append("win")
    shutil.copytree(efi_root, out, dirs_exist_ok=True, ignore=shutil.ignore_patterns(*ignore))
    os.makedirs(os.path.join(out, "usr", "bin"), exist_ok=True)
    boot_dir = os.path.join(efi_root, "EFI", "BOOT")
    for n in sorted(os.listdir(boot_dir)):
        if n.endswith((".IMG", ".EFI", ".tmp")) or n in ESP_ONLY:
            continue
        if n in SYSTEM_PROGRAMS:
            dst = os.path.join(out, SYSTEM_PROGRAMS[n])
        elif production:
            continue
        else:
            dst = os.path.join(out, TEST_DIR, n)
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        shutil.copy2(os.path.join(boot_dir, n), dst)
    for d in ROOT_TREE_DIRS:
        os.makedirs(os.path.join(out, d), exist_ok=True)
    # The EFI tree's /lib and /lib64 move into /usr/lib, and each becomes a
    # link to it. Nothing is in both: the musl loader, glibc's loader and the
    # x86_64-linux-gnu directory have different names.
    for old in ("lib", "lib64"):
        src = os.path.join(out, old)
        if os.path.isdir(src) and not os.path.islink(src):
            for name in os.listdir(src):
                dst = os.path.join(out, "usr", "lib", name)
                if os.path.exists(dst):
                    raise SystemExit("make-root-tree: %s is in /lib and /lib64 both" % name)
                shutil.move(os.path.join(src, name), dst)
            os.rmdir(src)
    for link, target in ALIASES:
        path = os.path.join(out, link)
        if not os.path.lexists(path):
            os.symlink(target, path)
    # Whichever server DHCP named, not the one address QEMU's network has: the
    # EFI tree's file says 10.0.2.3, and under VirtualBox nothing answers there.
    resolv = os.path.join(out, "etc", "resolv.conf")
    if os.path.lexists(resolv):
        os.remove(resolv)
    os.symlink("/proc/net/pnp", resolv)
    # The names fsck and mkfs look for, as e2fsprogs installs them - before
    # BusyBox's links, which take only a name nobody has.
    for link, target in (("fsck.ext4", "e2fsck"), ("fsck.ext2", "e2fsck"),
                         ("mkfs.ext4", "mke2fs"), ("mkfs.ext2", "mke2fs")):
        path = os.path.join(out, "usr", "bin", link)
        if os.path.exists(os.path.join(out, "usr", "bin", target)) and not os.path.lexists(path):
            os.symlink(target, path)
    busybox_links(out)
    add_zones(out)
    if production and not os.path.exists(os.path.join(out, "usr", "bin", "login")):
        raise SystemExit("make-root-tree: a production root needs login (musl-gcc was not there to build it)")
    write_accounts(out, production)
    with open(os.path.join(out, "etc", "os-release"), "w", newline="\n") as f:
        f.write(OS_RELEASE)
    # The computer's name, which init gives the kernel.
    with open(os.path.join(out, "etc", "hostname"), "w", newline="\n") as f:
        f.write("giano\n")
    # The keyboard, which init gives the kernel and a desktop reads for itself.
    with open(os.path.join(out, "etc", "vconsole.conf"), "w", newline="\n") as f:
        f.write("KEYMAP=it\n")
    # What login prints before a session's first prompt.
    with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "banner.txt"), newline=None) as src:
        with open(os.path.join(out, "etc", "giano", "banner"), "w", newline="\n") as f:
            f.write(src.read())
    # The screen's colours, and the theme in use (docs/shell/s2.md).
    themes = os.path.join(out, "etc", "giano", "themes")
    os.makedirs(themes, exist_ok=True)
    for name in ("neon", "plain"):
        with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "themes", name), newline=None) as src:
            with open(os.path.join(themes, name), "w", newline="\n") as f:
                f.write(src.read())
    with open(os.path.join(out, "etc", "giano", "theme"), "w", newline="\n") as f:
        f.write("neon\n")
    with open(os.path.join(out, "etc", "mke2fs.conf"), "w", newline="\n") as f:
        f.write(MKE2FS_CONF)
    # The font is in the kernel's image, and the desktop's is made from it: its licence asks to travel with it.
    licences = os.path.join(out, "usr", "share", "licenses", "spleen")
    os.makedirs(licences, exist_ok=True)
    shutil.copy2(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "third_party",
                              "spleen", "LICENSE"), os.path.join(licences, "LICENSE"))
    with open(os.path.join(out, "usr", "bin", "giano-install"), "w", newline="\n") as f:
        f.write(INSTALL_SCRIPT)
    with open(os.path.join(out, "usr", "bin", "giano-update"), "w", newline="\n") as f:
        f.write(UPDATE_SCRIPT)
    with open(os.path.join(out, "usr", "bin", "giano-reinstall"), "w", newline="\n") as f:
        f.write(REINSTALL_SCRIPT)
    os.makedirs(os.path.join(out, "usr", "lib", "giano"), exist_ok=True)
    shutil.copy2(os.path.join(os.path.dirname(os.path.abspath(__file__)), "disk-layout.txt"),
                 os.path.join(out, "usr", "lib", "giano", "disk-layout"))
    if marker:
        with open(os.path.join(out, "etc", "giano", "root"), "w") as f:
            f.write("VIBEOS_ROOT_MARKER\n")
        with open(os.path.join(out, TEST_DIR, "persist.sh"), "w", newline="\n") as f:
            f.write(PERSIST_SCRIPT.replace("CUT_RANGE", str(CUT_RANGE)))
    if production:
        with open(os.path.join(out, "etc", "giano", "services"), "w") as f:
            f.write(PRODUCTION_SERVICES + (SEATD_SERVICE if desktop else ""))
    if desktop:
        add_desktop(out, desktop)
    if packages:
        add_packages(out, packages)
        if production and os.path.exists(os.path.join(out, "usr", "bin", "dbus-daemon")):
            add_bus(out)
    normalise_modes(out)


# Modes the system's own tree has, whatever the build tree had: a build on a
# Windows disk mounted into WSL reports every file 0777, and mkfs.ext4 -d
# copied that onto the root - any user could have replaced /usr/bin/BUSYBOX.ELF
# (E4-028). Directories 0755, programs and libraries 0755, the rest 0644;
# /tmp and /var/tmp are sticky and writable by all, /root is root's.
SPECIAL_DIR_MODES = {"tmp": 0o1777, "var/tmp": 0o1777, "root": 0o700, "home/vibe": 0o700}
# /win: the Windows test programs, which the gate execs - a boot whose modes
# left them 0644 said "cannot exec" for every one of them.
EXECUTABLE_DIRS = ("usr/bin", "usr/lib", "win")


# Files no other user may read (M-305). make-boot-disk.py used to be the only
# thing that made /etc/shadow 0600, so any image built from this tree by
# another route had every password hash readable by everybody.
SPECIAL_FILE_MODES = {"etc/shadow": 0o600}


def normalise_modes(out):
    for d, dirs, files in os.walk(out):
        rel = os.path.relpath(d, out).replace(os.sep, "/")
        rel = "" if rel == "." else rel
        os.chmod(d, SPECIAL_DIR_MODES.get(rel, 0o755))
        for name in files:
            p = os.path.join(d, name)
            if os.path.islink(p):
                continue
            executable = any(rel == x or rel.startswith(x + "/") for x in EXECUTABLE_DIRS) or \
                rel.startswith("corpus")
            os.chmod(p, SPECIAL_FILE_MODES.get(rel + "/" + name if rel else name,
                                               0o755 if executable else 0o644))


# What the firmware and the kernel read from the ESP. The kernel's loop
# images (*.IMG) are the boot gate's, and only --test-images keeps them.
ESP_FILES = ("BOOTX64.EFI", "GIANOKR.ELF", "GIANO.SIG", "INIT.ELF", "SWAPFILE.BIN")


# An installed disk's ESP has a directory for each of its two systems (F4 step 3);
# what is common to both, the loader and the swap file, stays in EFI/BOOT.
SLOT_FILES = ("GIANOKR.ELF", "GIANO.SIG", "INIT.ELF")


def make_slotted(out, slot):
    """Move one system's files from EFI/BOOT to EFI/GIANO/<slot>."""
    there = os.path.join(out, "EFI", "GIANO", slot)
    os.makedirs(there, exist_ok=True)
    for n in SLOT_FILES:
        os.replace(os.path.join(out, "EFI", "BOOT", n), os.path.join(there, n))


def make_esp(efi_root, out, test_images):
    boot_dir = os.path.join(efi_root, "EFI", "BOOT")
    os.makedirs(os.path.join(out, "EFI", "BOOT"), exist_ok=True)
    for n in sorted(os.listdir(boot_dir)):
        if n in ESP_FILES or (test_images and n.endswith(".IMG")):
            shutil.copy2(os.path.join(boot_dir, n), os.path.join(out, "EFI", "BOOT", n))
    nsh = os.path.join(efi_root, "startup.nsh")
    if os.path.exists(nsh):
        shutil.copy2(nsh, os.path.join(out, "startup.nsh"))


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    if len(args) != 2:
        print(__doc__.strip().splitlines()[3].strip())
        return 2
    if "--esp" in sys.argv[1:]:
        make_esp(args[0], args[1], "--test-images" in sys.argv[1:])
        if "--slot-a" in sys.argv[1:]:
            make_slotted(args[1], "A")
        return 0
    trees = dict(a.split("=", 1) for a in sys.argv[1:] if a.startswith(("--desktop=", "--packages=")))
    make(args[0], args[1], "--marker" in sys.argv[1:], "--production" in sys.argv[1:],
         trees.get("--desktop"), trees.get("--packages"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
