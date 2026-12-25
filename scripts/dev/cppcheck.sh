#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Cppcheck over the portable kernel.
#
#     scripts/dev/cppcheck.sh [--sarif <file>] [file.c ...]
#
# Cppcheck does not compile: it reads the source with its own parser and its
# own value tracking, so it reports out-of-bounds indices and uninitialised
# reads that a compiler-based analyser misses when a macro or a configuration
# hides them - and misses things they see. It is a second opinion, not a third
# copy of clang.
#
# Same file set and known-file format as clang-analyze.sh. Prints each finding
# as file:line:col: warning: ... [id], then `cppcheck=ok` or
# `cppcheck=FAIL findings=<n>`; with --sarif, writes what it printed as SARIF
# (scripts/dev/findings-to-sarif.py).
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

command -v cppcheck > /dev/null || { echo "cppcheck=FAIL reason=no_cppcheck"; exit 2; }

known=scripts/dev/cppcheck-known.txt

# warning, portability and the default errors. style and performance are
# opinions about how the code reads; missingInclude is cppcheck not finding
# the freestanding headers, which it does not need to judge this code.
out=$(mktemp)
found=$(mktemp)
# A file to a core: one after another they took eleven minutes, and were the
# last of the analysers to end by nine. Sorted, so that what is printed does
# not depend on which ended first.
# shellcheck disable=SC2086
cppcheck -j "$(nproc)" --quiet --std=c11 --enable=warning,portability \
    --inline-suppr --suppress=missingIncludeSystem --suppress=unknownMacro \
    -Iinclude -Ikernel -Ikernel/abi/linux \
    --template='{file}:{line}:{column}: warning: {message} [{id}]' \
    $files 2> "$out"

n=0
while IFS= read -r line; do
    [ -n "$line" ] || continue
    f=${line%%:*}
    checker=$(echo "$line" | sed -n 's/.*\[\([a-zA-Z0-9_]*\)\]$/\1/p')
    nk=$(grep -c "^$f: $checker: " "$known" 2>/dev/null)
    if [ "${nk:-0}" -ge 1 ] &&
       [ "$(grep "^$f:" "$out" | grep -c "\[$checker\]\$")" -le "$nk" ]; then
        continue
    fi
    echo "$line"
    echo "$line" >> "$found"
    n=$((n + 1))
done < <(grep ': warning: ' "$out" | sort)
rm -f "$out"
[ -n "$sarif" ] && python3 scripts/dev/findings-to-sarif.py cppcheck "$found" "$sarif"
rm -f "$found"
nfiles=$(echo "$files" | wc -w)
if [ $# -eq 0 ] && [ "$nfiles" -lt 80 ]; then
    echo "cppcheck=FAIL reason=scanned_too_little files=$nfiles floor=80"
    exit 1
fi
if [ "$n" -eq 0 ]; then
    echo "cppcheck=ok files=$nfiles"
    exit 0
fi
echo "cppcheck=FAIL findings=$n"
exit 1
