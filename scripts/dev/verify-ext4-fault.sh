#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# A fault reported, not absorbed (docs/filesystems/hierarchy/f3.md step 3).
#
#   scripts/dev/verify-ext4-fault.sh [build-dir]
#
# mkfs.ext4 makes a volume with a file in it; debugfs breaks the checksum of
# that file's inode, which is a fault the host made on purpose. The driver
# mounts it writable, reads the file (refused), tries to create another
# (refused: the volume is stopped), and leaves the image. dumpe2fs must then
# say the superblock carries errors, with a non-zero error count and a first
# and last error time, and e2fsck -fn must agree that something is wrong -
# the judge is not ours. A volume that says it has errors must then mount
# read-only, though its device takes writes (the exerciser's "marked").
#
# Prints ext4_fault=ok, =skip reason=..., or =FAILED reason=...

set -u
B="${1:-build-gcc-Release}"
cd "$(dirname "$0")/../.." || exit 2
EX="$(cd "$B" && pwd)/vibeos_ext4_exercise"

fail() {
    echo "FAIL:ext4_fault $2 - $1"
    echo "ext4_fault=FAILED reason=$2"
    exit 1
}
for tool in mkfs.ext4 e2fsck dumpe2fs debugfs; do
    command -v "$tool" > /dev/null 2>&1 || { echo "ext4_fault=skip reason=no_$tool"; exit 0; }
done
cmake --build "$B" --target vibeos_ext4_exercise > /dev/null 2>&1 || true
[ -x "$EX" ] || fail "no exerciser at $EX" exercise_not_built

T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT

truncate -s 16M "$T/fs.img"
mkfs.ext4 -q -F -b 4096 -O metadata_csum "$T/fs.img" > "$T/mkfs.log" 2>&1 || fail "$(head -1 "$T/mkfs.log")" mkfs_failed
echo hello > "$T/hello"
debugfs -w -R "write $T/hello /victim" "$T/fs.img" > "$T/debugfs.log" 2>&1 || fail "$(head -1 "$T/debugfs.log")" debugfs_write
debugfs -w -R "set_inode_field /victim checksum 0x1234" "$T/fs.img" > "$T/debugfs.log" 2>&1 ||
    fail "$(head -1 "$T/debugfs.log")" debugfs_corrupt

(cd "$T" && "$EX" fault /victim) > "$T/ex.log" 2>&1 || fail "$(grep -m1 FAIL "$T/ex.log")" fault_exercise_failed

h="$(dumpe2fs -h "$T/fs.img" 2> /dev/null)"
case "$(printf '%s\n' "$h" | sed -n 's/^Filesystem state: *//p')" in
    *error*) ;;
    *) fail "the superblock does not say it has errors" state_not_marked ;;
esac
n="$(printf '%s\n' "$h" | sed -n 's/^FS Error count: *//p')"
[ -n "$n" ] && [ "$n" -gt 0 ] 2> /dev/null || fail "no error count" error_count_missing
printf '%s\n' "$h" | grep -q '^First error time:' || fail "no first error time" first_error_missing
printf '%s\n' "$h" | grep -q '^Last error time:' || fail "no last error time" last_error_missing
# And which check found it: the driver's function and line, as dumpe2fs reads
# them out of s_first_error_func and _line. A name that is not one of the
# driver's would be bytes from somewhere else.
f="$(printf '%s\n' "$h" | sed -n 's/^First error function: *//p')"
case "$f" in
    ext2_*|ext4_*|inode_*|dir_*|j_*|gd_*|bb_*|ib_*|ifree|bfree) ;;
    *) fail "first error function is '$f'" first_error_function_missing ;;
esac
l="$(printf '%s\n' "$h" | sed -n 's/^First error line #: *//p')"
[ -n "$l" ] && [ "$l" -gt 0 ] 2> /dev/null || fail "no first error line" first_error_line_missing
printf '%s\n' "$h" | grep -q '^Last error function: *[a-z]' || fail "no last error function" last_error_function_missing
e2fsck -fn "$T/fs.img" > "$T/fsck.log" 2>&1 && fail "e2fsck found nothing wrong with a broken inode" fsck_clean

# The mark outlasts the boot: the same volume, mounted again, is read-only.
(cd "$T" && "$EX" marked) > "$T/marked.log" 2>&1 || fail "$(grep -m1 FAIL "$T/marked.log")" marked_volume_not_read_only

