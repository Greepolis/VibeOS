#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Build the image and run install-boot-test.py, for a sabotage case of what an
# installed disk does (hierarchy F4 step 3):
#
#     SABOTAGE_VERIFY="bash scripts/dev/verify-install-boot.sh" python3 scripts/dev/sabotage.py ...
set -u
cd "$(dirname "$0")/../.." || exit 1

BUILD="${1:-build-gcc-Release}"
LOG=$(mktemp)
if ! cmake --build "$BUILD" -j8 > "$LOG" 2>&1; then
    echo "BUILD_FAILED"
    grep -E "error|undefined" "$LOG" | head -5
    exit 1
fi
if ! out="$(python3 scripts/dev/install-boot-test.py "$BUILD" 2>&1)"; then
    echo "$out" | grep "^install-boot=" | sed 's/^/FAIL:/'
    exit 1
fi
echo "reason=host_tests_pass"
