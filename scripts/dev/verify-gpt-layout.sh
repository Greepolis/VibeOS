#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# The installed disk's GPT, written by the kernel's writer from
# scripts/disk-layout.txt, read back by sfdisk and checked by sgdisk
# (hierarchy F4 step 1). Usage: verify-gpt-layout.sh <build-dir>
# Prints reason=gpt_layout_verified or reason=<what differs>, and exits 1 then.
set -u
build=${1:-build-gcc-Release}
tool=$build/vibeos_gpt_layout
img=$(mktemp /tmp/vibeos-gpt-XXXXXX.img)
trap 'rm -f "$img"' EXIT
fail() { echo "reason=$1"; exit 1; }

[ -x "$tool" ] || fail gpt_tool_missing
# 4 GiB, sparse; the background is hostile, not zeros, so a field the writer
# forgets is not written for it by the file system.
truncate -s 4G "$img"
python3 - "$img" <<'PY'
import sys
with open(sys.argv[1], 'r+b') as f:
    f.write(b'\xe7' * (2 * 1024 * 1024))
    f.seek(-2 * 1024 * 1024, 2)
    f.write(b'\xe7' * (2 * 1024 * 1024))
PY
"$tool" "$img" scripts/disk-layout.txt || fail gpt_tool_refused

sgdisk -v "$img" 2>&1 | grep -q "No problems found" || { sgdisk -v "$img"; fail gpt_sgdisk_problems; }
got=$(sfdisk --json "$img") || fail gpt_sfdisk_cannot_read
python3 - "$got" <<'PY' || exit 1
import json, sys
t = json.loads(sys.argv[1])['partitiontable']
want = [('esp', 'C12A7328-F81F-11D2-BA4B-00A0C93EC93B', 64),
        ('giano-a', '4F68BCE3-E8CD-4DB1-96E7-FBCAF984B709', 768),
        ('giano-b', '4F68BCE3-E8CD-4DB1-96E7-FBCAF984B709', 768),
        ('data', '0FC63DAF-8483-4772-8E79-3D69D8477DE4', None)]
def bad(r):
    print('reason=' + r); sys.exit(1)
if t.get('label') != 'gpt': bad('gpt_not_gpt')
p = t['partitions']
if len(p) != len(want): bad('gpt_partition_count')
end = 2048
for e, (name, typ, mib) in zip(p, want):
    if e.get('name') != name: bad('gpt_name_' + name)
    if e['type'].upper() != typ: bad('gpt_type_' + name)
    if e['start'] != end or e['start'] % 2048: bad('gpt_start_' + name)
    if mib is not None and e['size'] != mib * 2048: bad('gpt_size_' + name)
    end = e['start'] + e['size']
if end > t['lastlba'] + 1: bad('gpt_past_last_usable')
if len({e['uuid'] for e in p}) != len(p): bad('gpt_uuid_repeated')
PY

# Sizes past what the parser takes are refused, however the product wraps, and
# the largest that fits is taken (#325).
sized() { sed "s/^giano-a .*/giano-a system $1/" scripts/disk-layout.txt > "$img.txt"; "$tool" "$img" "$img.txt" 2>&1; }
trap 'rm -f "$img" "$img.txt"' EXIT
grep -q '^giano-a ' scripts/disk-layout.txt || fail gpt_layout_has_no_giano_a
sized 18446744073709552616K | grep -q "bad size" || fail gpt_size_wrapped
sized 549755813889K | grep -q "bad size" || fail gpt_size_past_the_limit
sized 549755813888K | grep -q "does not fit" || fail gpt_largest_size
sized 2097152K | grep -q "name=giano-a .*sectors=4194304 " || fail gpt_size_in_k
echo "reason=gpt_layout_verified"
