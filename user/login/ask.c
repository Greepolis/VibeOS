/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE 1

#include "ask.h"

#include <errno.h>
#include <string.h>
#include <sys/random.h>
#include <sys/types.h>
#include <termios.h>
#include <unistd.h>

void ask_say(const char *s) {
    size_t n = strlen(s);

    while (n > 0) {
        ssize_t w = write(1, s, n);
        if (w <= 0) {
            if (w < 0 && errno == EINTR) {
                continue;
            }
            return;
        }
        s += w;
        n -= (size_t)w;
    }
}

/* A line from the terminal, without its newline. 1, or 0 at end of file. */
int ask_line(char *buf, size_t cap) {
    /* The newline of a CR LF belongs to the line before it, and is only seen
     * when the next one is asked for: waiting for it here would stop at a
     * terminal that sends a CR alone (#314). */
    static int after_cr;
    size_t n = 0;

    for (;;) {
        char c;
        ssize_t r = read(0, &c, 1);

        if (r < 0 && errno == EINTR) {
            continue;
        }
        if (r <= 0) {
            return 0;
        }
        if (c == '\n' && after_cr) {
            after_cr = 0;
            continue;
        }
        after_cr = c == '\r';
        if (c == '\n' || c == '\r') {
            buf[n] = 0;
            return 1;
        }
        if (n + 1 < cap) {
            buf[n++] = c;
        }
    }
}

int ask_password(const char *prompt, char *buf, size_t cap) {
    struct termios off, was;
    int have = tcgetattr(0, &was) == 0, ok;

    /* Echo off first and the prompt after: flushing what was typed after the
     * prompt threw away a password typed the moment it appeared, and login
     * then waited for one that had already been given. */
    if (have) {
        off = was;
        off.c_lflag &= ~(tcflag_t)(ECHO | ECHOE | ECHOK);
        off.c_lflag |= ECHONL;
        (void)tcsetattr(0, TCSAFLUSH, &off);
    }
    ask_say(prompt);
    ok = ask_line(buf, cap);
    if (have) {
        (void)tcsetattr(0, TCSANOW, &was);
    }
    return ok;
}

int ask_new_hash(const char *password, char *out, size_t cap) {
    static const char alphabet[] = "./0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    unsigned char r[16];
    char setting[32];
    const char *h;
    size_t i = 0;

    while (i < sizeof(r)) {
        ssize_t n = getrandom(r + i, sizeof(r) - i, 0);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return 0;
        }
        i += (size_t)n;
    }
    memcpy(setting, "$6$", 3);
    for (i = 0; i < sizeof(r); i++) {
        setting[3 + i] = alphabet[r[i] & 63u];
    }
    setting[3 + sizeof(r)] = '$';
    setting[4 + sizeof(r)] = 0;
    h = crypt(password, setting);
    if (!h || h[0] != '$' || strlen(h) >= cap) {
        return 0;
    }
    strcpy(out, h);
    return 1;
}
