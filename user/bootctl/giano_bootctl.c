/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The running system's hand on the boot-control record
 * (docs/filesystems/hierarchy/f4.md step 3).
 *
 *   giano-bootctl status   which system runs, and the state of both
 *   giano-bootctl good     this one works: init runs it once the services are up
 *   giano-bootctl back     start the other one from the next boot on
 *   giano-bootctl begin    the other one is about to be written over (giano-update)
 *   giano-bootctl try      it has been written: try it at the next boot
 *
 * On a disk with one system there is nothing to say, and `good` says it by
 * succeeding. A static Linux program over the loader's own kernel/io/bootctl.c. */

#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "vibeos/bootctl.h"

#define RECORD "/boot/efi/EFI/GIANO/BOOTCTL"

static int complain(const char *what) {
    fprintf(stderr, "giano-bootctl: %s\n", what);
    return 1;
}

/* 0 or 1, or -1 where the loader named none. */
static int running_slot(void) {
    static const char key[] = "giano.slot=";
    char line[256];
    const char *at;
    ssize_t n;
    int fd = open("/proc/cmdline", O_RDONLY);

    if (fd < 0) {
        return -1;
    }
    n = read(fd, line, sizeof(line) - 1u);
    close(fd);
    line[n > 0 ? n : 0] = 0;
    at = strstr(line, key);
    if (!at) {
        return -1;
    }
    at += sizeof(key) - 1u;
    return *at == 'a' ? 0 : *at == 'b' ? 1 : -1;
}

/* Over the older copy, and on the disk before this returns: what is written here
 * decides the next boot, whenever that is. */
static int store(int fd, const vibeos_bootctl_t *r, uint32_t spare) {
    uint8_t want[VIBEOS_BOOTCTL_SIZE], got[VIBEOS_BOOTCTL_SIZE];
    off_t at = (off_t)spare * VIBEOS_BOOTCTL_SIZE;

    vibeos_bootctl_encode(r, want);
    if (pwrite(fd, want, sizeof(want), at) != (ssize_t)sizeof(want) || fsync(fd) != 0 ||
        pread(fd, got, sizeof(got), at) != (ssize_t)sizeof(got)) {
        return -1;
    }
    return memcmp(want, got, sizeof(want)) == 0 ? 0 : -1;
}

static void status(const vibeos_bootctl_t *r, int running) {
    static const char *const names[] = {"empty", "on trial", "good", "bad"};
    int i;

    for (i = 0; i < 2; i++) {
        printf("%c  %s", 'a' + i, names[r->state[i]]);
        if (r->state[i] == (uint8_t)VIBEOS_SLOT_TRIAL) {
            printf(", %u tries left", r->tries[i]);
        }
        printf("%s%s\n", running == i ? ", running" : "", r->active == i ? ", starts next" : "");
    }
}

int main(int argc, char **argv) {
    const char *verb = argc == 2 ? argv[1] : "";
    int asks = strcmp(verb, "status") == 0, good = strcmp(verb, "good") == 0, back = strcmp(verb, "back") == 0;
    int begin = strcmp(verb, "begin") == 0, trial = strcmp(verb, "try") == 0;
    int running = running_slot(), fd, rc = 0;
    uint8_t copy[2][VIBEOS_BOOTCTL_SIZE];
    vibeos_bootctl_t r;
    uint32_t spare;
    ssize_t a, b;

    if (!asks && !good && !back && !begin && !trial) {
        fprintf(stderr, "usage: giano-bootctl status|good|back|begin|try\n");
        return 2;
    }
    if (running < 0) {
        if (!good) {
            printf("this disk has one system\n");
        }
        return back || begin || trial;
    }
    fd = open(RECORD, asks ? O_RDONLY : O_RDWR);
    if (fd < 0) {
        return complain("cannot open " RECORD);
    }
    a = pread(fd, copy[0], sizeof(copy[0]), 0);
    b = pread(fd, copy[1], sizeof(copy[1]), VIBEOS_BOOTCTL_SIZE);
    if (vibeos_bootctl_pick(a == VIBEOS_BOOTCTL_SIZE ? copy[0] : 0, b == VIBEOS_BOOTCTL_SIZE ? copy[1] : 0, &r,
                            &spare) != 0) {
        rc = complain("the record cannot be read");
    } else if (asks) {
        status(&r, running);
    } else if (good && r.state[running] == (uint8_t)VIBEOS_SLOT_GOOD) {
        /* said before */
    } else if (begin || trial) {
        if ((begin ? vibeos_bootctl_begin(&r, (uint32_t)running) : vibeos_bootctl_try(&r, (uint32_t)running)) != 0) {
            rc = complain(begin ? "this system is not known to work, or another one starts next"
                                : "no update has begun");
        } else if (store(fd, &r, spare) != 0) {
            rc = complain("the record could not be written");
        }
    } else if ((good ? vibeos_bootctl_good(&r, (uint32_t)running) : vibeos_bootctl_back(&r, (uint32_t)running)) != 0) {
        rc = complain(good ? "this system is not the one on trial" : "the other system is not known to work");
    } else if (store(fd, &r, spare) != 0) {
        rc = complain("the record could not be written");
    } else if (back) {
        printf("the other system starts next\n");
    }
    close(fd);
    return rc;
}
