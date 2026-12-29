#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# apt-get install for the CI's runners, which gives up on a slow mirror.
#
#   ci-apt.sh [apt-get options] <package>...
#
# A connection timeout does not see a mirror that is slow rather than silent:
# the runners' own gave 28 KB/s and a job ran out its thirty minutes at the
# 21st package of 26 (2026-12-29, twice that day). So the download has a time
# of its own, and what is left is asked of Ubuntu's archive instead. What came
# down already is kept, half a package too.
set -u
FIRST=${CI_APT_FIRST:-240}     # it takes under two minutes when all is well
AGAIN=${CI_APT_AGAIN:-600}
MIRRORS=${CI_APT_MIRRORS:-/etc/apt/apt-mirrors.txt}
O="-o Acquire::Retries=5 -o Acquire::http::Timeout=30"

# Only Ubuntu's sources: another's 403 fails the update.
sudo find /etc/apt/sources.list.d -type f ! -name 'ubuntu*' -delete

fetch() {
    sudo timeout -k 10 "$1" apt-get $O update &&
        sudo timeout -k 10 "$1" apt-get $O install -y --download-only "${@:2}"
}

if ! fetch "$FIRST" "$@"; then
    echo "ci-apt: the first mirror failed or took over ${FIRST}s; asking the others"
    [ -f "$MIRRORS" ] && sudo sed -i '/azure\./d' "$MIRRORS"
    fetch "$AGAIN" "$@" || fetch "$AGAIN" "$@" || { echo "ci-apt: no mirror gave the packages"; exit 1; }
fi
# Never under a clock: a package half configured is worse than a late one.
sudo apt-get $O install -y "$@"
