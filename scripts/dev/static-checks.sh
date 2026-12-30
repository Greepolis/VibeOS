#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# The repository's own checks, the ones that read the tree rather than run it.
#
#   scripts/dev/static-checks.sh [build-dir]
#
# Prints each check's verdict line and exits non-zero if any says FAIL, or if a
# check printed no verdict at all. With a build directory, also runs the module
# check, which reads the objects; without one that check is skipped and says so.
#
# These lived inside check.sh and ran only on a developer's machine: no workflow
# called any of them, so a change that broke one could merge with every CI job
# green (external review, 2026-10-07). check.sh and the CI both call this file
# now, so the list cannot be kept in two places and drift.
#
# Why each check exists is written at the top of the check itself, and here
# where it is not obvious from the name.
set -uo pipefail
cd "$(dirname "$0")/../.." || exit 1

d="${1:-}"
bad=0
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
n=0
names=()

# run <verdict-name> <command...>: start it, four at a time - each only reads
# the tree, and none reads what another prints. judge_all prints the verdict
# lines in the order they were started; a check that left none is judged by
# its empty line, as one that printed nothing.
run() {
    local name="$1"
    shift
    while [ "$(jobs -rp | wc -l)" -ge 4 ]; do
        wait -n || true
    done
    names[n]="$name"
    "$@" > "$out/$n" 2>&1 &
    n=$((n + 1))
}

judge_all() {
    local i name line
    wait
    for ((i = 0; i < n; i++)); do
        name="${names[i]}"
        line=$(tail -1 "$out/$i")
        echo "$line"
        case "$line" in
            "$name"=ok*|"$name"=skip*) ;;
            *) bad=1
               case "$line" in "$name"=*) ;; *) echo "  $name printed no verdict" ;; esac ;;
        esac
    done
}

# The memory manager's layering, checked by the build rather than by review:
# one place decides what an address space owns.
run mm-layering            bash scripts/dev/check-mm-layering.sh
# Two checks about the checks: an assertion nobody proved can fire, and a
# counter nothing increments. VIBEOS_BLK_TIMEOUT was both at once.
run assertions-covered     python3 scripts/dev/check-assertions-covered.py
run counters-produced      python3 scripts/dev/check-counters-produced.py
# A MUSTBEZERO counter the gate never reads is green by construction.
run mustbezero-asserted    python3 scripts/dev/check-mustbezero-asserted.py
# Every module gets an intensive nightly run.
run nightly-coverage       python3 scripts/dev/check-nightly-coverage.py
run runners-tests          python3 scripts/dev/test-runners.py
run nightly-coverage-tests bash -c "python3 scripts/dev/test-check-nightly-coverage.py && echo nightly-coverage-tests=ok"
# Which of the portable kernel's functions nothing reaches. Written two days
# before it was wired in, and unwired for both of them.
run reachable              python3 scripts/dev/check-reachable.py
# No decision rests on the reverse map alone.
run rmap-crosscheck        python3 scripts/dev/check-rmap-crosscheck.py
# Every security check has one call site, and a second one is noticed.
run chokepoints            python3 scripts/dev/check-chokepoints.py
# Every operation runs exactly the checks it declares (C4).
run syscall-checks         python3 scripts/dev/check-syscall-checks.py
# The published syscall table is the registry's, not a copy that drifted.
run font                   python3 scripts/dev/make-font.py --check
run syscall-table          python3 scripts/dev/make-syscall-table.py --check
# Every sabotage case still has an anchor to break.
run sabotage-anchors       python3 scripts/dev/check-sabotage-anchors.py
# Every global table a program can fill says how it is shared out (v8 review, M-134).
run pool-quota             python3 scripts/dev/check-pool-quota.py
if [ -n "$d" ]; then
    # The seven parts of a module, for the four a script can judge.
    run subsystem          python3 scripts/dev/check-subsystem.py "$d"
    # Every C file of the image has its locals zeroed (M-181).
    run auto-init          python3 scripts/dev/check-auto-init.py "$d"
else
    echo "subsystem=skip reason=no_build_dir"
fi
# Every file says its licence and the text of each is in LICENSES/.
run licences               python3 scripts/dev/check-licences.py
# How many existing files an extension costs.
run blast-radius           python3 scripts/dev/check-blast-radius.py
# One definition of what a task is (C5).
run task-identity          python3 scripts/dev/check-task-identity.py
# User memory only through the fault-safe copy (M-050..M-052).
run user-access            python3 scripts/dev/check-user-access.py
# A walk with the kernel's authority only where it is decided (M-163, M-172).
run path-authority         python3 scripts/dev/check-path-authority.py
run personality-twin       python3 scripts/dev/check-personality-twin.py
# The NT personality: every copy judged, every change to a directory asked (v7 review).
run nt-user-copy           python3 scripts/dev/check-nt-user-copy.py
run nt-fs-permission       python3 scripts/dev/check-nt-fs-permission.py
# No user copy and no pipe while an address space's lock is held (M-211, M-222).
run mm-lock-copy           python3 scripts/dev/check-mm-lock-copy.py
run file-path-copy         python3 scripts/dev/check-file-path-copy.py
# Every socket call that waits re-verifies its socket (M-020).
run net-stable             python3 scripts/dev/check-net-stable.py
# docs/abi/ A2: a personality reaches the kernel only through vibeos/ksvc.h.
run abi-layering           python3 scripts/dev/check-abi-layering.py
# docs/abi/ A5: every Linux layout is compared with Linux's own headers.
run linux-layout           python3 scripts/dev/check-linux-layout.py
# The open rows of every register, gathered beside next-steps.md; a register
# changed without re-running the generator is red here.
run open-items             python3 scripts/dev/make-open-items.py --check
judge_all
# A deliberate fault planted to test the panic path once got committed,
# because removing it was a separate step that a change of plan skipped.
if grep -rn 'TEMPORARY' kernel/ --include=*.c > /dev/null 2>&1; then
    echo "LEFTOVER-DEBUG-CODE:"
    grep -rn 'TEMPORARY' kernel/ --include=*.c | head -3
    bad=1
fi
exit $bad
