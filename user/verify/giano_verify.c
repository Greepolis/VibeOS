/* SPDX-License-Identifier: GPL-3.0-or-later */
/* giano-verify (docs/filesystems/hierarchy/f4.md step 4): whether files are the
 * ones the build signed.
 *
 *     giano-verify                                   the running system
 *     giano-verify <manifest> <directory> [name[=path]...]  the files in a directory
 *
 * The manifest is tools/boot-sign.py's, its signature beside it in <manifest>.sig,
 * the key the loader's own. A line is a file with its SHA-512 and size, or a
 * symbolic link with where it points. A name given here has to be listed: a list
 * that is signed and says nothing of a file is no answer about that file. With a
 * path, it is looked for there: a copy, or a partition an image was written to.
 *
 * What it does not say: that nothing was added. /etc is not listed, being the
 * administrator's to change. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "boot_key.h"   /* generated: the public half of the build's key */
#include "ed25519.h"

#define SYSTEM_MANIFEST "/usr/lib/giano/MANIFEST"
#define FIRST_LINE "GIANO-MANIFEST 1"
#define MAX_MANIFEST (8u << 20)

static int refuse(const char *why, const char *what) {
    printf("VERIFY failed=%s:%s\n", why, what);
    return 1;
}

/* All of a file, with a zero after it; null if it cannot be had. */
static char *slurp(const char *path, size_t *size) {
    struct stat st;
    char *p = 0;
    size_t got = 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC);

    if (fd < 0) {
        return 0;
    }
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size >= 0 && st.st_size <= (off_t)MAX_MANIFEST) {
        p = malloc((size_t)st.st_size + 1u);
    }
    while (p && got < (size_t)st.st_size) {
        ssize_t n = read(fd, p + got, (size_t)st.st_size - got);
        if (n <= 0) {
            free(p);
            p = 0;
            break;
        }
        got += (size_t)n;
    }
    close(fd);
    if (p) {
        p[got] = 0;
        *size = got;
    }
    return p;
}

/* Null if path is the file the line describes, else what is wrong with it. */
static const char *check_file(const char *path, const char *want, const char *size) {
    static unsigned char block[65536];
    vibeos_sha512_t hash;
    uint8_t digest[VIBEOS_SHA512_SIZE];
    char hex[2u * VIBEOS_SHA512_SIZE + 1u];
    unsigned long long total = 0, limit = ~0ull;
    struct stat st;
    ssize_t n;
    size_t i;
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);

    if (fd < 0) {
        return errno == ENOENT ? "missing" : "unreadable";
    }
    /* A partition is longer than the image on it. */
    if (fstat(fd, &st) == 0 && S_ISBLK(st.st_mode)) {
        limit = strtoull(size, 0, 10);
    }
    vibeos_sha512_init(&hash);
    while ((n = read(fd, block, limit - total < sizeof(block) ? (size_t)(limit - total) : sizeof(block))) > 0) {
        vibeos_sha512_update(&hash, block, (size_t)n);
        total += (unsigned long long)n;
    }
    close(fd);
    if (n < 0) {
        return "unreadable";
    }
    vibeos_sha512_final(&hash, digest);
    for (i = 0; i < sizeof(digest); i++) {
        snprintf(hex + 2u * i, 3u, "%02x", digest[i]);
    }
    return total == strtoull(size, 0, 10) && strcmp(hex, want) == 0 ? 0 : "differs";
}

static const char *check_link(const char *path, const char *want) {
    char to[4096];
    ssize_t n = readlink(path, to, sizeof(to) - 1u);

    if (n < 0) {
        return errno == ENOENT ? "missing" : "differs";
    }
    to[n] = 0;
    return strcmp(to, want) == 0 ? 0 : "differs";
}

int main(int argc, char **argv) {
    const char *manifest = argc > 2 ? argv[1] : SYSTEM_MANIFEST;
    const char *base = argc > 2 ? argv[2] : "/";
    static char *text;          /* kept until the program ends */
    char path[4096], *sig, *line, *next;
    size_t size = 0, sig_size = 0;
    unsigned files = 0, bad = 0;
    int i, good, named = 0;

    if (argc == 2) {
        fprintf(stderr, "usage: giano-verify [<manifest> <directory> [name...]]\n");
        return 2;
    }
    text = slurp(manifest, &size);
    if (!text) {
        return refuse("no_manifest", manifest);
    }
    snprintf(path, sizeof(path), "%s.sig", manifest);
    sig = slurp(path, &sig_size);
    if (!sig) {
        return refuse("no_signature", path);
    }
    /* Before a byte of it is believed. */
    good = sig_size == VIBEOS_ED25519_SIG_SIZE &&
           vibeos_ed25519_verify((const uint8_t *)sig, vibeos_boot_key, text, size) == 0;
    free(sig);
    if (!good) {
        return refuse("bad_signature", manifest);
    }
    if (strlen(text) != size || strncmp(text, FIRST_LINE "\n", sizeof(FIRST_LINE)) != 0) {
        return refuse("not_a_manifest", manifest);
    }
    for (line = text + sizeof(FIRST_LINE); *line; line = next) {
        char *field[4] = {line, 0, 0, 0};
        const char *wrong, *name;
        int n = 1;

        next = strchr(line, '\n');
        if (!next) {
            return refuse("not_a_manifest", manifest);
        }
        *next++ = 0;
        while (n < 4 && (field[n] = strchr(field[n - 1], '\t')) != 0) {
            *field[n]++ = 0;
            n++;
        }
        if (n == 4 && strcmp(field[0], "F") == 0) {
            name = field[3];
        } else if (n == 3 && strcmp(field[0], "L") == 0) {
            name = field[2];
        } else {
            return refuse("not_a_manifest", manifest);
        }
        if (snprintf(path, sizeof(path), "%s/%s", strcmp(base, "/") == 0 ? "" : base, name) >= (int)sizeof(path)) {
            return refuse("not_a_manifest", manifest);
        }
        for (i = 3; i < argc; i++) {
            size_t len = strlen(name);

            if (n == 4 && strncmp(argv[i], name, len) == 0 && (argv[i][len] == 0 || argv[i][len] == '=')) {
                named++;
                if (argv[i][len] == '=') {
                    snprintf(path, sizeof(path), "%s", argv[i] + len + 1u);
                }
            }
        }
        wrong = n == 4 ? check_file(path, field[1], field[2]) : check_link(path, field[1]);
        if (wrong) {
            printf("VERIFY %s %s\n", wrong, path);
            bad++;
        }
        files++;
    }
    if (argc > 3 && named != argc - 3) {
        return refuse("not_listed", manifest);
    }
    if (bad) {
        printf("VERIFY failed=files:%u\n", bad);
        return 1;
    }
    printf("VERIFY ok files=%u\n", files);
    return 0;
}
