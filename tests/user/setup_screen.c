/* SPDX-License-Identifier: GPL-3.0-or-later */
/* A screen that is a file, for scripts/dev/setup-test.py: what the installation draws
 * is read back from it. None without SETUP_SCREEN, as on a machine without a card. */
#include <fcntl.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

#include "../../user/login/screen.h"

static picture_t g_pic = {.pitch = 1024 * 4, .w = 1024, .h = 768};

const picture_t *screen_picture(void) {
    return &g_pic;
}

void screen_show(int x, int y, int w, int h) {
    if (x < 0 || y < 0 || w <= 0 || h <= 0 || x + w > g_pic.w || y + h > g_pic.h) {
        abort();
    }
}

int screen_open(void) {
    const char *path = getenv("SETUP_SCREEN");
    const int fd = path ? open(path, O_RDWR) : -1;
    void *px = fd >= 0 ? mmap(0, 1024 * 768 * 4, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;

    if (fd >= 0) {
        close(fd);
    }
    g_pic.px = px == MAP_FAILED ? 0 : px;
    return g_pic.px != 0;
}

void screen_close(void) {
    if (g_pic.px) {
        (void)munmap(g_pic.px, 1024 * 768 * 4);
        g_pic.px = 0;
    }
}
