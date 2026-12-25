#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# The verify step for sabotage runs whose cases are caught on the host.
#
# verify-boot.sh takes ninety seconds a case because it boots a virtual
# machine. The memory-manager cases do not need one: the logic they break is
# portable C, so the host tests and a short torture run score them in about a
# second, which is the difference between a case file that gets re-run and one
# that gets written once.
#
# It prints what failed, not just that something did. A case that goes red with
# no reason has proved nothing, and this project has scored a whole sabotage
# run green for exactly that reason - the verifier was missing and every case
# "passed".
set -uo pipefail
cd "$(dirname "$0")/../.." || exit 1

BUILD="${1:-build-gcc-Release}"

if ! cmake --build "$BUILD" -j8 > /tmp/verify-host-build.log 2>&1; then
    echo "BUILD_FAILED (see /tmp/verify-host-build.log)"
    exit 1
fi

# A test that a removed guard sends round for ever prints as it goes: kept whole,
# one filled the machine's memory (7.5 GB) before its time was up.
MAX_OUT=4000000
rc=0
if ! out="$(timeout -k 5 240 "./$BUILD/vibeos_kernel_tests" 2>&1 | head -c "$MAX_OUT")"; then
    echo "$out" | grep -E '^FAIL' | head -2
    rc=1
fi
# The file-lock table against its model (docs/abi/ L1 step 6): three seeds.
for seed in 1 2 3; do
    if ! out="$(timeout -k 5 240 "./$BUILD/vibeos_filelock_torture" "$seed" 3000 2>&1 | head -c "$MAX_OUT")"; then
        echo "$out" | grep -E '^FAIL' | head -1
        rc=1
        break
    fi
done
if ! out="$(timeout -k 5 240 "./$BUILD/vibeos_mm_torture" 3 4000 2>&1 | head -c "$MAX_OUT")"; then
    echo "$out" | grep -E '^FAIL' | head -1
    rc=1
fi
# The registry's core against its model (docs/abi/windows.md W8 step 2): two
# seeds, saves and loads included.
for seed in 1 2; do
    if ! out="$(timeout -k 5 240 "./$BUILD/vibeos_reg_torture" "$seed" 2000 2>&1 | head -c "$MAX_OUT")"; then
        echo "$out" | grep -E '^FAIL' | head -1
        rc=1
        break
    fi
done
# The GUI's torture too (C7): its thread phase is the only host-side check that
# can see the GUI's lock go missing.
if ! out="$(timeout -k 5 240 "./$BUILD/vibeos_gui_torture" 1 300 4 2>&1 | head -c "$MAX_OUT")"; then
    echo "$out" | grep -E '^FAIL' | head -1
    rc=1
fi
if [ "$rc" -eq 0 ]; then
    echo "reason=host_tests_and_torture_pass"
fi
exit "$rc"
