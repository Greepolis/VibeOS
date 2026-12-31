/* SPDX-License-Identifier: GPL-3.0-or-later */
/* giano-session (docs/ui-design/desktop-environments.md, DE2): what a user gets after
 * the password.
 *
 *     giano-session <shell>
 *
 * login runs it as the user, leading a session of its own on the console. The name of
 * the session is in ~/.config/giano/session, or in /etc/giano/session for everybody:
 * "text", or no name at all, is the shell. Any other is
 * /usr/share/wayland-sessions/<name>.desktop, whose Exec line is run with the console's
 * keyboard off, so that what is typed in a window is not also typed at the shell.
 *
 * A graphic session that fails is started again once; failing twice within thirty
 * seconds it leaves the user at the shell, with the reason on the screen. So nothing
 * here may stand between a user and the shell: what cannot be read, found or run is
 * a reason to print, never one to stop at. */

#define _GNU_SOURCE 1

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef SESSION_FILE
#define SESSION_FILE "/etc/giano/session"
#endif
#ifndef SESSIONS_DIR
#define SESSIONS_DIR "/usr/share/wayland-sessions"
#endif
#ifndef SPLASH
#define SPLASH "/usr/lib/giano/splash"      /* that the desktop is loading (giano_splash.c) */
#endif
#define FAILS_WITHIN 30     /* seconds */
/* <linux/kd.h>, which musl does not carry. */
#define KDSKBMODE 0x4B45
#define K_UNICODE 3
#define K_OFF 4
#define ARGS 32

static volatile sig_atomic_t g_child, g_ended;

/* The session's own end is passed on: a compositor takes a terminal's hang-up for
 * "read your settings again". */
static void on_end(int sig) {
    (void)sig;
    g_ended = 1;
    if (g_child > 0) {
        kill((pid_t)g_child, SIGTERM);
    }
}

static void keyboard(int on) {
    (void)ioctl(0, KDSKBMODE, on ? K_UNICODE : K_OFF);
}

/* The shell, as login starts it. `argv0` is "-" and its name. */
static void text(const char *shell) {
    char argv0[160];
    const char *base = strrchr(shell, '/');

    snprintf(argv0, sizeof(argv0), "-%s", base ? base + 1 : shell);
    unsetenv("XDG_SESSION_TYPE");
    execl(shell, argv0, (char *)0);
    dprintf(2, "giano-session: cannot run %s\n", shell);
    _exit(127);
}

/* The first line of `path`, without the spaces around it; 0 if there is none. */
static int first_line(const char *path, char *out, size_t cap) {
    FILE *f = fopen(path, "re");
    char *s, *e;

    if (!f) {
        return 0;
    }
    s = fgets(out, (int)cap, f);
    fclose(f);
    if (!s) {
        return 0;
    }
    s += strspn(s, " \t");
    e = s + strcspn(s, "\r\n");
    while (e > s && (e[-1] == ' ' || e[-1] == '\t')) {
        e--;
    }
    *e = 0;
    memmove(out, s, (size_t)(e - s) + 1u);
    return out[0] != 0;
}

