#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# reinstall-boot-test.py for a sabotage case of giano-reinstall (F4 step 7). The
# images are made from scripts/ as it stands, so nothing is built.
#
#     SABOTAGE_VERIFY="bash scripts/dev/verify-reinstall.sh" python3 scripts/dev/sabotage.py ...
cd "$(dirname "$0")/../.." || exit 1
if ! out="$(timeout 900 python3 scripts/dev/reinstall-boot-test.py "${1:-build-gcc-Release}" 2>&1)"; then
    echo "FAIL:reinstall $(echo "$out" | tail -1 | cut -c1-200)"
    exit 1
fi
echo "reason=host_tests_pass"
