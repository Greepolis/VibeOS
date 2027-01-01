#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# giano-session on this machine (docs/ui-design/desktop-environments.md, DE2): which
# session it picks, and that every way of failing ends at the shell with a reason. The
# "sessions" are shell scripts; the graphic one is compositor-test.py's.
# Prints session=ok, or session=FAILED and each check that did not hold.
set -u
cd "$(dirname "$0")/../.." || exit 2
T=$(mktemp -d) || exit 2
trap 'rm -rf "$T"' EXIT
mkdir -p "$T/sessions" "$T/home/.config/giano" "$T/run"
"${CC:-cc}" -O1 -g -Wall -Wextra -Werror -Wno-format-truncation -DSESSION_FILE="\"$T/session\"" \
    -DSESSIONS_DIR="\"$T/sessions\"" -o "$T/giano-session" user/session/giano_session.c ||
    { echo "session=FAILED it does not compile"; exit 1; }
printf '#!/bin/sh\necho "SHELL $0 type=${XDG_SESSION_TYPE:-none}"\n' > "$T/shell"
printf '#!/bin/sh\necho x >> %s/ran\n. %s/what\n' "$T" "$T" > "$T/graphic"
chmod +x "$T/shell" "$T/graphic"
bad=0
desktop() { printf '[Other]\nExec=/bin/false\n[Desktop Entry]\nName=t\nExec=%s\nDesktopNames=One;Two\n' "$1" > "$T/sessions/try.desktop"; }
start() {   # the system's choice, the user's, what the session does
    rm -f "$T/ran" "$T/session" "$T/home/.config/giano/session"
    [ -n "$1" ] && echo "$1" > "$T/session"
    [ -n "$2" ] && echo "$2" > "$T/home/.config/giano/session"
    printf '%s\n' "$3" > "$T/what"
    OUT=$(env -i PATH="$PATH" HOME="$T/home" XDG_RUNTIME_DIR="$T/run" timeout 20 "$T/giano-session" "$T/shell" < /dev/null 2>&1)
    RC=$? RAN=$(cat "$T/ran" 2> /dev/null | wc -l)
}
want() {    # what, times the session ran, words of the output (empty: none)
    if [ "$RC" != 0 ] || [ "$RAN" != "$2" ] || { [ -n "$3" ] && [[ $OUT != *$3* ]]; } || { [ -z "$3" ] && [ -n "$OUT" ]; }; then
        echo "session: $1: rc=$RC ran=$RAN said: $OUT"
        bad=1
    fi
}
SHELL_CAME="SHELL $T/shell type=none"
desktop "$T/graphic"
start "" "" "";                     want "no choice at all is the shell" 0 "$SHELL_CAME"
start text "" "";                   want "text is the shell" 0 "$SHELL_CAME"
start "  try  " "" "exit 0";        want "one that ends well is a logout" 1 ""
start try text "";                  want "the user's choice wins" 0 "$SHELL_CAME"
start text try "exit 0";            want "both ways" 1 ""
start nosuch "" "";                 want "a session that is not there" 0 'no session "nosuch"'
start ../../x "" "";                want "a name that is a path" 0 "is not a session's name"
want "and the shell comes" 0 "$SHELL_CAME"
start try "" 'echo "starting" >&2; echo "it broke" >&2; exit 3'
want "failing twice says how" 2 '"try" failed twice, with status 3'
want "and why" 2 "it broke"
want "and leaves the shell" 2 "$SHELL_CAME"
start try "" 'kill -SEGV $$';       want "a crash is a failure" 2 "killed by signal 11"
start try "" '[ $(wc -l < '"$T"'/ran) = 2 ] || exit 1'
want "one failure is forgiven" 2 ""
start try "" 'echo "$XDG_SESSION_TYPE $XDG_CURRENT_DESKTOP $XDG_SESSION_DESKTOP" > '"$T"'/env'
[ "$(cat "$T/env")" = "wayland One try" ] || { echo "session: its environment: $(cat "$T/env")"; bad=1; }
desktop "/bin/sh -c \"echo x >> $T/ran; echo \\\"a  b\\\" 100%% %U > $T/env\""
start try "" "";                    want "a quoted Exec line" 1 ""
[ "$(cat "$T/env")" = "a  b 100%" ] || { echo "session: quoting: $(cat "$T/env")"; bad=1; }
desktop "$T/missing"
start try "" "";                    want "a program that is not there" 0 "cannot run $T/missing"
desktop '"'
start try "" "";                    want "a line that is not one" 0 'no session "try"'
# Its end is the session's: SIGHUP, which a compositor takes for something else.
desktop "$T/graphic"
start try "" "exit 0"
echo 'trap "echo ended > '"$T"'/env; exit 0" TERM; trap "" HUP; while :; do sleep 0.1; done' > "$T/what"
env -i PATH="$PATH" HOME="$T/home" XDG_RUNTIME_DIR="$T/run" "$T/giano-session" "$T/shell" < /dev/null > "$T/out" 2>&1 & p=$!
sleep 1; kill -HUP $p
( sleep 10; kill -KILL $p ) 2> /dev/null & w=$!     # one that is not passed on would be waited for for ever
wait $p; RC=$?; kill $w 2> /dev/null
[ $RC = 0 ] && [ "$(cat "$T/env")" = ended ] && [ ! -s "$T/out" ] || { echo "session: a hang-up was not passed on"; bad=1; }
rm -f "$T/env"
env -i PATH="$PATH" HOME="$T/home" XDG_RUNTIME_DIR="$T/run" "$T/giano-session" "$T/shell" < /dev/null > "$T/out" 2>&1 & p=$!
sleep 1; kill -KILL $p; wait $p 2> /dev/null; sleep 1
[ "$(cat "$T/env" 2> /dev/null)" = ended ] || { echo "session: it outlived giano-session"; bad=1; }
[ $bad = 0 ] && echo "session=ok" || { echo "session=FAILED"; exit 1; }
