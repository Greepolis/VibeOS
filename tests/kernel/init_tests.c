/* SPDX-License-Identifier: GPL-3.0-or-later */
/* init's supervision against a kernel that refuses processes (#303). init.c is
 * built with INIT_TEST, and this file answers its system calls: a boot has no way
 * to make its first fork fail. */
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>

int vibeos_main(int argc, char **argv, char **envp);
const char *init_test_service(int i, const char **arg);
int64_t init_test_call(int64_t nr, uint64_t a1, uint64_t a2, uint64_t a3);

#define SPAWN_TRIES 30      /* init.c's */
#define KIDS 64
static struct {
    const char *text;       /* /etc/giano/services */
    size_t read;
    size_t named;           /* how long the name is that the computer was given */
    char name[80];
    int refuse;             /* so many forks from now fail */
    int64_t next, clock, ends[KIDS];    /* a child's end, 0 for never */
    int64_t life;           /* of every child but `stays`, 0 for ever */
    int kids, forks, calls;
    char out[8192];
    size_t outn;
} K;
static jmp_buf g_out;
static const char *g_hostname;      /* /etc/hostname; 0: there is none */
static const char *g_vconsole;      /* /etc/vconsole.conf, the same */
static char g_keymap[64];           /* what /proc/giano/keymap was given */
static int g_stays = -1;

int64_t init_test_call(int64_t nr, uint64_t a1, uint64_t a2, uint64_t a3) {
    int i, any = 0;

    if (++K.calls > 5000) {
        longjmp(g_out, 1);
    }
    switch (nr) {
        case SYS_open:
            if (strcmp((const char *)(uintptr_t)a1, "/etc/hostname") == 0) {
                return g_hostname ? 6 : -2;
            }
            if (strcmp((const char *)(uintptr_t)a1, "/etc/vconsole.conf") == 0) {
                return g_vconsole ? 7 : -2;
            }
            if (strcmp((const char *)(uintptr_t)a1, "/proc/giano/keymap") == 0) {
                return a2 == 1 ? 8 : -13;
            }
            return 5;
        case SYS_sethostname:
            for (K.named = 0; K.named < a2; K.named++) {
                if (K.named < sizeof(K.name)) {
                    K.name[K.named] = ((const char *)(uintptr_t)a1)[K.named];
                }
            }
            return 0;
        case SYS_read: {
            if (a1 == 6 || a1 == 7) {
                const char *is = a1 == 6 ? g_hostname : g_vconsole;
                size_t n = strlen(is);

                n = n < a3 ? n : a3;
                memcpy((void *)(uintptr_t)a2, is, n);
                return (int64_t)n;
            }
            size_t left = strlen(K.text) - K.read;

            left = left < a3 ? left : a3;
            memcpy((void *)(uintptr_t)a2, K.text + K.read, left);
            K.read += left;
            return (int64_t)left;
        }
        case SYS_write:
            if (a1 == 8) {
                snprintf(g_keymap, sizeof(g_keymap), "%.*s", (int)a3, (const char *)(uintptr_t)a2);
                return strcmp(g_keymap, "zz") == 0 ? -22 : (int64_t)a3;
            }
            if (K.outn + a3 < sizeof(K.out)) {
                memcpy(K.out + K.outn, (const void *)(uintptr_t)a2, a3);
                K.outn += a3;
            }
            return (int64_t)a3;
        case SYS_fork:
            K.forks++;
            if (K.refuse > 0) {
                K.refuse--;
                return -11;
            }
            if (K.kids == KIDS) {
                longjmp(g_out, 1);
            }
            K.ends[K.kids] = K.life && K.kids != g_stays ? K.clock + K.life : 0;
            return 100 + K.kids++;
        case SYS_nanosleep:
            K.clock += *(const int64_t *)(uintptr_t)a1;
            return 0;
        case SYS_wait4:
            for (;;) {
                any = 0;
                for (i = 0; i < K.kids; i++) {
                    if (K.ends[i] > 0 && K.ends[i] <= K.clock) {
                        K.ends[i] = -1;
                        *(int64_t *)(uintptr_t)a2 = 0;
                        return 100 + i;
                    }
                    any |= K.ends[i] >= 0;
                }
                if (!any) {
                    return -10;
                }
                if (a3 & 1u) {
                    return 0;
                }
                if (K.clock > 400) {
                    longjmp(g_out, 2);  /* asleep, with services up: init's good end */
                }
                K.clock++;
            }
        default:
            return 1;
    }
}

/* What init did with `text`, the first `refuse` forks refused: 0 it ended, 1 it
 * ran wild, 2 it is waiting for what runs. */
static int run(const char *text, int refuse, int64_t life) {
    int r;

    memset(&K, 0, sizeof(K));
    K.text = text;
    K.refuse = refuse;
    K.life = life;
    r = setjmp(g_out);
    if (r == 0) {
        (void)vibeos_main(0, 0, 0);
    }
    return r;
}

