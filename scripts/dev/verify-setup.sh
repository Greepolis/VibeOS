#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# setup-test.py for a sabotage case of the guided installation (hierarchy F4).
#
#     SABOTAGE_VERIFY="bash scripts/dev/verify-setup.sh" python3 scripts/dev/sabotage.py ...
cd "$(dirname "$0")/../.." || exit 1
if ! out="$(timeout 100 python3 scripts/dev/setup-test.py 2>&1)"; then
    echo "FAIL:setup $(echo "$out" | tail -1 | cut -c1-200)"
    exit 1
fi
echo "reason=host_tests_pass"
