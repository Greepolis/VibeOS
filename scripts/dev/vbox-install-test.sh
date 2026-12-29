#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# The installer end to end in VirtualBox (docs/filesystems/hierarchy/f4.md
# step 2): a machine boots an install medium with a blank disk beside it,
# installs onto that disk by itself, and then boots the installed disk alone.
# VirtualBox and not QEMU on purpose: its disks are AHCI, its firmware is its
# own, and the installed system has to come up on what a desktop hypervisor
# offers - the driver nobody runs is the one that ships broken.
#
#   vbox-install-test.sh [build-dir] [work-dir]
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
W=$(cd "${2:-$B}" && pwd)/vbox-install || exit 1
TARGET_MB=3072
fail() { echo "reason=$1"; cleanup; exit 1; }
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
# one at the same path.
for m in live target; do
    "$VBM" closemedium disk "$(win "$W/$m.vdi")" > /dev/null 2>&1
done
rm -rf "$W" && mkdir -p "$W"

python3 scripts/make-install-image.py "$B/artifacts/efi_root" "$W/live.img" --auto || fail install_image_not_built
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

# Boot until the serial log says one of `markers`, or `limit` seconds pass.
boot() {
    local log=$1 limit=$2 markers=$3 t=0
    "$VBM" startvm $VM --type headless > /dev/null || return 2
    while [ $t -lt $limit ]; do
        sleep 5
        t=$((t + 5))
        if grep -qE "$markers" "$log" 2>/dev/null; then
            sleep 3
            break
        fi
    done
    "$VBM" controlvm $VM poweroff > /dev/null 2>&1
    sleep 3
    echo "[VBOX] boot $(basename "$log") ended after ${t}s"
}

boot "$W/install-serial.log" 900 'INSTALL (done|failed)|MACHINE_STOPPED|PANIC'
grep -a "INSTALL " "$W/install-serial.log" | sed 's/^/[VBOX] /'
grep -aq "INSTALL done" "$W/install-serial.log" || fail "install_did_not_finish:$(grep -ao 'INSTALL failed=[^ ]*' "$W/install-serial.log" | head -1)"

# The installed disk alone, on port 0.
"$VBM" storageattach $VM --storagectl SATA --port 1 --device 0 --medium none > /dev/null
"$VBM" storageattach $VM --storagectl SATA --port 0 --device 0 --type hdd --medium "$(win "$W/target.vdi")" > /dev/null || fail attach_installed
"$VBM" modifyvm $VM --uartmode1 file "$(win "$W/installed-serial.log")" > /dev/null
# Until it says of itself that it works, ten seconds after login (F4 step 3).
boot "$W/installed-serial.log" 300 'EXEC] /usr/bin/giano-bootctl|PANIC|MACHINE_STOPPED'
L="$W/installed-serial.log"
grep -aq "ROOT by=uuid result=found" "$L" || fail installed_root_not_found
grep -aqE "MOUNT at=/home type=ext4" "$L" || fail installed_home_not_mounted
grep -aqE "MOUNT at=/boot/efi type=fat" "$L" || fail installed_esp_not_mounted
grep -aq "EXEC] /usr/bin/login" "$L" || fail installed_no_login
grep -aq "PANIC" "$L" && fail installed_panicked
grep -aq "SLOT start=a state=trial" "$L" || fail installed_not_started_as_a_trial
grep -aq "EXEC] /usr/bin/giano-bootctl" "$L" || fail installed_never_settled

# What the host's own tools say of the disk the guest wrote.
"$VBM" storageattach $VM --storagectl SATA --port 0 --device 0 --medium none > /dev/null
"$VBM" clonemedium disk "$(win "$W/target.vdi")" "$(win "$W/target.raw")" --format RAW > /dev/null || fail target_raw
R="$W/target.raw"
sgdisk -v "$R" 2>&1 | grep -q "No problems found" || fail installed_gpt_problems
got=$(sfdisk --json "$R") || fail installed_gpt_unreadable
python3 - "$got" "$R" "$W" <<'PY' || fail installed_volume_dirty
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
