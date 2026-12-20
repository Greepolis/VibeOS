#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# verify-gpt-layout.sh after rebuilding its tool, so a sabotage reaches it.
B="${1:-build-gcc-Release}"
cmake --build "$B" --target vibeos_gpt_layout > /dev/null 2>&1 || { echo "reason=gpt_tool_did_not_build"; exit 1; }
exec bash scripts/dev/verify-gpt-layout.sh "$B"
