#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Build and run vsh's language tests alone: for sabotage cases aimed at them.
set -u
cd "$(dirname "$0")/../.." || exit 1

BUILD="${1:-build-gcc-Release}"

if ! cmake --build "$BUILD" --target vibeos_vsh_tests vibeos_vsh_edit_tests vibeos_vsh vibeos_vshjobs -j8 > /tmp/verify-vsh-build.log 2>&1; then
    echo "BUILD_FAILED (see /tmp/verify-vsh-build.log)"
    exit 1
fi
out="$("./$BUILD/vibeos_vsh_tests" 2>&1)"
rc=$?
if [ "$rc" -ne 0 ]; then
    echo "$out" | grep -E '^FAIL' | head -2
    [ -n "$(echo "$out" | grep -E '^FAIL')" ] || echo "FAIL: vibeos_vsh_tests ended with status $rc and no FAIL line"
    exit 1
fi
edit="$("./$BUILD/vibeos_vsh_edit_tests" 2>&1)"
if [ $? -ne 0 ]; then
    echo "$edit" | grep -E '^FAIL' | head -2
    [ -n "$(echo "$edit" | grep -E '^FAIL')" ] || echo "FAIL: vibeos_vsh_edit_tests ended with no FAIL line"
    exit 1
fi
got="$("./$BUILD/vibeos_vsh" tests/vsh/exec.vsh "$PWD/$BUILD/vibeos_vsh" 2>/dev/null | diff --strip-trailing-cr tests/vsh/exec-expected.txt - | head -3)"
if [ -n "$got" ]; then
    echo "FAIL:exec.vsh $got"
    exit 1
fi
if ! got="$(bash tests/vsh/memory.sh "./$BUILD/vibeos_vsh")"; then
    echo "$got"
    exit 1
fi
jobs="$(timeout 200 "./$BUILD/vibeos_vshjobs" "$PWD/$BUILD/vibeos_vsh" 2>&1 | tail -1)"
case "$jobs" in
    VSHJOBS_OK*) ;;
    *) echo "FAIL:vshjobs $jobs"; exit 1 ;;
esac
echo "reason=host_tests_pass"
