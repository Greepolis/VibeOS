/* SPDX-License-Identifier: GPL-3.0-or-later */
/* login (docs/shell/s2.md): who is at this terminal, and their session.
 *
 * Runs as root on a terminal, as init's service on the console. It asks for a
 * name and a password, checks them against /etc/shadow, and starts the user's
 * shell in a session of its own: the terminal made that session's, the user's
 * groups and ids, the home directory, a clean environment. It stays the
 * session's parent, and when the shell ends it asks again - `exit` is a logout,
 * not the end of the machine.
 *
 * An account whose hash is "!firstboot" has no password yet: a machine that
 * ships must not ship with one everybody knows. It is asked for here, before
 * anybody can log in, and written to /etc/shadow. */

#define _GNU_SOURCE 1

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <net/if.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "ask.h"
#include "screen.h"

#define PASSWD_FILE "/etc/passwd"
#define SHADOW_FILE "/etc/shadow"
#define OS_RELEASE "/etc/os-release"
#define BANNER_FILE "/etc/giano/banner"
#define BANNER_COLUMNS 56u
#define THEME_FILE "/etc/giano/theme"
#define THEMES "/etc/giano/themes/"
#define SESSION_FILE "/etc/giano/session"
#define PIO_CMAP 0x4B71          /* linux/kd.h: the console's sixteen colours */
#define SHADOW_NEW "/etc/shadow.new"
#define FIRSTBOOT "!firstboot"
#define SHADOW_MAX 8192
#define MIN_PASSWORD 8u

/* Hashed in place of a real one for a name that does not exist or cannot log
 * in, so that how long the answer takes does not say which names do. */
#define DUMMY_HASH "$6$vibeosdummysalt$0US6Mv0G3alNupRNbIpFDp5qniJQRJgD/25LfUV4hNeiK70XRH/GfamO35Lg2EGF286hrC0S8NtsXThuO0GJq/"

typedef struct {
    char name[32];
    char home[128];
    char shell[128];
    uid_t uid;
    gid_t gid;
} account_t;

static struct termios g_sane;
static int g_have_sane;
static int g_drawn;             /* the questions are on the screen too */
static int g_tell = -1;         /* the session's end of a pipe: closed when it is a text one */

/* On the console, of a system whose session is a desktop. Not on the text one's: its
 * console is where everything else it says is. */
static void draw(void) {
    char name[64] = "";
    struct stat st;
    FILE *f;

    g_drawn = 0;
    if (fstat(0, &st) != 0 || !S_ISCHR(st.st_mode) || st.st_rdev != makedev(5, 1)) {
        return;
    }
    f = fopen(SESSION_FILE, "re");
    if (!f) {
        return;
    }
    (void)!fgets(name, sizeof(name), f);
    fclose(f);
    name[strcspn(name, " \t\r\n")] = 0;
    g_drawn = name[0] && strcmp(name, "text") != 0 && screen_open();
}

/* What was typed is refused: said where it is asked for. */
static void refuse(const char *why) {
    if (g_drawn) {
        screen_message(why);
    }
}

static int ask_secret(int n, const char *prompt, char *buf, size_t cap) {
    return g_drawn ? screen_ask(n, prompt, 1, buf, cap) : ask_password(prompt, buf, cap);
}

/* The n-th ':' field of `line`, copied. */
static int field(const char *line, int n, char *out, size_t cap) {
    const char *p = line;
    size_t k = 0;

    while (n-- > 0) {
        p = strchr(p, ':');
        if (!p) {
            return 0;
        }
        p++;
    }
    while (*p && *p != ':' && *p != '\n' && k + 1 < cap) {
        out[k++] = *p++;
    }
    out[k] = 0;
    return 1;
}

static int same_name(const char *line, const char *name) {
    size_t n = strlen(name);

    return n > 0 && strncmp(line, name, n) == 0 && line[n] == ':';
}

/* One whole line, or the next one if it does not fit (M-304). fgets hands
 * an overlong line back in pieces, and the second piece is read as a line of
 * its own - so a field a user may set (the comment in /etc/passwd) long
 * enough to wrap could start a piece that looks like somebody's account. */
