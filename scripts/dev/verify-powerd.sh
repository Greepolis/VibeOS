#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# giano-powerd on this machine (docs/ui-design/desktop-environments.md, DE3), over a bus of
# its own from the host's dbus-daemon, with the policy the system's root is given and a
# process in init's place that writes down what it is asked.
# Prints powerd=ok, or powerd=FAILED and each check that did not hold; 77 without D-Bus.
set -u
cd "$(dirname "$0")/../.." || exit 2
command -v dbus-daemon > /dev/null && command -v dbus-send > /dev/null ||
    { echo "powerd=absent: no dbus-daemon here"; exit 77; }
T=$(mktemp -d) || exit 2
INIT=0 bad=0 bus=0 power=0
finish() {
    for p in $INIT $bus $power; do [ "$p" = 0 ] || kill -KILL "$p" 2> /dev/null; done
    wait 2> /dev/null
    (cd "$T" && rm -f giano-powerd init init.did conf bus said bus.log)
    rmdir "$T"
}
trap finish EXIT
"${CC:-cc}" -O1 -g -Wall -Wextra -Werror -DSYSTEM_BUS="\"$T/bus\"" -DINIT_PID='atoi(getenv("INIT"))' \
    -o "$T/giano-powerd" user/session/giano_powerd.c || { echo "powerd=FAILED it does not compile"; exit 1; }
cat > "$T/init" <<'I'
trap 'echo off >> "$0.did"' USR2
trap 'echo again >> "$0.did"' TERM
echo up > "$0.did"
while :; do sleep 0.05; done
I
bash "$T/init" & INIT=$!
export INIT

serve() {   # the group that may ask
    if [ $bus != 0 ]; then
        kill $power $bus
        wait $power $bus
    fi 2> /dev/null
    rm -f "$T/bus"
    python3 - "$T" "$1" "$(id -un)" <<'P' || exit 1
import importlib.util, sys
t, group, me = sys.argv[1:]
s = importlib.util.spec_from_file_location("root", "scripts/make-root-tree.py")
m = importlib.util.module_from_spec(s)
s.loader.exec_module(m)
# root may ask by a rule of its own; whoever is asking here stands for root only as the service.
may = '    <allow send_destination="org.freedesktop.ConsoleKit"/>\n  </policy>'
if m.POWER_POLICY.count(may) != 1:
    sys.exit("powerd=FAILED root's rule is not where it was")
policy = m.POWER_POLICY.replace(may, "  </policy>").replace('user="root"', 'user="%s"' % me).replace('group="seat"', 'group="%s"' % group)
rules = """<type>system</type><listen>unix:path=%s/bus</listen><auth>EXTERNAL</auth><policy context="default">
<allow user="*"/><deny own="*"/><deny send_type="method_call"/><allow send_type="signal"/>
<allow send_requested_reply="true" send_type="method_return"/><allow send_requested_reply="true" send_type="error"/>
<allow receive_type="method_call"/><allow receive_type="method_return"/><allow receive_type="error"/>
<allow receive_type="signal"/><allow send_destination="org.freedesktop.DBus"/></policy>""" % t
with open(t + "/conf", "w") as f:
    f.write(policy.replace("<busconfig>", "<busconfig>" + rules))
P
    "$T/giano-powerd" 2> "$T/said" & power=$!      # first, as it may be at a boot: it waits
    sleep 0.3
    dbus-daemon --config-file="$T/conf" --nofork --nopidfile 2> "$T/bus.log" & bus=$!
    for _ in $(seq 50); do
        dbus-send --bus="unix:path=$T/bus" --print-reply --dest=org.freedesktop.DBus / \
            org.freedesktop.DBus.NameHasOwner string:org.freedesktop.ConsoleKit 2> /dev/null | grep -q true && return
        sleep 0.1
    done
    echo "powerd=FAILED it is not on the bus: $(cat "$T/said" "$T/bus.log")"
    exit 1
}
OBJECT=/org/freedesktop/ConsoleKit/Manager IFACE=org.freedesktop.ConsoleKit.Manager
ask() {     # object, interface, method, arguments
    local o=$1 m=$2.$3
    shift 3
    OUT=$(dbus-send --bus="unix:path=$T/bus" --print-reply=literal --reply-timeout=2000 \
        --dest=org.freedesktop.ConsoleKit "$o" "$m" "$@" 2>&1)
}
want() {    # what, words of the answer
    [[ $OUT == *$2* ]] || { echo "powerd: $1: said: $OUT"; bad=1; }
}
did() {     # all that init was asked so far
    local got
    sleep 0.4
    got=$(tr '\n' ' ' < "$T/init.did")
    [ "$got" = "$1 " ] || { echo "powerd: init was asked: $got, and not: $1"; bad=1; }
}

serve "$(id -gn)"
for m in CanPowerOff CanReboot; do ask $OBJECT $IFACE $m; want $m yes; done
for m in CanSuspend CanHibernate CanHybridSleep; do ask $OBJECT $IFACE $m; want $m no; done
for m in CanStop CanRestart; do ask $OBJECT $IFACE $m; want $m "boolean true"; done
ask $OBJECT $IFACE Sleep;                       want "a method it has not" "only turns the machine off"
ask /elsewhere $IFACE PowerOff boolean:true;    want "another object" "only turns the machine off"
ask $OBJECT org.giano.Other PowerOff boolean:true; want "another interface" "only turns the machine off"
ask $OBJECT $IFACE PowerOff "string:$(head -c 60000 /dev/zero | tr '\0' x)"
want "one too long to read" "Did not receive a reply"
ask $OBJECT $IFACE CanPowerOff;                 want "and the next one" yes
did "up"
ask $OBJECT $IFACE PowerOff boolean:true;       did "up off"
ask $OBJECT $IFACE Reboot boolean:true;         did "up off again"
ask $OBJECT $IFACE Stop;                        did "up off again off"
ask $OBJECT $IFACE Restart;                     did "up off again off again"
kill -0 $power 2> /dev/null || { echo "powerd: it ended: $(cat "$T/said")"; bad=1; }
other=$(id -gn root)
if [[ " $(id -Gn) " != *" $other "* ]]; then
    serve "$other"
    ask $OBJECT $IFACE PowerOff boolean:true;   want "somebody not in the group" "Rejected send message"
    did "up off again off again"
fi
[ $bad = 0 ] && echo "powerd=ok" || { echo "powerd=FAILED"; exit 1; }
