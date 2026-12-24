#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# clang's static analyzer over the portable kernel, a file to a core at a time.
#
#     scripts/dev/clang-analyze.sh [--sarif <dir>] [file.c ...]
#
# Path-sensitive: it follows a value down a branch, which is what finds a
# pointer checked in one arm and used in the other, a read of a variable one
# path never set, a division one path leaves at zero. CodeQL reports patterns
# across the tree; this reports paths through one function. They overlap less
# than their names suggest.
#
# Without arguments it analyses every C file under kernel/ except the x86-64
# architecture, whose inline assembly and fixed addresses are most of what it
# would report. Prints each finding as file:line: warning, then
# `clang-analyze=ok` or `clang-analyze=FAIL findings=<n>`; with --sarif, also
# writes one SARIF file per source for code scanning to take.
#
# It was admitted the way CodeQL was (.github/workflows/codeql.yml): by
# planting a fault and seeing it reported. See the note in
# docs/implementation_progress/ about what it caught and what it did not.
set -u
cd "$(dirname "$0")/../.." || exit 1

sarif=""
if [ "${1:-}" = "--sarif" ]; then
    sarif="${2:?--sarif needs a directory}"
    mkdir -p "$sarif"
    shift 2
fi
if [ $# -gt 0 ]; then
    files="$*"
else
    files=$(find kernel -name '*.c' -not -path 'kernel/arch/*' | sort)
fi

CC=${CLANG:-clang}
command -v "$CC" > /dev/null || { echo "clang-analyze=FAIL reason=no_clang"; exit 2; }

# Findings that have been read and are not defects, one a line as
# "<file>: <checker>: <why>". Matched by file and checker, not by line, so an
# edit above one does not bring it back; a second finding of the same checker
# in the same file is new and is reported.
known=scripts/dev/clang-analyze-known.txt

n=0
dir=$(mktemp -d)
trap 'rm -rf "$dir"' EXIT

# One file's analysis, its output and then its exit status kept under its name:
# they run side by side, and are read below in the order of the list.
analyse_one() {
    local f=$1 name
    name=$(echo "$f" | tr '/' '_')
    # unix.* is off: there is no malloc, no FILE and no fork in a kernel, and
    # its API checkers have nothing to say about ours. core, deadcode and
    # security stay.
    "$CC" --analyze -std=c11 -Iinclude -Ikernel -Ikernel/abi/linux \
        -Xclang -analyzer-disable-checker -Xclang unix \
        -Xclang -analyzer-output=text -o /dev/null "$f" > "$dir/$name" 2>&1
    echo $? > "$dir/$name.rc"
    if [ -n "$sarif" ]; then
        "$CC" --analyze -std=c11 -Iinclude -Ikernel -Ikernel/abi/linux \
            -Xclang -analyzer-disable-checker -Xclang unix \
            -Xclang -analyzer-output=sarif -o "$sarif/$name.sarif" "$f" > /dev/null 2>&1
    fi
}
export -f analyse_one
export CC dir sarif
# shellcheck disable=SC2086
printf '%s\n' $files | xargs -P "$(nproc)" -I{} bash -c 'analyse_one "$1"' _ {}

for f in $files; do
    out=$dir/$(echo "$f" | tr '/' '_')
    if [ ! -f "$out.rc" ]; then
        echo "clang-analyze=FAIL reason=not_analysed:$f"
        exit 2
    fi
    while IFS= read -r line; do
        [ -n "$line" ] || continue
        checker=$(echo "$line" | sed -n 's/.*\[\([a-zA-Z0-9_.]*\)\]$/\1/p')
        if [ -f "$known" ] && [ "$(grep -c "^$f: $checker: " "$known")" -ge 1 ] &&
           [ "$(grep ': warning: ' "$out" | grep -c "\[$checker\]\$")" -le "$(grep -c "^$f: $checker: " "$known")" ]; then
            continue
        fi
        echo "$line"
        n=$((n + 1))
    done < <(grep ': warning: ' "$out")
    if grep -q ': error: ' "$out"; then
        grep -m2 ': error: ' "$out"
        echo "clang-analyze=FAIL reason=does_not_compile:$f"
        exit 2
    fi
    if [ "$(cat "$out.rc")" -ne 0 ]; then
        tail -3 "$out"
        echo "clang-analyze=FAIL reason=clang_failed:$f"
        exit 2
    fi
done
# Without arguments, a run over a handful of files is a find that stopped
# matching, not a clean tree (external review, 2026-10-07).
nfiles=$(echo "$files" | wc -w)
if [ $# -eq 0 ] && [ "$nfiles" -lt 80 ]; then
    echo "clang-analyze=FAIL reason=scanned_too_little files=$nfiles floor=80"
    exit 1
fi
if [ "$n" -eq 0 ]; then
    echo "clang-analyze=ok files=$nfiles"
    exit 0
fi
echo "clang-analyze=FAIL findings=$n"
exit 1