static int whole_line(char *line, size_t cap, FILE *f) {
    while (fgets(line, (int)cap, f)) {
        size_t n = strlen(line);
        int c;

        if (n > 0 && line[n - 1] == '\n') {
            return 1;
        }
        c = fgetc(f);
        if (c == EOF || c == '\n') {
            return 1;   /* the last line, or one that fits to the byte */
        }
        while (c != EOF && c != '\n') {
            c = fgetc(f);
        }
    }
    return 0;
}

static int find_account(const char *name, account_t *a) {
    char line[512], num[16];
    FILE *f;
    int found = 0;

    if (strchr(name, ':') || strlen(name) >= sizeof(a->name)) {
        return 0;
    }
    f = fopen(PASSWD_FILE, "r");
    if (!f) {
        return 0;
    }
    while (!found && whole_line(line, sizeof(line), f)) {
        if (!same_name(line, name)) {
            continue;
        }
        strcpy(a->name, name);
        found = field(line, 2, num, sizeof(num));
        a->uid = (uid_t)strtoul(num, 0, 10);
        found = found && field(line, 3, num, sizeof(num));
        a->gid = (gid_t)strtoul(num, 0, 10);
        found = found && field(line, 5, a->home, sizeof(a->home)) && field(line, 6, a->shell, sizeof(a->shell)) &&
                a->shell[0] == '/';
    }
    fclose(f);
    return found;
}

static int shadow_hash(const char *name, char *hash, size_t cap) {
    char line[512];
    FILE *f = fopen(SHADOW_FILE, "r");
    int found = 0;

    if (!f) {
        return 0;
    }
    while (!found && whole_line(line, sizeof(line), f)) {
        if (same_name(line, name)) {
            found = field(line, 1, hash, cap);
        }
    }
    explicit_bzero(line, sizeof(line));
    fclose(f);
    return found;
}

/* Every byte looked at, whatever the first difference: the time this takes
 * must not say how much of a guess was right. */
static int same_hash(const char *a, const char *b) {
    size_t la = strlen(a), lb = strlen(b), i;
    unsigned char diff = (unsigned char)(la != lb);

    for (i = 0; i < la && i < lb; i++) {
        diff |= (unsigned char)(a[i] ^ b[i]);
    }
    return diff == 0;
}

static int check_password(const char *name, const char *password, account_t *a) {
    char hash[160];
    const char *got;
    int usable = find_account(name, a) && shadow_hash(name, hash, sizeof(hash)) && strncmp(hash, "$6$", 3) == 0;

    /* "!", "*", an empty field and !firstboot are no password at all - and so
     * is any scheme but SHA-512, the one new_hash writes (M-304): a C library
     * accepts MD5 and DES too, and a shadow line carrying one is a password
     * nobody here chose that strength for. */
    got = crypt(password, usable ? hash : DUMMY_HASH);
    usable = usable && got && same_hash(got, hash);
    explicit_bzero(hash, sizeof(hash));
    return usable;
}

/* ---- the first boot ------------------------------------------------------- */

/* The whole file written beside it and renamed over it: a power cut leaves the
 * old shadow or the new one, never half of one and nobody able to log in. */
static int shadow_store(const char *text, size_t n) {
    size_t done = 0;
    int fd = open(SHADOW_NEW, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600), dir;

    if (fd < 0) {
        return 0;
    }
    if (fchmod(fd, 0600) != 0) {
        close(fd);
        return 0;
    }
    while (done < n) {
        ssize_t w = write(fd, text + done, n - done);
        if (w <= 0) {
            close(fd);
            unlink(SHADOW_NEW);
            return 0;
        }
        done += (size_t)w;
    }
    if (fsync(fd) != 0 || close(fd) != 0 || rename(SHADOW_NEW, SHADOW_FILE) != 0) {
        unlink(SHADOW_NEW);
        return 0;
    }
    dir = open("/etc", O_RDONLY | O_DIRECTORY);
    if (dir >= 0) {
        (void)fsync(dir);
        close(dir);
    }
    return 1;
}

