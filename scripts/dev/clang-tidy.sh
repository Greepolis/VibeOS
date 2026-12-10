#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# clang-tidy's bugprone and CERT checks over the portable kernel.
#
#     scripts/dev/clang-tidy.sh [--sarif <file>] [file.c ...]
#
# clang-analyzer-* is off here: scripts/dev/clang-analyze.sh runs those paths
# already. What is left are the local patterns - a sizeof of a pointer where
# the object was meant, a suspicious memset, a signed char used as an index,
# an integer widened after the multiplication that overflowed.
#
# Same file set, flags and known-file format as clang-analyze.sh. Prints each
# finding as file:line:col: warning: ... [check], then `clang-tidy=ok` or
# `clang-tidy=FAIL findings=<n>`; with --sarif, writes what it printed as
# SARIF for code scanning (scripts/dev/findings-to-sarif.py).
set -u
cd "$(dirname "$0")/../.." || exit 1

sarif=""
if [ "${1:-}" = "--sarif" ]; then
    sarif="${2:?--sarif needs a file}"
    shift 2
fi
if [ $# -gt 0 ]; then
    files="$*"
else
    files=$(find kernel -name '*.c' -not -path 'kernel/arch/*' | sort)
fi

TIDY=${CLANG_TIDY:-clang-tidy}
command -v "$TIDY" > /dev/null || { echo "clang-tidy=FAIL reason=no_clang_tidy"; exit 2; }

# Off, each for a reason that holds for the whole tree:
#  easily-swappable-parameters - every (dst, src, len) signature in a kernel
#  reserved-identifier, cert-dcl37-c, cert-dcl51-cpp - the kernel defines
#    memcpy and friends itself, and include guards with leading underscores
#  narrowing-conversions - deliberate in every register and descriptor write
#  cert-err33-c - names libc functions whose results matter; there is no libc
#  assignment-in-if-condition - a style, not a defect
# and after the first run over the tree (2026-12-10, 212 findings, every one
# read):
#  implicit-widening-of-multiplication-result - 131, all a 32-bit count times
#    a 32-bit size that the format or a bound keeps small, used as an offset
#  casting-through-void - 34, the kernel's (T *)(void *) is how it says "this
#    memory is reinterpreted on purpose"
#  branch-clone - 14, all an if/else-if chain where two refusals share one
#    errno, or a switch whose default names its own case; never copy-paste
#  multi-level-implicit-pointer-conversion - 5, a void ** to a page allocator
#  cert-dcl16-c - 4, a lower-case `l` suffix: a style, not a defect
checks='-*,bugprone-*,cert-*'
checks="$checks,-bugprone-implicit-widening-of-multiplication-result"
checks="$checks,-bugprone-casting-through-void,-bugprone-branch-clone"
checks="$checks,-bugprone-multi-level-implicit-pointer-conversion,-cert-dcl16-c"
checks="$checks,-bugprone-easily-swappable-parameters,-bugprone-reserved-identifier"
checks="$checks,-cert-dcl37-c,-cert-dcl51-cpp,-bugprone-narrowing-conversions"
checks="$checks,-cert-err33-c,-bugprone-assignment-in-if-condition"

known=scripts/dev/clang-tidy-known.txt

n=0
out=$(mktemp)
found=$(mktemp)
for f in $files; do
    "$TIDY" --quiet --checks="$checks" "$f" -- \
        -std=c11 -Iinclude -Ikernel -Ikernel/abi/linux > "$out" 2>&1
    if grep -q ': error: ' "$out"; then
        grep -m2 ': error: ' "$out"
        echo "clang-tidy=FAIL reason=does_not_compile:$f"
        rm -f "$out" "$found"
        exit 2
    fi
    # Only findings in the file itself: a header is reported once, from
    # whichever file included it first, which is no stable place to triage it.
    # clang-tidy prints absolute paths. The first version of this script
    # matched "^$f:" against them, kept nothing, and reported a clean tree of
    # 133 files - found only because a planted defect came back ok.
    mine=$(grep ': warning: ' "$out" | sed "s|^$PWD/||" | grep "^$f:")
    while IFS= read -r line; do
        [ -n "$line" ] || continue
        checker=$(echo "$line" | sed -n 's/.*\[\([a-zA-Z0-9_.,-]*\)\]$/\1/p')
        nk=$(grep -c "^$f: $checker: " "$known" 2>/dev/null)
        if [ "${nk:-0}" -ge 1 ] &&
           [ "$(echo "$mine" | grep -c "\[$checker\]\$")" -le "$nk" ]; then
            continue
        fi
        echo "$line"
        echo "$line" >> "$found"
        n=$((n + 1))
    done <<< "$mine"
done
rm -f "$out"
[ -n "$sarif" ] && python3 scripts/dev/findings-to-sarif.py clang-tidy "$found" "$sarif"
rm -f "$found"
nfiles=$(echo "$files" | wc -w)
if [ $# -eq 0 ] && [ "$nfiles" -lt 80 ]; then
    echo "clang-tidy=FAIL reason=scanned_too_little files=$nfiles floor=80"
    exit 1
fi
if [ "$n" -eq 0 ]; then
    echo "clang-tidy=ok files=$nfiles"
    exit 0
fi
echo "clang-tidy=FAIL findings=$n"
exit 1
