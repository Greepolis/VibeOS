#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# What the portable layers cost by themselves (tests/bench/bench_layers.c,
# issue #85): swap nearly full, memory in pieces, the log disk by its size,
# exFAT and NTFS. On this machine, not in the guest, in about half a minute.
#
#     scripts/dev/bench-layers.sh <build-dir>
#
# The volumes are mkfs.exfat's and mkntfs's, and NTFS's files ntfscp's.
set -u
cd "$(dirname "$0")/../.." || exit 1
B="${1:?usage: bench-layers.sh <build-dir>}"
for t in mkfs.exfat mkntfs ntfscp cc; do
    command -v "$t" > /dev/null || { echo "bench_layers=FAIL reason=${t}_missing"; exit 2; }
done
W="$(mktemp -d)" || exit 1
trap 'rm -f "$W"/*; rmdir "$W"' EXIT

cc -O2 -Wall -Wextra -Iinclude -o "$W/bench_layers" tests/bench/bench_layers.c \
    -Wl,--start-group "$B/libvibeos_kernel_core.a" -Wl,--end-group || exit 1

truncate -s 128M "$W/exfat" "$W/ntfs"
mkfs.exfat -c 4K "$W/exfat" > /dev/null || exit 1
mkntfs -F -Q -c 4096 "$W/ntfs" > /dev/null 2>&1 || exit 1
python3 -c 'import sys
sys.stdout.buffer.write(bytes(((o * 7) ^ (o >> 12)) & 0xFF for o in range(4 << 20)))' > "$W/data" || exit 1
for f in whole pieces; do
    ntfscp "$W/ntfs" "$W/data" "$f" > /dev/null 2>&1 || { echo "bench_layers=FAIL reason=ntfscp"; exit 1; }
done
cp "$W/ntfs" "$W/ntfs-many"
echo x > "$W/data"
for i in $(seq 1 200); do
    ntfscp -q "$W/ntfs-many" "$W/data" "f$i" > /dev/null 2>&1 || { echo "bench_layers=FAIL reason=ntfscp"; exit 1; }
done
"$W/bench_layers" "$W/exfat" "$W/ntfs" "$W/ntfs-many"