/* Sets the first account still waiting for a password. 1 if it did, 0 if none
 * waits, -1 at end of input or on a failure. */
static int first_boot_one(void) {
    static char text[SHADOW_MAX], out[SHADOW_MAX];
    char name[32], one[128], two[128], hash[160], prompt[80];
    const char *at, *wrong = 0;
    char *mark;
    size_t n, before;
    ssize_t r;
    int fd = open(SHADOW_FILE, O_RDONLY);

    if (fd < 0) {
        return 0;
    }
    /* The whole file, or nothing (M-304): one read could come back short,
     * and the rewrite below would then have stored only that much - every
     * account after it gone. A file that does not fit is not rewritten, and
     * neither is one a read failed in: an error is not the end of the file. */
    n = 0;
    while (n < sizeof(text) - 1) {
        r = read(fd, text + n, sizeof(text) - 1 - n);
        if (r < 0 && errno == EINTR) {
            continue;
        }
        if (r < 0) {
            close(fd);
            ask_say("login: cannot read /etc/shadow\n");
            return -1;
        }
        if (r == 0) {
            break;
        }
        n += (size_t)r;
    }
    if (n == sizeof(text) - 1 && read(fd, two, 1) > 0) {
        close(fd);
        ask_say("login: /etc/shadow is too long to rewrite\n");
        return -1;
    }
    close(fd);
    if (n == 0) {
        return 0;
    }
    text[n] = 0;
    mark = strstr(text, ":" FIRSTBOOT ":");
    if (!mark) {
        return 0;
    }
    at = mark;
    while (at > text && at[-1] != '\n') {
        at--;
    }
    if ((size_t)(mark - at) >= sizeof(name)) {
        return -1;
    }
    memcpy(name, at, (size_t)(mark - at));
    name[mark - at] = 0;
    for (;;) {
        snprintf(prompt, sizeof(prompt), "Choose a password for %s", name);
        if (g_drawn) {
            screen_form(prompt, "New password, at least 8 characters", "Again", wrong);
        }
        snprintf(prompt, sizeof(prompt), "New password for %s: ", name);
        if (!ask_secret(0, prompt, one, sizeof(one))) {
            return -1;
        }
        if (strlen(one) < MIN_PASSWORD) {
            wrong = "At least 8 characters";
            ask_say("At least 8 characters.\n");
            continue;
        }
        r = ask_secret(1, "Again: ", two, sizeof(two));
        if (!r) {
            explicit_bzero(one, sizeof(one));
            return -1;
        }
        if (r == 2) {
            wrong = 0;
            continue;
        }
        if (strcmp(one, two) == 0) {
            break;
        }
        wrong = "The two differ";
        ask_say("They differ.\n");
    }
    r = ask_new_hash(one, hash, sizeof(hash));
    explicit_bzero(one, sizeof(one));
    explicit_bzero(two, sizeof(two));
    if (!r) {
        ask_say("login: could not make a password hash\n");
        return -1;
    }
    before = (size_t)(mark + 1 - text);
    if (before + strlen(hash) + (n - before - strlen(FIRSTBOOT)) >= sizeof(out)) {
        return -1;
    }
    memcpy(out, text, before);
    strcpy(out + before, hash);
    memcpy(out + before + strlen(hash), mark + 1 + strlen(FIRSTBOOT), n - before - strlen(FIRSTBOOT));
    n = before + strlen(hash) + (n - before - strlen(FIRSTBOOT));
    if (!shadow_store(out, n)) {
        ask_say("login: could not write the password\n");
        return -1;
    }
    return 1;
}

/* ---- the session ----------------------------------------------------------- */

static void set_signals(void (*how)(int)) {
    static const int sigs[] = {SIGINT, SIGQUIT, SIGTSTP, SIGTTIN, SIGTTOU, SIGHUP};
    size_t i;

    for (i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++) {
        signal(sigs[i], how);
    }
}

