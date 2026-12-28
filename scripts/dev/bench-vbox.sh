#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# The benchmarks of bench.sh in VirtualBox (issue #85): the disk of a benchmark
# boot under QEMU, booted there. Over Hyper-V its times are VirtualBox's and not
# the processor's (docs/implementation_progress/core_perf_baseline.md).
#
#     scripts/dev/bench-vbox.sh <build-dir> [suite ...]
#
# Run in WSL. QEMU makes the disk and the first series, so what follows it is
# the same kernel and the same programs. The VM is made for the run and deleted
# after it. BENCH_VBOX_ONLY=1 boots the disk of the last run again, without
# QEMU; the suites are then the ones it was made with. The series goes to
# <build-dir>/bench/, as bench.sh's do. BENCH_VBOX_LIMIT is its seconds, 600.
set -u
cd "$(dirname "$0")/../.." || exit 1
B="${1:?usage: bench-vbox.sh <build-dir> [suite ...]}"
shift
SUITES="${*:-sched vm root fat net event}"
VBM="/mnt/c/Program Files/Oracle/VirtualBox/VBoxManage.exe"
VM=${VBOX_NAME:-VibeOS-bench}
[ -x "$VBM" ] || { echo "bench_vbox=FAIL reason=vboxmanage_missing"; exit 2; }
win() { wslpath -w "$1"; }
# On a Windows disk: the build directory may be WSL's own, which VirtualBox
# reaches as a network share.
W="${VBOX_WORK:-$(wslpath "$(cmd.exe /c 'echo %TEMP%' 2> /dev/null | tr -d '\r')")/vibeos-bench-vbox}"
cleanup() {
    "$VBM" controlvm $VM poweroff > /dev/null 2>&1
    sleep 2
    "$VBM" unregistervm $VM --delete > /dev/null 2>&1
    rm -f "$W/disk.vdi"
}
fail() { cleanup; echo "bench_vbox=FAIL reason=$1"; exit 1; }

cleanup
mkdir -p "$W"
# The disk as it was before that boot: the gate's later boots leave it another.
# shellcheck disable=SC2086
[ "${BENCH_VBOX_ONLY:-0}" = 1 ] && [ -f "$W/disk.img" ] ||
    VIBEOS_SMOKE_KEEP_DISK="$W/disk.img" bash scripts/dev/bench.sh "$B" 1 $SUITES || exit 1
: > "$W/serial.log"
"$VBM" convertfromraw "$(win "$W/disk.img")" "$(win "$W/disk.vdi")" --format VDI > /dev/null || fail disk
"$VBM" createvm --name $VM --ostype Other_64 --register --basefolder "$(win "$W")" > /dev/null || fail createvm
trap cleanup EXIT
# Four processors, as vbox-install-test.sh says why.
"$VBM" modifyvm $VM --firmware efi --memory 512 --cpus 4 --ioapic on --nic1 nat --nictype1 virtio \
    --uart1 0x3F8 4 --uartmode1 file "$(win "$W/serial.log")" > /dev/null || fail modifyvm
"$VBM" storagectl $VM --name SATA --add sata --controller IntelAhci --portcount 1 > /dev/null || fail storagectl
"$VBM" storageattach $VM --storagectl SATA --port 0 --device 0 --type hdd --medium "$(win "$W/disk.vdi")" \
    > /dev/null || fail attach
"$VBM" startvm $VM --type headless > /dev/null || fail startvm
# Over Hyper-V - which WSL needs, so wherever this runs - VirtualBox stops
# firing every timer while one processor spins in a program that makes no call,
# and the guest stands still with it: three runs of three, its virtual clock 45
# seconds behind (2026-12-28). Reading a processor's registers starts it again;
# done when the log has said nothing for some seconds, and counted.
n=0 size=0 quiet=0 woken=0
until grep -aq "C:done: " "$W/serial.log"; do
    sleep 2
    n=$((n + 2))
    now=$(stat -c %s "$W/serial.log")
    if [ "$now" = "$size" ]; then quiet=$((quiet + 1)); else quiet=0; fi
    size=$now
    if [ $quiet -ge 3 ]; then
        timeout 10 "$VBM" debugvm $VM getregisters --cpu=3 rip > /dev/null 2>&1
        woken=$((woken + 1))
    fi
    [ $n -lt "${BENCH_VBOX_LIMIT:-600}" ] && ! grep -aqF "[PANIC]" "$W/serial.log" || { tail -c 600 "$W/serial.log"; fail did_not_finish; }
done
FILE="$B/bench/vbox-$(git rev-parse --short=8 HEAD 2> /dev/null || echo unknown)-$(date +%Y%m%d-%H%M%S).jsonl"
CPU="$(sed -n 's/^model name[^:]*: *//p' /proc/cpuinfo | head -1)"
python3 scripts/dev/bench-compare.py --collect "$FILE" \
    "commit=$(git rev-parse --short=8 HEAD 2> /dev/null)|host_cpu=$CPU|kernel=vibeos|cpus=4|mode=virtualbox|ram=512M|disk=ahci" \
    "$SUITES" "$W/serial.log" || fail measurements_missing
python3 scripts/dev/bench-compare.py "$FILE"
echo "bench_vbox=ran file=$FILE clock_restarts_tried=$woken"
