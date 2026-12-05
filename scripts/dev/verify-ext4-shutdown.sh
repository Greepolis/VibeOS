#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# A clean shutdown against a cut (docs/filesystems/hierarchy/f3.md step 2).
#
#   scripts/dev/verify-ext4-shutdown.sh [build-dir]
#
# mkfs.ext4 makes a volume; the driver mounts it writable, creates a file and
#
#   - shuts it down: dumpe2fs must say "clean" with no needs_recovery, e2fsck
#     -fn must agree, and a create after the shutdown must have been refused
#     (the exerciser checks that);
#   - or settles it and stops, as a cut after the end of userland does:
#     dumpe2fs must say "not clean" - the volume was never let go of - and
#     still need no replay, because the log was emptied.
#
# dumpe2fs is the judge because it is not ours. Prints ext4_shutdown=ok,
# =skip reason=..., or =FAILED reason=...

set -u
B="${1:-build-gcc-Release}"
cd "$(dirname "$0")/../.." || exit 2
EX="$(cd "$B" && pwd)/vibeos_ext4_exercise"

fail() {
    echo "FAIL:ext4_shutdown $2 - $1"
    echo "ext4_shutdown=FAILED reason=$2"
    exit 1
}
for tool in mkfs.ext4 e2fsck dumpe2fs; do
    command -v "$tool" > /dev/null 2>&1 || { echo "ext4_shutdown=skip reason=no_$tool"; exit 0; }
done
cmake --build "$B" --target vibeos_ext4_exercise > /dev/null 2>&1 || true
[ -x "$EX" ] || fail "no exerciser at $EX" exercise_not_built

T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT

state_of() {
    dumpe2fs -h "$1" 2> /dev/null | sed -n 's/^Filesystem state: *//p'
}
features_of() {
    dumpe2fs -h "$1" 2> /dev/null | sed -n 's/^Filesystem features: *//p'
}

for mode in shutdown cut; do
    mkdir -p "$T/$mode"
    truncate -s 16M "$T/$mode/fs.img"
    mkfs.ext4 -q -F -b 4096 -O metadata_csum "$T/$mode/fs.img" > "$T/mkfs.log" 2>&1 ||
        fail "$(head -1 "$T/mkfs.log")" mkfs_failed
    [ "$(state_of "$T/$mode/fs.img")" = "clean" ] || fail "mkfs's volume is not clean" mkfs_not_clean
    (cd "$T/$mode" && "$EX" "$mode") > "$T/$mode/ex.log" 2>&1 ||
        fail "$(grep -m1 FAIL "$T/$mode/ex.log")" "${mode}_exercise_failed"
    case "$(features_of "$T/$mode/fs.img")" in
        *needs_recovery*) fail "$mode left a log to replay" "${mode}_needs_recovery" ;;
    esac
done

s="$(state_of "$T/shutdown/fs.img")"
[ "$s" = "clean" ] || fail "after a shutdown the state is '$s'" shutdown_not_clean
e2fsck -fn "$T/shutdown/fs.img" > "$T/fsck.log" 2>&1 || fail "$(sed -n 2p "$T/fsck.log")" shutdown_fsck
s="$(state_of "$T/cut/fs.img")"
[ "$s" = "not clean" ] || fail "after a cut the state is '$s'" cut_reads_clean

echo "ext4_shutdown=ok"