/* VERSION_ID from /etc/os-release, without its quotes. */
static void system_version(char *out, size_t cap) {
    char line[128];
    FILE *f = fopen(OS_RELEASE, "r");

    snprintf(out, cap, "?");
    if (!f) {
        return;
    }
    while (whole_line(line, sizeof(line), f)) {
        if (strncmp(line, "VERSION_ID=", 11) == 0) {
            snprintf(out, cap, "%.*s", (int)strcspn(line + 11 + (line[11] == '"'), "\"\r\n"),
                     line + 11 + (line[11] == '"'));
        }
    }
    fclose(f);
}

/* What ${name} stands for in the banner; 0 for a name nobody knows, which is
 * then printed as it is written. */
static void network_address(char *buf, size_t cap) {
    struct ifreq r;
    struct sockaddr_in a;
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);

    snprintf(buf, cap, "offline");
    memset(&r, 0, sizeof(r));
    strcpy(r.ifr_name, "eth0");
    if (s >= 0 && ioctl(s, SIOCGIFADDR, &r) == 0) {
        memcpy(&a, &r.ifr_addr, sizeof(a));
        if (a.sin_addr.s_addr != 0) {
            (void)inet_ntop(AF_INET, &a.sin_addr, buf, (socklen_t)cap);
        }
    }
    if (s >= 0) {
        close(s);
    }
}

static const char *banner_value(const char *name, size_t n, char *buf, size_t cap) {
    static const struct { const char *name, *text; } colours[] = {
        {"cyan", "\033[1;36m"}, {"magenta", "\033[1;35m"}, {"yellow", "\033[1;33m"},
        {"grey", "\033[90m"}, {"reset", "\033[0m"}
    };
    struct utsname u;
    size_t i;

    for (i = 0; i < sizeof(colours) / sizeof(colours[0]); i++) {
        if (n == strlen(colours[i].name) && strncmp(name, colours[i].name, n) == 0) {
            return colours[i].text;
        }
    }
    if (n == 7 && strncmp(name, "version", n) == 0) {
        system_version(buf, cap);
    } else if (n == 7 && strncmp(name, "machine", n) == 0) {
        snprintf(buf, cap, "%s", uname(&u) == 0 ? u.machine : "?");
    } else if (n == 4 && strncmp(name, "cpus", n) == 0) {
        snprintf(buf, cap, "%ld", sysconf(_SC_NPROCESSORS_ONLN));
    } else if (n == 6 && strncmp(name, "memory", n) == 0) {
        snprintf(buf, cap, "%lld", (long long)sysconf(_SC_PHYS_PAGES) * sysconf(_SC_PAGESIZE) / (1024 * 1024));
    } else if (n == 3 && strncmp(name, "net", n) == 0) {
        network_address(buf, cap);
    } else {
        return 0;
    }
    return buf;
}

/* The name of the system, large, before a session's first prompt: here and not
 * in the shell, so that a script or a shell inside a shell never prints it. The
 * file is the administrator's to change, and an empty one prints nothing. In one
 * write, or another core's lines would land inside the drawing. */
static void banner(void) {
    char text[2048], out[4096], value[72];
    struct winsize w;
    size_t n, i = 0, k = 0;
    FILE *f = fopen(BANNER_FILE, "r");

    if (!f) {
        return;
    }
    n = fread(text, 1, sizeof(text) - 1, f);
    fclose(f);
    text[n] = 0;
    if (n == 0) {
        return;
    }
    if (ioctl(1, TIOCGWINSZ, &w) == 0 && w.ws_col > 0 && w.ws_col < BANNER_COLUMNS) {
        ask_say(":: Giano OS ::\n");
        return;
    }
    while (i < n && k + 1 < sizeof(out)) {
        const char *end = text[i] == '$' && text[i + 1] == '{' ? strchr(text + i, '}') : 0;
        const char *v = end ? banner_value(text + i + 2, (size_t)(end - text) - i - 2, value, sizeof(value)) : 0;

        if (!v) {
            out[k++] = text[i++];
            continue;
        }
        while (*v && k + 1 < sizeof(out)) {
            out[k++] = *v++;
        }
        i = (size_t)(end - text) + 1;
    }
    out[k] = 0;
    ask_say(out);
}

