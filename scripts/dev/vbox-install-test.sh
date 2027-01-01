#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# The installer end to end in VirtualBox (docs/filesystems/hierarchy/f4.md
# step 2): a machine boots an install medium with a blank disk beside it,
# installs onto that disk by itself, and then boots the installed disk alone.
# VirtualBox and not QEMU on purpose: its disks are AHCI, its firmware is its
# own, and the installed system has to come up on what a desktop hypervisor
# offers - the driver nobody runs is the one that ships broken.
#
#   vbox-install-test.sh [build-dir] [work-dir] [guided]
#
# `guided` answers the guided installation on the machine's keyboard instead, and
# then logs in as the user it made and leaves a file in their home.
#
# Run in WSL. Everything lives in <work-dir>/vbox-install, the build directory's
# unless said, which is how a build on WSL's own disk keeps the machine's disks
# on a Windows one. The VM is registered
# for the run and deleted after it, its serial logs kept. Prints
# reason=install_verified, or reason=<what went wrong> and exits 1.
set -u
B=${1:-build-gcc-Release}
VBM="/mnt/c/Program Files/Oracle/VirtualBox/VBoxManage.exe"
VM=VibeOS-F4-install
GUIDED=${3:-}
W=$(cd "${2:-$B}" && pwd)/vbox-install || exit 1
TARGET_MB=3072
fail() {
    echo "reason=$1"
    # VirtualBox's own logs go with the machine: they are kept first.
    mkdir -p "$W/logs" && cp "$W/$VM"/Logs/* "$W/logs/" 2>/dev/null
    cleanup
    exit 1
}
win() { wslpath -w "$1"; }
cleanup() {
    "$VBM" controlvm $VM poweroff > /dev/null 2>&1
    sleep 2
    "$VBM" unregistervm $VM --delete > /dev/null 2>&1
    rm -f "$W"/*.vdi "$W"/target.raw "$W"/part-*
}

[ -x "$VBM" ] || fail vboxmanage_missing
"$VBM" unregistervm $VM --delete > /dev/null 2>&1
# A disk a previous run left registered (one stopped half-way) blocks a new
# one at the same path. So does the raw copy: clonemedium registers what it
# writes, and the copy a good run had left behind refused every run after it.
for m in live.vdi target.vdi target.raw; do
    "$VBM" closemedium disk "$(win "$W/$m")" > /dev/null 2>&1
done
rm -rf "$W" && mkdir -p "$W"

python3 scripts/make-install-image.py "$B/artifacts/efi_root" "$W/live.img" $([ -n "$GUIDED" ] || echo --auto) || fail install_image_not_built
"$VBM" convertfromraw "$(win "$W/live.img")" "$(win "$W/live.vdi")" --format VDI > /dev/null || fail live_vdi
rm -f "$W/live.img"
"$VBM" createmedium disk --filename "$(win "$W/target.vdi")" --size $TARGET_MB --format VDI > /dev/null || fail target_vdi

"$VBM" createvm --name $VM --ostype Other_64 --register --basefolder "$(win "$W")" > /dev/null || fail createvm
# Four CPUs: with two, VirtualBox 7.2.22's own EFI faults (#GP in CpuDxe)
# before any Giano OS code runs - measured 2026-12-09, the same VM boots with four.
"$VBM" modifyvm $VM --firmware efi --memory 1024 --cpus 4 --ioapic on --nic1 none \
    --uart1 0x3F8 4 --uartmode1 file "$(win "$W/install-serial.log")" > /dev/null || fail modifyvm
"$VBM" storagectl $VM --name SATA --add sata --controller IntelAhci --portcount 2 > /dev/null || fail storagectl
"$VBM" storageattach $VM --storagectl SATA --port 0 --device 0 --type hdd --medium "$(win "$W/live.vdi")" > /dev/null || fail attach_live
"$VBM" storageattach $VM --storagectl SATA --port 1 --device 0 --type hdd --medium "$(win "$W/target.vdi")" > /dev/null || fail attach_target

# VirtualBox sometimes ends its own process before the machine runs: a start with
# nothing of the guest's in it, so it is tried again, said, and its log kept.
start() {
    local n
    for n in 1 2 3; do
        "$VBM" startvm $VM --type headless > "$W/start.log" 2>&1 && return 0
        echo "[VBOX] start $n refused: $(grep -m1 error "$W/start.log" | cut -c1-160)"
        mkdir -p "$W/logs/start-$n" && cp "$W/$VM"/Logs/* "$W/logs/start-$n/" 2>/dev/null
        sleep 10
    done
    return 1
}

# Off, and its session closed: only then can the machine be changed.
off() {
    local t=0
    "$VBM" controlvm $VM poweroff > /dev/null 2>&1
    while "$VBM" showvminfo $VM --machinereadable 2>/dev/null | grep -q '^SessionName=' && [ $t -lt 30 ]; do
        sleep 1
        t=$((t + 1))
    done
    sleep 1
}

# Wait for `what` past what was matched before, then type a line.
POS=0
answer() {
    local log=$1 what=$2 line=$3 t=0 at
    while ! at=$(tail -c +$((POS + 1)) "$log" 2>/dev/null | grep -aobF -m1 "$what" | head -1 | cut -d: -f1) || [ -z "$at" ]; do
        sleep 1
        t=$((t + 1))
        if [ $t -gt 300 ] || tail -c +$((POS + 1)) "$log" 2>/dev/null | grep -aq "installation failed\|PANIC"; then
            echo "[VBOX] never asked: $what"
            return 1
        fi
    done
    POS=$((POS + at + ${#what}))
    sleep 1
    [ -z "$line" ] || "$VBM" controlvm $VM keyboardputstring "$line" > /dev/null
    "$VBM" controlvm $VM keyboardputscancode 1c 9c > /dev/null
}

# Boot until the serial log says one of `markers`, or `limit` seconds pass.
boot() {
    local log=$1 limit=$2 markers=$3 t=0
    start || return 2
    while [ $t -lt $limit ]; do
        sleep 5
        t=$((t + 5))
        if grep -qE "$markers" "$log" 2>/dev/null; then
            sleep 3
            break
        fi
    done
    off
    echo "[VBOX] boot $(basename "$log") ended after ${t}s"
}

L="$W/install-serial.log"
if [ -n "$GUIDED" ]; then
    start || fail startvm
    answer "$L" "Press T to answer as text" t && answer "$L" "Enter alone for 1. " "" && answer "$L" "Install on which one? " 1 && answer "$L" "Password for root: " correcthorse &&
        answer "$L" "Again: " correcthorse && answer "$L" "Name: " anna &&
        answer "$L" "Password for anna: " batterystaple && answer "$L" "Again: " batterystaple &&
        answer "$L" "Computer: " "" && answer "$L" "City (Enter alone for Rome): " "" &&
        answer "$L" "start over: " sdb && answer "$L" "press Enter to restart. " "" || fail guided_install
    sleep 5
    off
    grep -aq "Giano OS is installed." "$L" || fail guided_install_did_not_finish
    grep -aq "correcthorse\|batterystaple" "$L" && fail a_password_is_in_the_log
    # What the last check below asks of an installation that asks nothing.
    echo "INSTALL done" >> "$L"
else
    boot "$L" 900 'INSTALL (done|failed)|MACHINE_STOPPED|PANIC'
fi
grep -a "INSTALL " "$W/install-serial.log" | sed 's/^/[VBOX] /'
grep -aq "INSTALL done" "$W/install-serial.log" || fail "install_did_not_finish:$(grep -ao 'INSTALL failed=[^ ]*' "$W/install-serial.log" | head -1)"

# The installed disk alone, on port 0.
"$VBM" storageattach $VM --storagectl SATA --port 1 --device 0 --medium none > /dev/null
"$VBM" storageattach $VM --storagectl SATA --port 0 --device 0 --type hdd --medium "$(win "$W/target.vdi")" > /dev/null || fail attach_installed
"$VBM" modifyvm $VM --uartmode1 file "$(win "$W/installed-serial.log")" > /dev/null
# Until it says of itself that it works, ten seconds after login (F4 step 3).
if [ -n "$GUIDED" ]; then
    POS=0
    start || fail startvm_installed
    answer "$W/installed-serial.log" "giano login: " anna && answer "$W/installed-serial.log" "Password: " batterystaple &&
        answer "$W/installed-serial.log" "/home/anna" "touch note" || fail guided_login
    sleep 1
    "$VBM" controlvm $VM keyboardputstring sync > /dev/null
    "$VBM" controlvm $VM keyboardputscancode 1c 9c > /dev/null
    sleep 15
    off
else
    boot "$W/installed-serial.log" 300 'EXEC] /usr/bin/giano-bootctl|PANIC|MACHINE_STOPPED'
fi
L="$W/installed-serial.log"
grep -aq "ROOT by=uuid result=found" "$L" || fail installed_root_not_found
grep -aqE "MOUNT at=/home type=ext4" "$L" || fail installed_home_not_mounted
grep -aqE "MOUNT at=/boot/efi type=fat" "$L" || fail installed_esp_not_mounted
grep -aq "EXEC] /usr/bin/login" "$L" || fail installed_no_login
grep -aq "PANIC" "$L" && fail installed_panicked
grep -aq "ext4: read-only" "$L" && fail installed_volume_read_only
grep -aq "SLOT start=a state=trial" "$L" || fail installed_not_started_as_a_trial
grep -aq "EXEC] /usr/bin/giano-bootctl" "$L" || fail installed_never_settled

# What the host's own tools say of the disk the guest wrote.
"$VBM" storageattach $VM --storagectl SATA --port 0 --device 0 --medium none > /dev/null
"$VBM" clonemedium disk "$(win "$W/target.vdi")" "$(win "$W/target.raw")" --format RAW > "$W/clone.log" 2>&1 || { tail -3 "$W/clone.log"; fail target_raw; }
R="$W/target.raw"
"$VBM" closemedium disk "$(win "$R")" > /dev/null 2>&1
sgdisk -v "$R" 2>&1 | grep -q "No problems found" || fail installed_gpt_problems
got=$(sfdisk --json "$R") || fail installed_gpt_unreadable
python3 - "$got" "$R" "$W" "$GUIDED" <<'PY' || fail installed_volume_dirty
import importlib.util, json, subprocess, sys
t = json.loads(sys.argv[1])['partitiontable']['partitions']
raw, w = sys.argv[2], sys.argv[3]
names = [p.get('name') for p in t]
if names != ['esp', 'giano-a', 'giano-b', 'data']:
    print('[VBOX] partitions:', names); sys.exit(1)
for p, check in ((t[0], ['python3', 'scripts/dev/fat-fsck.py']), (t[1], ['e2fsck', '-fn']),
                 (t[3], ['e2fsck', '-fn'])):
    part = '%s/part-%s' % (w, p['name'])
    subprocess.run(['dd', 'if=' + raw, 'of=' + part, 'bs=1M', 'iflag=skip_bytes,count_bytes',
                    'skip=%d' % (p['start'] * 512), 'count=%d' % (p['size'] * 512)],
                   check=True, stderr=subprocess.DEVNULL)
    if check[0] == 'e2fsck':
        # The machine was switched off with the volume mounted: its log is
        # replayed first, as the next boot would, and then it must be clean.
        subprocess.run(['e2fsck', '-E', 'journal_only', '-y', part], capture_output=True)
    r = subprocess.run(check + [part], capture_output=True, text=True)
    print('[VBOX] %s: %s rc=%d' % (p['name'], check[-1], r.returncode))
    if r.returncode != 0:
        print(r.stdout[-600:]); sys.exit(1)
if len(sys.argv) > 4 and sys.argv[4]:
    r = subprocess.run(['debugfs', '-R', 'stat /anna/note', w + '/part-data'], capture_output=True, text=True).stdout
    if 'User:  1000' not in r:
        print('[VBOX] the new user could not leave a file at home:', r[:200]); sys.exit(1)
    print('[VBOX] the new user\'s file is there')
# The boot record, by slot-boot-test.py's reader: system A was started on trial
# and has called itself good.
spec = importlib.util.spec_from_file_location('slot_boot', 'scripts/dev/slot-boot-test.py')
slot = importlib.util.module_from_spec(spec)
spec.loader.exec_module(slot)
r = subprocess.run(['mtype', '-i', w + '/part-esp', '::/EFI/GIANO/BOOTCTL'], capture_output=True)
got = slot.newest(r.stdout)
print('[VBOX] record:', got)
if not got or tuple(got[:2]) != (0, 2):
    print('[VBOX] system A did not call itself good'); sys.exit(1)
PY
cleanup
echo "reason=install_verified"
