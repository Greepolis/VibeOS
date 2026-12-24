#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# The verify step for sabotage runs: build, boot, report the gate's own reason.
#
# It lives in the repo rather than in /tmp because it did not survive there.
# A sabotage run whose verify script is missing scores every case red - which
# looks exactly like every case working, and is the one failure this whole
# exercise exists to catch. The reason line is printed on purpose: a case that
# goes red with no reason has proved nothing, and that has to be visible.
set -u
cd "$(dirname "$0")/../.." || exit 1

BUILD="${1:-build-gcc-Release}"
# With VIBEOS_SMOKE_ID set, several run at once, each in a copy of the tree.
ID="${VIBEOS_SMOKE_ID:-0}"
SFX=""
[ "$ID" = 0 ] || SFX="-$ID"
LOG="/tmp/verify-boot-build$SFX.log"

if ! cmake --build "$BUILD" -j8 > "$LOG" 2>&1; then
    echo "BUILD_FAILED (see $LOG)"
    exit 1
fi

# 300, the gate's own budget. A boot alone on the machine takes about ninety
# seconds (five to the kernel, fifty in the services and self-tests, twenty in
# the corpus), and at 150 that left no room for a busy host: with a recursive
# grep running over the build tree a boot took over three minutes and read as
# `missing:CLI_READY verdict=guest_still_talking` - a failure that was only
# this number. A boot that passes stops when it has, so the larger budget
# costs a failing case only.
# The last verdict is moved aside, so a gate that dies cannot leave it to be read.
[ -f "qemu-cli-summary$SFX.txt" ] && mv -f "qemu-cli-summary$SFX.txt" "qemu-cli-summary$SFX.prev.txt"
python3 scripts/qemu-cli-smoke-linux.py "$BUILD" 300 > /dev/null 2>&1
grep -o '^reason=.*' "qemu-cli-summary$SFX.txt" | cut -c1-110
grep -q cli_and_network_verified "qemu-cli-summary$SFX.txt"
