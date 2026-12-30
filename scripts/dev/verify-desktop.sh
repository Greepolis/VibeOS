#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Build, then log in to a graphic session in the guest: a sabotage case's verdict on
# what the desktop needs (docs/ui-design/desktop-environments.md, DE2).
#
#   verify-desktop.sh [build dir]      DESKTOP=<what desktop-build.sh made>
set -u
cd "$(dirname "$0")/../.." || exit 2
B=${1:-build-gcc-Release}
cmake --build "$B" > "$B/desktop-build.out" 2>&1 || { echo "reason=nobuild"; tail -3 "$B/desktop-build.out"; exit 1; }
out=$(python3 scripts/dev/compositor-test.py session "$B" "${DESKTOP:-$HOME/de1-build}" 2>&1)
rc=$?
echo "reason=$(echo "$out" | grep '^compositor=' | head -1)"
exit $rc
