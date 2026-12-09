/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Arms a power cut on a disk (docs/filesystems/hierarchy/f3.md step 5).
 *
 *   CUTARM.ELF /dev/vda N
 *
 * The kernel lets the disk's next N-1 writes through and stops every disk
 * before the N-th. N 0 counts without cutting. Prints what the arming before
 * this one counted, which is how a workload's writes are measured before a
 * range of cut points is chosen for it. */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define VIBEOS_BLKCUT 0xC00412F0u

int main(int argc, char **argv) {
    uint32_t n;
    int fd;

    if (argc != 3) {
        fprintf(stderr, "usage: %s DISK N\n", argv[0]);
        return 2;
    }
    fd = open(argv[1], O_RDONLY);
    if (fd < 0) {
        perror(argv[1]);
        return 1;
    }
    n = (uint32_t)strtoul(argv[2], 0, 10);
    if (ioctl(fd, VIBEOS_BLKCUT, &n) != 0) {
        perror("BLKCUT");
        return 1;
    }
    printf("CUT_ARMED at=%s counted_before=%u\n", argv[2], n);
    close(fd);
    return 0;
}