# A bitmap that disagrees, on a fresh volume: the file's inode is marked free
# in the inode bitmap while the directory still names it. Removing the file
# meets the disagreement, and the volume must be marked and stopped as for a
# checksum, with the function that found it named.
rm -f "$T/fs.img"
truncate -s 16M "$T/fs.img"
mkfs.ext4 -q -F -b 4096 -O metadata_csum "$T/fs.img" > "$T/mkfs.log" 2>&1 || fail "$(head -1 "$T/mkfs.log")" mkfs_failed
debugfs -w -R "write $T/hello /freed" "$T/fs.img" > "$T/debugfs.log" 2>&1 || fail "$(head -1 "$T/debugfs.log")" debugfs_write
debugfs -w -R "freei /freed" "$T/fs.img" > "$T/debugfs.log" 2>&1 || fail "$(head -1 "$T/debugfs.log")" debugfs_freei
(cd "$T" && "$EX" bitmap /freed) > "$T/ex.log" 2>&1 || fail "$(grep -m1 FAIL "$T/ex.log")" bitmap_exercise_failed
h="$(dumpe2fs -h "$T/fs.img" 2> /dev/null)"
case "$(printf '%s\n' "$h" | sed -n 's/^Filesystem state: *//p')" in
    *error*) ;;
    *) fail "a bitmap fault did not mark the superblock" bitmap_state_not_marked ;;
esac
printf '%s\n' "$h" | grep -q '^First error function: *ifree' ||
    fail "first error function is '$(printf '%s\n' "$h" | sed -n 's/^First error function: *//p')'" bitmap_function_wrong

# M-237: a reserved inode left clear in the bitmap is still the filesystem's.
# debugfs frees inode 5 (the boot loader's, which mkfs marks used), the driver
# creates a file, and debugfs - not ours - says which inode it got. Anything
# below s_first_ino is a file written over a structure the volume owns.
rm -f "$T/fs.img"
truncate -s 16M "$T/fs.img"
mkfs.ext4 -q -F -b 4096 -O metadata_csum "$T/fs.img" > "$T/mkfs.log" 2>&1 || fail "$(head -1 "$T/mkfs.log")" mkfs_failed
debugfs -w -R "freei <5>" "$T/fs.img" > "$T/debugfs.log" 2>&1 || fail "$(head -1 "$T/debugfs.log")" debugfs_freei_reserved
printf 'create\t/fresh\t644\n' > "$T/script.txt"
(cd "$T" && "$EX" apply) > "$T/ex.log" 2>&1 || fail "$(grep -m1 FAIL "$T/ex.log")" reserved_apply_failed
ino="$(debugfs -R "stat /fresh" "$T/fs.img" 2> /dev/null | sed -n 's/^Inode: *\([0-9]*\).*/\1/p')"
first="$(dumpe2fs -h "$T/fs.img" 2> /dev/null | sed -n 's/^First inode: *//p')"
[ -n "$ino" ] || fail "debugfs cannot find the created file" reserved_file_missing
[ "$ino" -ge "${first:-11}" ] || fail "the new file got inode $ino, below the first ordinary inode ${first:-11}" reserved_inode_handed_out

# M-240: nanoseconds in an inode's _extra words are read by both of the
# driver's lookups, not by one. debugfs sets them; the exerciser compares.
rm -f "$T/fs.img"
truncate -s 16M "$T/fs.img"
mkfs.ext4 -q -F -b 4096 -O metadata_csum "$T/fs.img" > "$T/mkfs.log" 2>&1 || fail "$(head -1 "$T/mkfs.log")" mkfs_failed
debugfs -w -R "write $T/hello /timed" "$T/fs.img" > "$T/debugfs.log" 2>&1 || fail "$(head -1 "$T/debugfs.log")" debugfs_write
for f in mtime_extra atime_extra ctime_extra; do
    debugfs -w -R "set_inode_field /timed $f 0x400" "$T/fs.img" > "$T/debugfs.log" 2>&1 ||
        fail "$(head -1 "$T/debugfs.log")" debugfs_set_extra
done
(cd "$T" && "$EX" times /timed) > "$T/ex.log" 2>&1 || fail "$(grep -m1 FAIL "$T/ex.log")" times_differ
grep -q '^mtime_ns=[0-9]*000000256 ' "$T/ex.log" || fail "$(head -1 "$T/ex.log")" times_lost_nanoseconds