/* A name is a file's in one directory, and not a way out of it. */
static int name_ok(const char *n) {
    return n[0] != '.' && n[strspn(n, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-")] == 0;
}

/* The value of `key` in the [Desktop Entry] group. */
static int entry(const char *path, const char *key, char *out, size_t cap) {
    char line[1024];
    const size_t n = strlen(key);
    int in = 0, found = 0;
    FILE *f = fopen(path, "re");

    while (f && !found && fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (line[0] == '[') {
            in = strcmp(line, "[Desktop Entry]") == 0;
        } else if (in && strncmp(line, key, n) == 0) {
            const char *v = line + n;

            v += strspn(v, " \t");
            if (*v == '=') {
                v += 1 + strspn(v + 1, " \t");
                snprintf(out, cap, "%s", v);
                found = out[0] != 0;
            }
        }
    }
    if (f) {
        fclose(f);
    }
    return found;
}

/* The Exec line in its words, as the desktop entry specification quotes them: "..."
 * with a backslash before what would end it. %f and its like are for programs that open
 * files: a session is given none. How many; 0 for a line that is not one. */
static int words(char *s, char *argv[ARGS]) {
    int n = 0;

    for (;;) {
        char *to;
        int quoted = 0;

        s += strspn(s, " \t");
        if (!*s || n == ARGS - 1) {
            break;
        }
        argv[n] = to = s;
        for (; *s && (quoted || (*s != ' ' && *s != '\t')); s++) {
            if (*s == '"') {
                quoted = !quoted;
            } else if (quoted && *s == '\\' && s[1]) {
                *to++ = *++s;
            } else if (*s == '%' && s[1]) {
                s++;
                if (*s == '%') {
                    *to++ = '%';
                }
            } else {
                *to++ = *s;
            }
        }
        if (quoted) {
            return 0;
        }
        if (*s) {
            s++;
        }
        if (to != argv[n]) {
            n++;
        }
        *to = 0;
    }
    argv[n] = 0;
    return *s ? 0 : n;
}

/* The last line of `path` that says anything: what a program says before it gives up. */
static int last_line(const char *path, char *out, size_t cap) {
    char line[256];
    FILE *f = fopen(path, "re");

    out[0] = 0;
    while (f && fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (line[strspn(line, " \t")]) {
            snprintf(out, cap, "%s", line);
        }
    }
    if (f) {
        fclose(f);
    }
    return out[0] != 0;
}

/* Beside a session, and ended with it. Not being there is no reason to say anything. */
static pid_t splash(void) {
    const pid_t me = getpid(), pid = fork();

    if (pid == 0) {
        signal(SIGTERM, SIG_DFL);
        signal(SIGHUP, SIG_DFL);
        (void)prctl(PR_SET_PDEATHSIG, SIGTERM);
        if (getppid() == me) {
            execl(SPLASH, "giano-splash", (char *)0);
        }
        _exit(0);
    }
    return pid;
}

/* Runs it to its end. What it says goes to `log`, after what an earlier try said: the
 * screen is its own meanwhile. */
static int once(char *argv[], const char *log) {
    int status = 0;
    sigset_t two, old;
    pid_t pid, me, beside;

    /* Not between the fork and knowing the child: an end asked for then would be
     * passed on to nobody. */
    sigemptyset(&two);
    sigaddset(&two, SIGTERM);
    sigaddset(&two, SIGHUP);
    sigprocmask(SIG_BLOCK, &two, &old);
    keyboard(0);
    me = getpid();
    pid = fork();
    if (pid == 0) {
        const int fd = open(log, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | O_NOFOLLOW, 0600);

        signal(SIGTERM, SIG_DFL);
        signal(SIGHUP, SIG_DFL);
        sigprocmask(SIG_SETMASK, &old, 0);
        /* If this is killed outright, nobody passes the end on, and a compositor
         * would keep the screen and the next login's keyboard. */
        (void)prctl(PR_SET_PDEATHSIG, SIGTERM);
        if (getppid() != me) {
            _exit(1);
        }
        if (fd >= 0) {
            dup2(fd, 1);
            dup2(fd, 2);
        }
        execvp(argv[0], argv);
        dprintf(2, "cannot run %s: %s\n", argv[0], strerror(errno));
        _exit(127);
    }
    g_child = pid;
    sigprocmask(SIG_SETMASK, &old, 0);
    beside = pid > 0 ? splash() : -1;
    if (pid < 0) {
        status = 0x7F00;
    }
    while (pid > 0 && waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    g_child = 0;
    if (beside > 0) {
        kill(beside, SIGTERM);
        while (waitpid(beside, 0, 0) < 0 && errno == EINTR) {
        }
    }
    keyboard(1);
    return status;
}

static long now(void) {
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long)t.tv_sec;
}

int main(int argc, char *argv[]) {
    char name[128], path[256], line[1024], type[64], log[256];
    char *words_of[ARGS];
    const char *shell = argc == 2 ? argv[1] : "/bin/sh", *home = getenv("HOME"), *run = getenv("XDG_RUNTIME_DIR");
    const char *tell = getenv("GIANO_SCREEN");
    long failed_at = -1;
    int own = 0;

    /* login's screen says the desktop is loading until this closes: when a shell
     * takes this program's place, and not in anything it starts. */
    if (tell) {
        (void)fcntl(atoi(tell), F_SETFD, FD_CLOEXEC);
        unsetenv("GIANO_SCREEN");
    }

    if (home) {
        snprintf(path, sizeof(path), "%s/.config/giano/session", home);
        own = first_line(path, name, sizeof(name));
    }
    if ((!own && !first_line(SESSION_FILE, name, sizeof(name))) || strcmp(name, "text") == 0) {
        text(shell);
    }
    if (!name_ok(name)) {
        printf("giano-session: \"%s\" is not a session's name; this is the text console\n", name);
        fflush(stdout);
        text(shell);
    }
    snprintf(path, sizeof(path), "%s/%s.desktop", SESSIONS_DIR, name);
    if (!entry(path, "Exec", line, sizeof(line)) || words(line, words_of) == 0) {
        printf("giano-session: there is no session \"%s\" (%s); this is the text console\n", name, path);
        fflush(stdout);
        text(shell);
    }
    if (entry(path, "DesktopNames", type, sizeof(type))) {
        type[strcspn(type, ";")] = 0;
        setenv("XDG_CURRENT_DESKTOP", type, 1);
    }
    setenv("XDG_SESSION_TYPE", "wayland", 1);
    setenv("XDG_SESSION_DESKTOP", name, 1);
    setenv("LIBSEAT_BACKEND", "seatd", 0);
    setenv("WLR_RENDERER", "pixman", 0);        /* there is no GPU to ask */
    snprintf(log, sizeof(log), "%s/session.log", run ? run : "/tmp");
    (void)unlink(log);
    signal(SIGTERM, on_end);
    signal(SIGHUP, on_end);

    for (;;) {
        const int status = once(words_of, log);
        const long t = now();

        if (g_ended || status == 0) {
            return 0;                           /* logged out: login asks who is next */
        }
        if (failed_at >= 0 && t - failed_at <= FAILS_WITHIN) {
            char why[256] = "";

            if (last_line(log, why, sizeof(why))) {
                for (char *c = why; *c; c++) {
                    if ((unsigned char)*c < ' ' || *c == 127) {
                        *c = ' ';               /* a program's words, not its escapes */
                    }
                }
            }
            if (WIFSIGNALED(status)) {
                printf("giano-session: \"%s\" failed twice, killed by signal %d\n", name, WTERMSIG(status));
            } else {
                printf("giano-session: \"%s\" failed twice, with status %d\n", name, WEXITSTATUS(status));
            }
            if (why[0]) {
                printf("  %s\n", why);
            }
            printf("  this is the text console; what it said is in %s\n", log);
            fflush(stdout);
            signal(SIGTERM, SIG_DFL);
            signal(SIGHUP, SIG_DFL);
            text(shell);
        }
        failed_at = t;
    }
}
