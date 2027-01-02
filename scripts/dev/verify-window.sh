#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# A part of Windows' window system on the host, with the address and undefined-behaviour
# sanitizers: what its sabotage cases are judged by. Seconds.
#
#     bash scripts/dev/verify-window.sh             user32's windows and messages
#     bash scripts/dev/verify-window.sh screen      and as a client of a compositor
#     bash scripts/dev/verify-window.sh dialog      its controls and dialogs
#     bash scripts/dev/verify-window.sh raster      gdi32's regions and pixels
#     bash scripts/dev/verify-window.sh gdi         gdi32 as a program sees it
#     bash scripts/dev/verify-window.sh font        its TrueType fonts
set -uo pipefail
cd "$(dirname "$0")/../.." || exit 1
case "${1:-window}" in
    window) src="tests/win/window_tests.c user/win/user32/window.c user/win/user32/screen.c user/win/user32/clip.c user/win/user32/hook.c user/win/kernel32/con_input.c" ;;
    screen) src="tests/win/screen_tests.c user/win/user32/window.c user/win/user32/screen.c user/win/user32/clip.c user/win/user32/hook.c user/win/kernel32/con_input.c" ;;
    dialog) src="tests/win/dialog_tests.c user/win/user32/window.c user/win/user32/clip.c user/win/user32/hook.c user/win/user32/misc.c user/win/user32/icon.c user/win/user32/system.c user/win/user32/paint.c user/win/user32/controls.c user/win/user32/scroll.c user/win/user32/caret.c user/win/user32/edit.c user/win/user32/list.c user/win/user32/combo.c user/win/user32/menu.c user/win/user32/menuloop.c user/win/user32/dialog.c user/win/kernel32/con_input.c user/win/gdi32/gdi32.c user/win/gdi32/dc.c user/win/gdi32/draw.c user/win/gdi32/ttf.c user/win/gdi32/fonts.c user/win/gdi32/fontinfo.c user/win/gdi32/raster.c kernel/io/font.c" ;;
    raster) src="tests/win/raster_tests.c user/win/gdi32/raster.c kernel/io/font.c" ;;
    gdi) src="tests/win/gdi_tests.c user/win/gdi32/gdi32.c user/win/gdi32/dc.c user/win/gdi32/draw.c user/win/gdi32/ttf.c user/win/gdi32/fonts.c user/win/gdi32/fontinfo.c user/win/gdi32/raster.c kernel/io/font.c" ;;
    font) src="tests/win/font_tests.c user/win/gdi32/gdi32.c user/win/gdi32/dc.c user/win/gdi32/draw.c user/win/gdi32/ttf.c user/win/gdi32/fonts.c user/win/gdi32/fontinfo.c user/win/gdi32/raster.c kernel/io/font.c" ;;
    *) echo "FAIL: no such part: $1"; exit 1 ;;
esac
# clang where there is one, as CI's sanitizer job: it stops at a null pointer plus nothing, which
# gcc lets pass.
cc=$(command -v clang || command -v gcc) || exit 1
d=$(mktemp -d) || exit 1
trap 'rm -f "$d/w" "$d/log"; rmdir "$d"' EXIT
# shellcheck disable=SC2086 # a list of files
if ! "$cc" -std=gnu11 -g -O1 -Wall -Wextra -Werror -Wno-error=unused-function -Wno-error=unused-variable \
    -fsanitize=address,undefined -fno-sanitize-recover=undefined -Iuser/win/include -Iinclude \
    $src -lpthread -o "$d/w" 2> "$d/log"; then
    echo "BUILD_FAILED"
    grep -m2 error "$d/log"
    exit 1
fi
out=$(timeout -k 5 60 "$d/w" 2>&1)
rc=$?
if [ "$rc" != 0 ]; then
    echo "$out" | grep -E '^FAIL|ERROR: |runtime error' | head -${VERIFY_LINES:-2}
    echo "FAIL: ${1:-window} tests ended with status $rc"
    exit 1
fi
echo "${1:-window}=ok"
