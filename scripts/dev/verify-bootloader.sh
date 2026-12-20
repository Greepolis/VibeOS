#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Build and run the bootloader's host tests, for a sabotage case in boot/:
#
#     SABOTAGE_VERIFY="bash scripts/dev/verify-bootloader.sh" python3 scripts/dev/sabotage.py ...
set -u
cd "$(dirname "$0")/../.." || exit 1

BUILD="${1:-build-gcc-Release}"

if ! cmake --build "$BUILD" --target vibeos_bootloader_tests -j8 > /tmp/verify-bootloader-build.log 2>&1; then
    echo "BUILD_FAILED (see /tmp/verify-bootloader-build.log)"
    exit 1
fi
if ! out="$("./$BUILD/vibeos_bootloader_tests" 2>&1)"; then
    echo "$out" | grep -E '^FAIL' | head -2
    exit 1
fi
echo "reason=host_tests_pass"