/* The screen's colours, from the theme named in /etc/giano/theme: sixteen lines
 * that begin with RRGGBB, any other being a comment. A file that is not there or
 * does not hold sixteen changes nothing, and neither does a terminal that is
 * not the screen's. */
static void theme(void) {
    char name[64], path[sizeof(THEMES) + sizeof(name)], line[128];
    unsigned char map[48];
    unsigned int n = 0, r, g, b;
    FILE *f = fopen(THEME_FILE, "r");

    if (!f) {
        return;
    }
    name[0] = 0;
    (void)!fgets(name, sizeof(name), f);
    fclose(f);
    name[strcspn(name, " \t\r\n")] = 0;
    if (!name[0] || strchr(name, '/')) {
        return;
    }
    snprintf(path, sizeof(path), "%s%s", THEMES, name);
    f = fopen(path, "r");
    if (!f) {
        return;
    }
    while (n < 16u && fgets(line, sizeof(line), f)) {
        if (strspn(line, "0123456789abcdefABCDEF") == 6u && sscanf(line, "%2x%2x%2x", &r, &g, &b) == 3) {
            map[3u * n] = (unsigned char)r;
            map[3u * n + 1u] = (unsigned char)g;
            map[3u * n + 2u] = (unsigned char)b;
            n++;
        }
    }
    fclose(f);
    if (n == 16u) {
        (void)ioctl(0, PIO_CMAP, map);
    }
}

/* /run/user/<uid>, a user's own place until the next boot: a Wayland compositor's
 * socket is there. Made while this is still root, whose /run is; what is there under
 * that name and is not a directory is not used. */
static int runtime_dir(const account_t *a, char *path, size_t cap) {
    struct stat st;

    snprintf(path, cap, "/run/user/%u", (unsigned)a->uid);
    (void)mkdir("/run/user", 0755);
    (void)mkdir(path, 0700);
    return lstat(path, &st) == 0 && S_ISDIR(st.st_mode) && chown(path, a->uid, a->gid) == 0 && chmod(path, 0700) == 0;
}

/* Never returns. Any step that fails ends the attempt: a shell started with
 * the wrong ids would be worse than none. */
