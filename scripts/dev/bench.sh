#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# How long the kernel's ordinary work takes (tests/bench/bench.c, issue #85).
#
#     scripts/dev/bench.sh <build-dir> [boots] [suite ...]    in the guest, 3 boots
#     scripts/dev/bench.sh --host [runs] [suite ...]          on this Linux
#
# Suites: sched vm tmpfs root fat net event; all of them by default. Boots go one after the
# other: two at once would measure each other. Every measurement of the series
# goes to one file, <build-dir>/bench/<commit>-<time>.jsonl (bench-host/ for the
# host), whose first line says what it was measured on. bench-compare.py prints
# such a file, and compares two made the same way.
#
# Never run by a gate, and no time is a failure here: this fails if a
# measurement is missing or its work came out wrong.
set -u
cd "$(dirname "$0")/../.." || exit 1

B="${1:?usage: bench.sh <build-dir>|--host [boots] [suite ...]}"
shift
RUNS=3
case "${1:-}" in [0-9]*) RUNS="$1"; shift ;; esac
SUITES="${*:-sched vm tmpfs root fat net event}"
for s in $SUITES; do
    case "$s" in sched|vm|tmpfs|root|fat|net|event) ;; *) echo "bench=FAIL reason=no_such_suite:$s"; exit 2 ;; esac
done
MUSL="$(command -v musl-gcc)" || { echo "bench=FAIL reason=musl-gcc_missing"; exit 2; }

COMMIT="$(git rev-parse --short=8 HEAD 2>/dev/null || echo unknown)"
git diff --quiet HEAD 2>/dev/null || COMMIT="$COMMIT-dirty"
if [ "$B" = --host ]; then OUT=bench-host; else OUT="$B/bench"; fi
mkdir -p "$OUT" || exit 1
"$MUSL" -static -O2 -o "$OUT/bench" tests/bench/bench.c \
    -idirafter /usr/include -idirafter "/usr/include/$(uname -m)-linux-gnu" || exit 1
FILE="$OUT/$COMMIT-$(date +%Y%m%d-%H%M%S).jsonl"
LOGS="$(mktemp -d)"

CPU="$(sed -n 's/^model name[^:]*: *//p' /proc/cpuinfo | head -1)"
if [ "$B" = --host ]; then
    WHERE="kernel=$(uname -sr)|cpus=$(nproc)|mode=host|ram=$(sed -n 's/^MemTotal: *//p' /proc/meminfo)"
else
    WHERE="kernel=vibeos|cpus=${VIBEOS_SMOKE_CPUS:-4}|mode=tcg|ram=512M|disk=${VIBEOS_SMOKE_DISK:-virtio}"
    WHERE="$WHERE|qemu=$(qemu-system-x86_64 --version | sed -n 's/^QEMU emulator version \([^ ]*\).*/\1/p')"
    WHERE="$WHERE|build=$(sed -n 's/^CMAKE_BUILD_TYPE:[A-Z]*=//p' "$B/CMakeCache.txt")"
    mkdir -p "$B/corpus/ltp"
    for s in $SUITES; do cp "$OUT/bench" "$B/corpus/ltp/bench_$s" || exit 1; done
fi

for run in $(seq 1 "$RUNS"); do
    if [ "$B" = --host ]; then
        for s in $SUITES; do "$OUT/bench" "$s"; done > "$LOGS/$run" 2>&1
    else
        # The boot's own checks are not this script's subject, but a boot that
        # ended early leaves suites out, and that is said below.
        VIBEOS_SMOKE_LTP="$(for s in $SUITES; do printf 'bench_%s ' "$s"; done)" \
            python3 scripts/qemu-cli-smoke-linux.py "$B" 600 > /dev/null 2>&1
        cp qemu-cli-serial.log "$LOGS/$run"
    fi
    echo "run $run of $RUNS: $(grep -ac 'BENCH suite=' "$LOGS/$run") measurements"
done
[ "$B" = --host ] || for s in $SUITES; do rm -f "$B/corpus/ltp/bench_$s"; done
python3 scripts/dev/bench-compare.py --collect "$FILE" "commit=$COMMIT|host_cpu=$CPU|$WHERE" "$SUITES" "$LOGS"/* || exit 1
python3 scripts/dev/bench-compare.py "$FILE"
echo "bench=ran file=$FILE"
