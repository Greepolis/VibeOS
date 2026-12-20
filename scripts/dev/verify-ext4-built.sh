#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# The ext4 host verification after rebuilding its exercise: verify-ext4.sh
# runs the binary it finds, and a sabotage has to be compiled into it first.
B="${1:-build-gcc-Release}"
cmake --build "$B" --target vibeos_ext4_exercise > /dev/null 2>&1 || { echo "reason=exercise_did_not_build"; exit 1; }
exec bash scripts/dev/verify-ext4.sh "$B"
