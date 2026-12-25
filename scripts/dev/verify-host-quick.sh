#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Build, and run the host tests alone: a second, not nine.
#
#     SABOTAGE_VERIFY="bash scripts/dev/verify-host-quick.sh" python3 scripts/dev/sabotage.py ...
#
# verify-host.sh also runs the lock, memory and GUI tortures, which is right
# for a case in the code they cover and eight seconds of nothing for a case in
# a syscall handler - and a case file is a dozen of those. Use this one when
# the test a case aims at is in vibeos_kernel_tests; use verify-host.sh when
# it is a torture's, and before believing a whole file.
set -uo pipefail
cd "$(dirname "$0")/../.." || exit 1

BUILD="${1:-build-gcc-Release}"

if ! cmake --build "$BUILD" --target vibeos_kernel_tests -j8 > /tmp/verify-host-build.log 2>&1; then
    echo "BUILD_FAILED (see /tmp/verify-host-build.log)"
    exit 1
fi
# The suite takes seconds. One that has not ended in sixty is a guard whose
# removal loops: said here, not at sabotage.py's five minutes.
# A test that a removed guard sends round for ever prints as it goes: kept whole,
# one filled the machine's memory (7.5 GB) before its time was up.
MAX_OUT=4000000
out="$(timeout -k 5 60 "./$BUILD/vibeos_kernel_tests" 2>&1 | head -c "$MAX_OUT")"
rc=$?
if [ "$rc" = 124 ] || [ "$rc" = 137 ]; then
    echo "FAIL:host tests still running after 60 s"
    exit 1
fi
if [ "$rc" != 0 ]; then
    echo "$out" | grep -E '^FAIL' | head -2
    echo "$out" | grep -qE '^FAIL' || echo "FAIL:host tests ended with status $rc and no failed check"
    exit 1
fi
echo "reason=host_tests_pass"
