/* SPDX-License-Identifier: GPL-3.0-or-later */
/* winver.exe: the version of Windows this personality says it is, which is what
 * a program that asks gets. On the console, where Windows' puts up a box: there
 * is no window to put it in yet. Programs start it as the one that is always
 * there - kernel32:process does (WO-063). */

#include <stdint.h>

__declspec(dllimport) int __stdcall GetVersionExA(void *info);
__declspec(dllimport) __declspec(noreturn) void __stdcall ExitProcess(uint32_t code);
__declspec(dllimport) int printf(const char *format, ...);

void vibeos_winver_start(void) {
    /* OSVERSIONINFOA: its size, major, minor, build, platform, service pack. */
    struct {
        uint32_t size, major, minor, build, platform;
        char pack[128];
    } v = { sizeof(v), 0, 0, 0, 0, { 0 } };

    if (!GetVersionExA(&v)) {
        ExitProcess(1);
    }
    printf("Windows programs see version %u.%u (build %u)\n", v.major, v.minor, v.build);
    ExitProcess(0);
}