# M-239: a directory block that cannot be trusted is not one that holds the
# name. dd fills /d's only block with junk, so its checksum fails; creating a
# file in /d must then be EIO - it was EEXIST, the error read as an inode.
rm -f "$T/fs.img"
truncate -s 16M "$T/fs.img"
mkfs.ext4 -q -F -b 4096 -O metadata_csum "$T/fs.img" > "$T/mkfs.log" 2>&1 || fail "$(head -1 "$T/mkfs.log")" mkfs_failed
debugfs -w -R "mkdir /d" "$T/fs.img" > "$T/debugfs.log" 2>&1 || fail "$(head -1 "$T/debugfs.log")" debugfs_mkdir
blk="$(debugfs -R "blocks /d" "$T/fs.img" 2> /dev/null | awk '{print $1}')"
[ -n "$blk" ] || fail "debugfs gave no block for /d" dir_block_unknown
head -c 4096 /dev/zero | tr '\0' '\347' | dd of="$T/fs.img" bs=4096 seek="$blk" conv=notrunc status=none
printf 'fail\tEIO\tcreate\t/d/x\t644\n' > "$T/script.txt"
(cd "$T" && "$EX" apply) > "$T/ex.log" 2>&1
grep -q 'wanted -EIO' "$T/ex.log" && fail "$(grep -m1 FAIL "$T/ex.log")" unreadable_dir_not_eio
# The walk through /d is the same question: /d/sub/x passes through it.
printf 'fail\tEIO\tcreate\t/d/sub/x\t644\n' > "$T/script.txt"
(cd "$T" && "$EX" apply) > "$T/ex.log" 2>&1
grep -q 'wanted -EIO' "$T/ex.log" && fail "$(grep -m1 FAIL "$T/ex.log")" walk_through_unreadable_dir_not_eio


# M-239: an htree node is checksummed too. e2fsck -D indexes /big; dd moves
# the root's second hash to the top, so every name past the first leaf would
# be looked for in the first - and an unchecked index called them absent, and
# create made a second copy. No create may succeed: EEXIST, or EROFS once
# the bad checksum has turned the volume read-only, as Linux does.
rm -f "$T/fs.img"
truncate -s 16M "$T/fs.img"
mkfs.ext4 -q -F -b 4096 -O metadata_csum "$T/fs.img" > "$T/mkfs.log" 2>&1 || fail "$(head -1 "$T/mkfs.log")" mkfs_failed
: > "$T/cmds"
echo "mkdir /big" >> "$T/cmds"
for i in $(seq 1 300); do echo "write $T/hello /big/file-with-a-longer-name-$i" >> "$T/cmds"; done
debugfs -w -f "$T/cmds" "$T/fs.img" > "$T/debugfs.log" 2>&1 || fail "$(head -1 "$T/debugfs.log")" debugfs_fill
e2fsck -fyD "$T/fs.img" > "$T/fsck.log" 2>&1
debugfs -R "stat /big" "$T/fs.img" 2> /dev/null | grep -q 'Flags: 0x[0-9a-f]*1[0-9a-f]\{3\}$' || fail "e2fsck did not index /big" dx_not_built
blk="$(debugfs -R "bmap /big 0" "$T/fs.img" 2> /dev/null)"
[ -n "$blk" ] || fail "debugfs gave no block for /big" dx_block_unknown
printf '\376\377\377\377' | dd of="$T/fs.img" bs=1 seek=$((blk * 4096 + 40)) conv=notrunc status=none
: > "$T/script.txt"
for i in $(seq 1 300); do printf 'fail\tEEXIST\tcreate\t/big/file-with-a-longer-name-%s\t644\n' "$i" >> "$T/script.txt"; done
(cd "$T" && "$EX" apply) > "$T/ex.log" 2>&1
grep -q "gave 0, wanted" "$T/ex.log" && fail "$(grep -m1 "gave 0," "$T/ex.log")" dx_node_not_checked


# M-239: a name with '/' in it is not listed. dd turns "abc" into "a/c"
# and ext4-leaf-recsum.py makes the block's checksum hold again, so the
# edit is the only thing wrong with it.
rm -f "$T/fs.img"
truncate -s 16M "$T/fs.img"
mkfs.ext4 -q -F -b 4096 -O metadata_csum "$T/fs.img" > "$T/mkfs.log" 2>&1 || fail "$(head -1 "$T/mkfs.log")" mkfs_failed
debugfs -w -f - "$T/fs.img" > "$T/debugfs.log" 2>&1 << EOF || fail "$(head -1 "$T/debugfs.log")" debugfs_names
write $T/hello /abc
write $T/hello /keep
EOF
at="$(python3 -c 'import sys; d=open(sys.argv[1],"rb").read(); print(d.find(b"\x03\x01abc"))' "$T/fs.img")"
[ "$at" -gt 0 ] || fail "the entry for /abc was not found on the volume" name_entry_unknown
printf 'a/c' | dd of="$T/fs.img" bs=1 seek=$((at + 2)) conv=notrunc status=none
python3 "scripts/dev/ext4-leaf-recsum.py" "$T/fs.img" $((at / 4096)) 2 || fail "the leaf checksum could not be rewritten" name_recsum_failed
(cd "$T" && "$EX" walk) > "$T/walk.txt" 2> "$T/walk.err"
awk '{print $1}' "$T/walk.txt" | grep -qx '/keep' || fail "$(head -1 "$T/walk.err")" names_walk_lost_keep
awk '{print $1}' "$T/walk.txt" | grep -q '^/a/c$' && fail "a name with '/' was listed" slash_name_listed

echo "ext4_fault=ok"
