#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# init's supervision on the host (tests/kernel/init_tests.c), for sabotage.
cd "$(dirname "$0")/../.." || exit 1
t=$(mktemp -d)
gcc -Wall -Wextra -O1 -fsanitize=address,undefined -DINIT_TEST=1 -o "$t/init" tests/kernel/init_tests.c user/prog/init.c 2> "$t/log" ||
    { echo BUILD_FAILED; grep error "$t/log"; exit 1; }
timeout 30 "$t/init" > "$t/out"; rc=$?
if [ "$rc" = 0 ]; then echo "reason=host_tests_pass"; else grep FAIL "$t/out" || echo "FAIL:init rc=$rc"; fi
rm -r "$t"
exit "$rc"