static void become(const account_t *a) {
    char arg0[sizeof(a->shell) + 1];
    const char *base = strrchr(a->shell, '/');
    char *argv[2], *none[1] = {0}, run[64];
    int have_run, console = 0;

    set_signals(SIG_DFL);
    /* What login itself carried that the session must not inherit (M-304):
     * a blocked signal stays blocked across exec, a umask is kept, and any
     * descriptor login held open - the shadow file among them, had one been
     * left - would be the user's to read. */
    {
        sigset_t all;
        int fd;

        sigemptyset(&all);
        (void)sigprocmask(SIG_SETMASK, &all, 0);
        (void)umask(022);
        for (fd = 3; fd < 256; fd++) {
            if (fd != g_tell) {
                (void)close(fd);
            }
        }
    }
    if (setsid() < 0) {
        ask_say("login: cannot give the session its terminal\n");
        _exit(1);
    }
    /* The console's descriptions for the session, opened now that it is a
     * session: its end revokes exactly these (H-045), so nothing it leaves
     * behind can read the next login, and login's own stay usable. Only for
     * the console, which is what the revocation covers, and asked by the
     * device rather than by name: ttyname sent a pseudo-terminal's session to
     * the console in the boot's LOGINT. */
    {
        struct stat st;

        if (fstat(0, &st) == 0 && S_ISCHR(st.st_mode) && st.st_rdev == makedev(5, 1)) {
            int fd = open("/dev/console", O_RDWR | O_NOCTTY);

            console = 1;
            if (fd < 0 || dup2(fd, 0) < 0 || dup2(fd, 1) < 0 || dup2(fd, 2) < 0) {
                ask_say("login: cannot open the terminal for the session\n");
                _exit(1);
            }
            if (fd > 2) {
                close(fd);
            }
        }
    }
    if (ioctl(0, TIOCSCTTY, 1) != 0) {
        ask_say("login: cannot give the session its terminal\n");
        _exit(1);
    }
    have_run = runtime_dir(a, run, sizeof(run));
    if (initgroups(a->name, a->gid) != 0 || setgid(a->gid) != 0 || setuid(a->uid) != 0) {
        ask_say("login: cannot become that user\n");
        _exit(1);
    }
    /* Asked rather than assumed: a process that could get root back has not
     * become the user. */
    if (getuid() != a->uid || geteuid() != a->uid || getgid() != a->gid || getegid() != a->gid ||
        (a->uid != 0 && setuid(0) == 0)) {
        ask_say("login: the ids did not change\n");
        _exit(1);
    }
    if (chdir(a->home) != 0) {
        ask_say("login: no home directory, starting in /\n");
        if (chdir("/") != 0) {
            _exit(1);
        }
    }
    clearenv();
    setenv("HOME", a->home, 1);
    setenv("USER", a->name, 1);
    setenv("LOGNAME", a->name, 1);
    setenv("SHELL", a->shell, 1);
    setenv("PATH", a->uid == 0 ? "/usr/bin" : "/usr/bin", 1);
    setenv("TERM", "linux", 1);
    if (have_run) {
        setenv("XDG_RUNTIME_DIR", run, 1);
    }
    /* For the shells that take a prompt from here: bash has vsh's fields, with
     * its status in red when it is not zero. vsh draws its own. */
#define PS1_OF(user_ground, mark) \
    "\\[\\e[30;" user_ground "m\\] \\u \\[\\e[96;48;5;236m\\] \\w \\[\\e[0m\\e[1;31m\\]${?#0}\\[\\e[0m\\] " \
    "\\[\\e[1;" mark "\\[\\e[0m\\] "
    setenv("PS1", a->uid == 0 ? PS1_OF("45", "33m\\]#") : PS1_OF("46", "35m\\]\xe2\x9d\xaf"), 1);
    /* "-sh": what tells a shell it is a login shell. */
    snprintf(arg0, sizeof(arg0), "-%s", base ? base + 1 : a->shell);
    argv[0] = arg0;
    argv[1] = 0;
    (void)none;
    banner();
    /* The shell or a graphic session (user/session/giano_session.c). On the console
     * only, whose keyboard and screen that is; and a system without it is the shell. */
    if (console) {
        if (g_tell >= 0) {
            char at[12];

            snprintf(at, sizeof(at), "%d", g_tell);
            setenv("GIANO_SCREEN", at, 1);
        }
        execl("/usr/bin/giano-session", "giano-session", a->shell, (char *)0);
    }
    if (g_tell >= 0) {
        close(g_tell);
        unsetenv("GIANO_SCREEN");
    }
    execv(a->shell, argv);
    ask_say("login: cannot run the shell\n");
    _exit(127);
}

/* Longer after each failure in a row, up to half a minute, and back to the
 * start after a login that worked (M-304): a fixed two seconds let a guesser
 * try thirty passwords a minute for ever. */
static unsigned g_failures;

static void pause_after_failure(void) {
    struct timespec t = {.tv_sec = 2, .tv_nsec = 0};
    unsigned k;

    for (k = 0; k < g_failures && t.tv_sec < 30; k++) {
        t.tv_sec *= 2;
    }
    if (t.tv_sec > 30) {
        t.tv_sec = 30;
    }
    g_failures++;

    while (nanosleep(&t, &t) != 0 && errno == EINTR) {
    }
}

/* Who tried and how it went (M-304), one line each: the time, the result and
 * the account. A name that is no account is not written down - it is often a
 * password typed at the wrong prompt - and the file is root's to read. Kept
 * to a size by one old copy, so guessing all night does not fill the disk. */
#define AUTH_LOG "/var/log/auth.log"
#define AUTH_LOG_MAX (256 * 1024)