/* Service `i` of the manifest init read, and its argument; `name` 0 for none. */
static int is_service(int i, const char *name, const char *want) {
    const char *arg, *is = init_test_service(i, &arg);

    if (!name || !is) {
        return !name && !is;
    }
    return strcmp(is, name) == 0 && strcmp(arg ? arg : "", want) == 0;
}

static int said(const char *what) {
    int n = 0;
    const char *p = K.out;

    while ((p = strstr(p, what)) != 0) {
        n++;
        p++;
    }
    return n;
}

#define NEED(c, why) do { if (!(c)) { printf("FAIL:init %s\n%s", why, K.out); return 1; } } while (0)

int main(void) {
    int r;

    r = run("a /bin/a 2 0\nb /bin/b 0 0\n", 0, 0);
    NEED(r == 2 && K.forks == 2 && said("SVC_START") == 2 && !said("FAILED"), "two services, started once each");

    NEED(K.named == 0, "no /etc/hostname, no name given");
    g_hostname = "studio-1 \nanother\n";
    r = run("a /bin/a 2 0\n", 0, 0);
    NEED(r == 2 && K.forks == 1 && K.named == 8 && memcmp(K.name, "studio-1", 8) == 0, "its first line names the computer");
    g_hostname = "\n";
    (void)run("a /bin/a 2 0\n", 0, 0);
    NEED(K.named == 0, "an empty line does not");
    g_hostname = "0123456789012345678901234567890123456789012345678901234567890123456789";
    (void)run("a /bin/a 2 0\n", 0, 0);
    NEED(K.named == 64, "and no name is longer than the kernel keeps");
    g_hostname = 0;
    {
        static const struct { const char *text, *want; } k[] = {
            {"KEYMAP=us\n", "us"}, {"# no\nFONT=x\nKEYMAP=\"it\"\nKEYMAP=us\n", "it"}, {"KEYMAP=us", "us"},
            {"XKEYMAP=us\n", ""}, {"KEYMAP=\n", ""}, {"KEYM", ""}, {"", ""}, {"KEYMAP=zz\n", "zz"},
        };
        unsigned i;

        for (i = 0; i < sizeof(k) / sizeof(k[0]); i++) {
            g_vconsole = k[i].text;
            g_keymap[0] = 0;
            r = run("a /bin/a 2 0\n", 0, 0);
            NEED(r == 2 && K.forks == 1 && strcmp(g_keymap, k[i].want) == 0, "the keyboard is vconsole.conf's");
            NEED(said("KEYMAP unknown") == (strcmp(k[i].want, "zz") == 0), "and one the kernel has not is said");
        }
        g_vconsole = 0;
    }

    r = run("a /bin/a 2 0 -l  \t \nb /bin/b 2 0 -x # why\nc /bin/c 2 0 one two\nd /bin/d 2 0", 0, 0);
    NEED(r == 2 && K.forks == 3 && is_service(0, "a", "-l") && is_service(1, "b", "-x") &&
         is_service(2, "d", "") && is_service(3, 0, 0), "an argument ends at its blank, and a line with two is refused");

    r = run("a /bin/a 2 0\n", 1, 0);
    NEED(r == 2 && K.forks == 2 && said("SVC_START a") == 1 && said("SVC_SPAWN_FAILED a 11") == 1,
         "the only service, refused once, is started");
    NEED(K.clock >= 1, "a second later");

    r = run("a /bin/a 0 0\nb /bin/b 0 0\n", 1, 0);
    NEED(r == 2 && said("SVC_START a") == 1 && said("SVC_START b") == 1, "the first refused, the second not");

    r = run("a /bin/a 2 0\n", 1000000, 0);
    NEED(r == 0 && K.forks == SPAWN_TRIES + 1 && said("SVC_FAILED a") == 1 && said("SVC_SPAWN_FAILED") == 1,
         "refused for ever is given up, and init ends");

    r = run("login /usr/bin/login 0 2\n", 100, 0);
    NEED(r == 2 && K.forks == 101 && said("SVC_START login") == 1, "a login is never given up");

    /* The one that says this system works waits for all of it (F4 step 3); its
     * own child refused, it is not lost. */
    g_stays = 1;    /* a, made after the first ten seconds' child */
    r = run("a /bin/a 0 0\ngood /bin/good 0 3\n", 3, 5);
    NEED(r == 2 && said("SVC_START a") == 1 && K.kids == 4 && K.forks == 7,
         "a service late to start has the ten seconds counted again");
    g_stays = -1;
    r = run("good /bin/good 0 3\n", 1, 5);
    NEED(K.forks == 3 && K.clock >= 6 && !said("FAILED"), "the ten seconds' child refused: asked again, then settled");
    printf("reason=init_tests_pass\n");
    return 0;
}
