#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# user32's windows and messages on the host, with the address and undefined-behaviour
# sanitizers: what the sabotage cases of user32-window.txt are judged by. Seconds.
#
#     bash scripts/dev/verify-window.sh
set -uo pipefail
cd "$(dirname "$0")/../.." || exit 1
d=$(mktemp -d) || exit 1
trap 'rm -f "$d/w"; rmdir "$d"' EXIT
if ! gcc -std=gnu11 -g -O1 -Wall -Wextra -Werror -Wno-error=unused-function -Wno-error=unused-variable \
    -fsanitize=address,undefined -fno-sanitize-recover=undefined -Iuser/win/include -Iinclude \
    tests/win/window_tests.c user/win/user32/window.c user/win/kernel32/con_input.c -lpthread -o "$d/w" 2> "$d.log"; then
    echo "BUILD_FAILED (see $d.log)"
    exit 1
fi
rm -f "$d.log"
out=$(timeout -k 5 60 "$d/w" 2>&1)
rc=$?
if [ "$rc" != 0 ]; then
    echo "$out" | grep -E '^FAIL|ERROR: |runtime error' | head -2
    echo "FAIL: window tests ended with status $rc"
    exit 1
fi
echo "window=ok"