static void auth_log(const char *what, const char *name) {
    char line[128];
    account_t a;
    struct stat st;
    int fd, n;

    if (stat(AUTH_LOG, &st) == 0 && st.st_size > AUTH_LOG_MAX) {
        (void)rename(AUTH_LOG, AUTH_LOG ".1");
    }
    fd = open(AUTH_LOG, O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
        return;   /* no /var/log: nobody is kept out for that */
    }
    n = snprintf(line, sizeof(line), "%lld login: %s %s\n", (long long)time(0), what,
                 find_account(name, &a) ? a.name : "UNKNOWN");
    if (n > 0 && (size_t)n < sizeof(line)) {
        ssize_t w = write(fd, line, (size_t)n);
        (void)w;
    }
    close(fd);
}

/* The desktop is on its way until it has the screen; a session that is a shell after
 * all lets go of `from`, and the console is back. */
static void wait_for_desktop(int from) {
    char c;

    screen_loading(from);
    screen_close();
    while (read(from, &c, 1) < 0 && errno == EINTR) {
    }
    close(from);
}

int main(void) {
    char name[64], password[128], computer[65] = "giano", prompt[80];
    const char *wrong = 0;

    if (getuid() != 0) {
        ask_say("login: only root can start a session\n");
        return 1;
    }
    set_signals(SIG_IGN);
    (void)setsid();                 /* a service is not a group leader; if it is, it already leads */
    (void)ioctl(0, TIOCSCTTY, 1);
    g_have_sane = tcgetattr(0, &g_sane) == 0;
    draw();

    for (;;) {
        int r = first_boot_one();

        if (r == 0) {
            break;
        }
        if (r < 0) {
            return 1;
        }
    }

    for (;;) {
        account_t a;
        int ok, tell[2] = {-1, -1};
        pid_t child;

        /* Whatever the last session left the terminal in. */
        (void)ioctl(0, TIOCSCTTY, 1);
        if (g_have_sane) {
            (void)tcsetattr(0, TCSAFLUSH, &g_sane);
        }
        theme();
        (void)gethostname(computer, sizeof(computer) - 1u);
        snprintf(prompt, sizeof(prompt), "%s login: ", computer);
        if (!g_drawn) {
            draw();
        }
        if (g_drawn) {
            screen_form("Log in", "User name", "Password", wrong);
        } else {
            ask_say(prompt);
        }
        wrong = 0;
        /* End of file ends login, as on Linux: a closed terminal is the end
         * of it. Ctrl+D at the prompt is end of file too, and init starts
         * login again (respawn, M-153) - before that it was the end of the
         * console's logins. */
        if (!(g_drawn ? screen_ask(0, prompt, 0, name, sizeof(name)) : ask_line(name, sizeof(name)))) {
            return 0;
        }
        if (!name[0]) {
            continue;
        }
        ok = ask_secret(1, "Password: ", password, sizeof(password));
        if (!ok) {
            return 0;
        }
        if (ok == 2) {
            continue;
        }
        ok = check_password(name, password, &a);
        explicit_bzero(password, sizeof(password));
        auth_log(ok ? "accepted" : "failed", name);
        if (!ok) {
            wrong = "Wrong user name or password";
            refuse(wrong);
            pause_after_failure();
            ask_say("Login incorrect\n");
            continue;
        }
        g_failures = 0;
        if (g_drawn && pipe2(tell, O_CLOEXEC) != 0) {
            tell[0] = tell[1] = -1;
            screen_close();
            g_drawn = 0;
        }
        g_tell = tell[1];
        child = fork();
        if (child == 0) {
            if (g_tell >= 0) {
                (void)fcntl(g_tell, F_SETFD, 0);
            }
            become(&a);
        }
        if (g_tell >= 0) {
            close(g_tell);
            g_tell = -1;
        }
        if (g_drawn) {
            wait_for_desktop(tell[0]);
            g_drawn = 0;
        }
        if (child < 0) {
            ask_say("login: cannot start a session\n");
            continue;
        }
        while (waitpid(child, 0, 0) < 0 && errno == EINTR) {
        }
    }
}
