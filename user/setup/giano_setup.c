/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The guided installation (docs/filesystems/hierarchy/f4.md step 3): what an
 * install medium runs in place of login.
 *
 * It asks; giano-install does. Nothing is written to a disk before the last
 * question, which wants the disk's name typed, and the answers go to
 * giano-install as arguments and files.
 *
 * The questions are pages on the screen (window.h) where there is one, and lines of
 * text where there is not or where they are asked for. What may be answered, and what
 * is done with it, is the same code for both. */

#define _GNU_SOURCE         /* strcasestr */
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../login/ask.h"
#include "window.h"

#ifndef SETUP_DEV
#define SETUP_DEV "/dev"
#define SETUP_INSTALL "/usr/bin/giano-install"
#define SETUP_ANSWERS "/run/giano-setup"
#define SETUP_REINSTALL "/usr/bin/giano-reinstall"
#define SETUP_SESSION "/usr/lib/giano/install/session"
#define SETUP_KEYMAP "/proc/giano/keymap"
#define SETUP_ZONES "/usr/share/zoneinfo/zone.tab"
#endif

#define BLKGETSIZE64_ 0x80081272ul
#define MIN_DISK_MB 2048ull          /* an ESP, two systems and some room for /home */
#define MAX_DISKS 16
#define MIN_PASSWORD 8u

#define TITLE "\x1b[1;36m"
#define WARN  "\x1b[1;31m"
#define DIM   "\x1b[2m"
#define PLAIN "\x1b[0m"

typedef struct {
    char name[32];
    uint64_t bytes;
    char holds[64];
    int giano;          /* an installed one, whose system can be put back */
} disk_t;

static disk_t g_disk[MAX_DISKS];
static int g_disks;
static int g_window;        /* the questions are on the screen */

/* ---- the disks -------------------------------------------------------------- */

/* sda, vdb: whole disks. A partition is a disk's name and a number. */
static int is_disk_name(const char *n) {
    return (strncmp(n, "sd", 2) == 0 || strncmp(n, "vd", 2) == 0) && n[2] >= 'a' && n[2] <= 'z' && n[3] == 0;
}

static uint64_t disk_bytes(int fd) {
#ifdef SETUP_TEST
    struct stat st;

    return fstat(fd, &st) == 0 ? (uint64_t)st.st_size : 0u;
#else
    uint64_t n = 0;

    return ioctl(fd, BLKGETSIZE64_, &n) == 0 ? n : 0u;
#endif
}

static void what_it_holds(int fd, const char *name, char *out, size_t cap) {
    static unsigned char head[65536];
    char part[128];
    struct stat st;
    ssize_t n = pread(fd, head, sizeof(head), 0), i;
    int parts = 0, k;

    for (k = 1; k <= 128; k++) {
        snprintf(part, sizeof(part), SETUP_DEV "/%s%d", name, k);
        parts += stat(part, &st) == 0;
    }
    if (parts > 0) {
        snprintf(out, cap, "%d partition%s", parts, parts == 1 ? "" : "s");
        return;
    }
    if (n <= 0) {
        snprintf(out, cap, "cannot be read");
        return;
    }
    for (i = 0; i < n && head[i] == 0; i++) {
    }
    snprintf(out, cap, "%s", i == n ? "empty" : "data, no partitions");
}

static int by_name(const void *a, const void *b) {
    return strcmp(((const disk_t *)a)->name, ((const disk_t *)b)->name);
}

/* Whether a disk has an installed Giano OS: the label of the ext4 on its fourth
 * partition is the one giano-install gives the volume for /home. */
static int has_giano(const char *name) {
    static const char want[16] = "giano-data";
    char path[128], label[16];
    int fd, yes;

    snprintf(path, sizeof(path), SETUP_DEV "/%s4", name);
    fd = open(path, O_RDONLY);
    yes = fd >= 0 && pread(fd, label, sizeof(label), 1024 + 120) == (ssize_t)sizeof(label) &&
          memcmp(label, want, sizeof(want)) == 0;
    if (fd >= 0) {
        close(fd);
    }
    return yes;
}

/* Every disk that could be installed on. The one this system runs from refuses
 * a writer, so it is never offered. */
static void find_disks(void) {
    DIR *d = opendir(SETUP_DEV);
    struct dirent *e;

    g_disks = 0;
    while (d && (e = readdir(d)) != 0 && g_disks < MAX_DISKS) {
        char path[128];
        disk_t *k = &g_disk[g_disks];
        int fd;

        if (!is_disk_name(e->d_name)) {
            continue;
        }
        snprintf(k->name, sizeof(k->name), "%.31s", e->d_name);
        snprintf(path, sizeof(path), SETUP_DEV "/%s", k->name);
        fd = open(path, O_RDWR);
        if (fd < 0) {
            continue;
        }
        k->bytes = disk_bytes(fd);
        what_it_holds(fd, k->name, k->holds, sizeof(k->holds));
        k->giano = has_giano(k->name);
        if (k->giano) {
            snprintf(k->holds, sizeof(k->holds), "Giano OS");
        }
        close(fd);
        if (k->bytes >= MIN_DISK_MB << 20) {
            g_disks++;
        }
    }
    if (d) {
        closedir(d);
    }
    qsort(g_disk, (size_t)g_disks, sizeof(g_disk[0]), by_name);
}

/* ---- the questions ------------------------------------------------------------ */

static void title(int n, const char *what) {
    printf("\n" TITLE "%d. %s" PLAIN "\n", n, what);
    fflush(stdout);
}

static int ask(const char *prompt, char *out, size_t cap) {
    fflush(stdout);
    ask_say(prompt);
    return ask_line(out, cap);
}

static const struct { const char *name, *shown; } g_key[] = {{"it", "Italian"}, {"us", "English (US)"}};
#define KEYS ((int)(sizeof(g_key) / sizeof(g_key[0])))

/* The console's keyboard is this one from now on. */
static int use_keyboard(const char *keymap) {
    const int fd = open(SETUP_KEYMAP, O_WRONLY);
    const int ok = fd >= 0 && write(fd, keymap, strlen(keymap)) >= 0;

    if (fd >= 0) {
        close(fd);
    }
    return ok;
}

/* The keyboard, before anything is typed that matters: a password is typed on it.
 * 0 when nobody answers. */
static int ask_keyboard(char *keymap, size_t cap) {
    char line[64];
    int i, pick = -1;

    title(1, "The keyboard");
    for (i = 0; i < KEYS; i++) {
        printf("   %d  %s\n", i + 1, g_key[i].shown);
    }
    while (pick < 0) {
        if (!ask("Which one? Enter alone for 1. ", line, sizeof(line))) {
            return 0;
        }
        for (i = 0; i < KEYS; i++) {
            if ((line[0] == '1' + i && !line[1]) || (i == 0 && !line[0])) {
                pick = i;
            }
        }
    }
    snprintf(keymap, cap, "%s", g_key[pick].name);
    if (!use_keyboard(keymap)) {
        printf(WARN "The keyboard stays as it is for now: %s." PLAIN "\n", strerror(errno));
    }
    return 1;
}

static const disk_t *ask_disk(void) {
    char line[64];
    int i;

    for (;;) {
        find_disks();
        title(2, "The disk");
        if (g_disks == 0) {
            printf("No disk to install on: one of %llu GB or more is needed, besides the one\n"
                   "this installation started from.\n", (unsigned long long)(MIN_DISK_MB >> 10));
            if (!ask("Connect one and press Enter to look again. ", line, sizeof(line))) {
                return 0;
            }
            continue;
        }
        for (i = 0; i < g_disks; i++) {
            printf("   %d  %-5s %5llu.%llu GB  %s\n", i + 1, g_disk[i].name,
                   (unsigned long long)(g_disk[i].bytes >> 30),
                   (unsigned long long)((g_disk[i].bytes & 0x3FFFFFFFull) * 10u >> 30), g_disk[i].holds);
        }
        if (!ask("Install on which one? ", line, sizeof(line))) {
            return 0;
        }
        for (i = 0; i < g_disks; i++) {
            char number[12];

            snprintf(number, sizeof(number), "%d", i + 1);
            if (strcmp(line, number) == 0 || strcmp(line, g_disk[i].name) == 0) {
                return &g_disk[i];
            }
        }
        printf(WARN "There is no such disk in the list." PLAIN "\n");
    }
}

/* Lower case, as every tool that reads /etc/passwd expects, and nothing that
 * would end a field or a path. */
static const char *bad_name(const char *n) {
    size_t i;

    if (n[0] < 'a' || n[0] > 'z') {
        return "A name starts with a small letter.";
    }
    for (i = 0; n[i]; i++) {
        if (!((n[i] >= 'a' && n[i] <= 'z') || isdigit((unsigned char)n[i]) || n[i] == '-' || n[i] == '_')) {
            return "Small letters, digits, - and _ only.";
        }
    }
    return i > 31 ? "At most 31 characters."
           : strcmp(n, "root") == 0 ? "root is there already." : 0;
}

/* A name a network takes too: letters, digits and dashes (RFC 1123). */
static const char *bad_computer(const char *n) {
    size_t i;

    for (i = 0; n[i]; i++) {
        if (!((n[i] >= 'a' && n[i] <= 'z') || isdigit((unsigned char)n[i]) || n[i] == '-')) {
            return "Small letters, digits and - only.";
        }
    }
    return i > 32 ? "At most 32 characters." : n[0] == '-' || n[i - 1] == '-' ? "Not a - at either end." : 0;
}

/* The desktop the system on this medium has: its session's name, 0 for none. */
static int has_desktop(char *name, size_t cap) {
    FILE *f = fopen(SETUP_SESSION, "r");
    int ok = f && fgets(name, (int)cap, f);

    if (f) {
        fclose(f);
    }
    if (ok) {
        name[strcspn(name, " \t\r\n")] = 0;
    }
    return ok && name[0];
}

/* The zone a city is in, from zone.tab's third column: "Rome", "new york" or the
 * whole "America/New_York". Nothing else is taken: what it gives is a path. Names
 * that only contain what was typed go to `near`. -1 when this system has no zones. */
static int find_zone(const char *want, char *zone, size_t cap, char *near, size_t room) {
    char line[256], is[64];
    FILE *f = fopen(SETUP_ZONES, "r");
    int found = 0;
    size_t i, n = 0;

    near[0] = 0;
    if (!f) {
        return -1;
    }
    snprintf(is, sizeof(is), "%s", want);
    for (i = 0; is[i]; i++) {
        is[i] = is[i] == ' ' ? '_' : is[i];
    }
    while (!found && is[0] && fgets(line, sizeof(line), f)) {
        const char *at = line[0] == '#' ? 0 : strchr(line, '\t'), *city;
        char name[64];

        at = at ? strchr(at + 1, '\t') : 0;
        if (!at) {
            continue;
        }
        snprintf(name, sizeof(name), "%.*s", (int)strcspn(at + 1, "\t\r\n"), at + 1);
        city = strrchr(name, '/') ? strrchr(name, '/') + 1 : name;
        if (strcasecmp(name, is) == 0 || strcasecmp(city, is) == 0) {
            snprintf(zone, cap, "%s", name);
            found = 1;
        } else if (strlen(is) > 2 && strcasestr(name, is) && n + strlen(name) + 3 < room) {
            n += (size_t)snprintf(near + n, room - n, "%s%s", n ? ", " : "", name);
        }
    }
    fclose(f);
    return found;
}

/* The same for what somebody answered, who may have said UTC or nothing. */
static int answered_zone(const char *typed, const char *usual, char *zone, size_t cap, char *near, size_t room) {
    const char *want = typed[0] ? typed : usual;

    near[0] = 0;
    if (strcasecmp(want, "UTC") == 0) {
        snprintf(zone, cap, "Etc/UTC");
        return 1;
    }
    return find_zone(want, zone, cap, near, room) == 1;
}

/* `zone` is "" afterwards on a system without zones, which has UTC alone. */
static int ask_zone(int step, const char *usual, char *zone, size_t cap) {
    char line[64], prompt[96], near[512];

    zone[0] = 0;
    if (find_zone("", zone, cap, near, sizeof(near)) < 0) {
        return 1;
    }
    title(step, "The time zone");
    printf("A city whose time is yours: Rome, New York, Tokyo; or UTC.\n");
    snprintf(prompt, sizeof(prompt), "City (Enter alone for %s): ", usual);
    while (!zone[0]) {
        if (!ask(prompt, line, sizeof(line))) {
            return 0;
        }
        if (!answered_zone(line, usual, zone, cap, near, sizeof(near))) {
            if (near[0]) {
                printf("Not that one, but there is: %s\n", near);
            }
            zone[0] = 0;
            printf("No such city in the list. A large one nearby will do.\n");
        }
    }
    return 1;
}

static int ask_hash(const char *who, char *hash, size_t cap) {
    char one[128], two[128], prompt[80];
    int ok = 0;

    snprintf(prompt, sizeof(prompt), "Password for %s: ", who);
    while (ask_password(prompt, one, sizeof(one))) {
        if (strlen(one) < MIN_PASSWORD) {
            ask_say("At least 8 characters.\n");
            continue;
        }
        if (!ask_password("Again: ", two, sizeof(two))) {
            break;
        }
        if (strcmp(one, two) != 0) {
            ask_say("They differ.\n");
            continue;
        }
        ok = ask_new_hash(one, hash, cap);
        break;
    }
    explicit_bzero(one, sizeof(one));
    explicit_bzero(two, sizeof(two));
    return ok;
}

/* ---- the answers, as files giano-install copies to the new system ------------- */

static int put(const char *name, const char *text, mode_t mode) {
    char path[128];
    size_t n = strlen(text);
    int fd, ok;

    snprintf(path, sizeof(path), SETUP_ANSWERS "/%s", name);
    (void)unlink(path);
    fd = open(path, O_WRONLY | O_CREAT | O_EXCL, mode);
    if (fd < 0) {
        return 0;
    }
    ok = write(fd, text, n) == (ssize_t)n;
    return close(fd) == 0 && ok;
}

static int write_answers(const char *user, const char *root_hash, const char *user_hash, const char *computer,
                         const char *session, const char *keymap, const char *zone) {
    char text[640];

    if (mkdir(SETUP_ANSWERS, 0700) != 0 && errno != EEXIST) {
        return 0;
    }
    snprintf(text, sizeof(text), "%s\n", computer);
    if (!put("hostname", text, 0644)) {
        return 0;
    }
    snprintf(text, sizeof(text), "KEYMAP=%s\n", keymap);
    if (!put("vconsole.conf", text, 0644)) {
        return 0;
    }
    snprintf(text, sizeof(text), "%s\n", zone);
    if (zone[0] && !put("zone", text, 0644)) {
        return 0;
    }
    snprintf(text, sizeof(text), "%s\n", session);
    if (session[0] && !put("session", text, 0644)) {
        return 0;
    }
    snprintf(text, sizeof(text),
             "root:x:0:0:root:/root:/usr/bin/vsh\nmessagebus:x:81:81::/:/bin/false\n"
             "%s:x:1000:1000::/home/%s:/usr/bin/vsh\n", user, user);
    if (!put("passwd", text, 0644)) {
        return 0;
    }
    snprintf(text, sizeof(text),
             "root:x:0:\ninput:x:23:\nseat:x:24:%s\nvideo:x:27:%s\nmessagebus:x:81:\n%s:x:1000:\n", user, user, user);
    if (!put("group", text, 0644)) {
        return 0;
    }
    snprintf(text, sizeof(text), "root:%s:20000:0:99999:7:::\nmessagebus:!:20000:0:99999:7:::\n%s:%s:20000:0:99999:7:::\n",
             root_hash, user, user_hash);
    return put("shadow", text, 0600);
}

static void forget_answers(void) {
    (void)unlink(SETUP_ANSWERS "/hostname");
    (void)unlink(SETUP_ANSWERS "/session");
    (void)unlink(SETUP_ANSWERS "/vconsole.conf");
    (void)unlink(SETUP_ANSWERS "/zone");
    (void)unlink(SETUP_ANSWERS "/passwd");
    (void)unlink(SETUP_ANSWERS "/group");
    (void)unlink(SETUP_ANSWERS "/shadow");
    (void)rmdir(SETUP_ANSWERS);
}

/* ---- the installation ------------------------------------------------------------- */

/* What giano-install says, `INSTALL <word>[=<value>]`, as somebody reads it. */
static const struct {
    const char *says, *shown;
} g_new[] = {
    {"disk=", "Checking the installation medium"},
    {"medium=ok", "Partitioning the disk"},
    {"table=ok", "Copying the system"},
    {"system=ok", "Making the volume for /home"},
    {"data=ok", "Setting up the accounts"},
    {"accounts=ok", "Making the disk start"},
}, g_again[] = {
    {"medium=ok", "Reading the accounts"},
    {"accounts_from=", "Copying the system"},
    {"system=ok", "Putting the accounts back"},
    {"accounts=", "Making the disk start"},
};
#define COPYING(again) ((again) ? 1 : 2)
#define STEPS(again) ((again) ? (int)(sizeof(g_again) / sizeof(g_again[0])) : (int)(sizeof(g_new) / sizeof(g_new[0])))

/* Step `i` begins (`percent` -1), or `percent` of it is done. */
static void tell_step(int again, int i, int percent) {
    const char *shown[8];
    int k;

    if (g_window) {
        for (k = 0; k < STEPS(again); k++) {
            shown[k] = again ? g_again[k].shown : g_new[k].shown;
        }
        window_progress(again ? "Reinstalling" : "Installing", shown, STEPS(again), i, percent);
    } else if (percent < 0) {
        printf("   [%d/%d] %s%s", i + 1, STEPS(again), again ? g_again[i].shown : g_new[i].shown,
               i == COPYING(again) ? "" : "\n");
    } else {
        printf("\r   [%d/%d] %s  %3d%%%s", i + 1, STEPS(again), "Copying the system", percent, percent == 100 ? "\n" : "");
    }
    fflush(stdout);
}

/* What went wrong: a line, and what it means for the disk. */
static char g_wrong[200], g_means[300];

/* Installs on a disk, or puts the system back on one that has it (`again`). */
static int install(const char *disk, int again, int *no_accounts) {
    const char *tag = again ? "REINSTALL " : "INSTALL ";
    const size_t skip = strlen(tag);
    const int steps = STEPS(again);
    char path[128], line[256], why[128] = "it ended without saying why";
    int p[2], done = 0, touched = 0, status = 0, i;
    pid_t child;
    FILE *in;

    snprintf(path, sizeof(path), SETUP_DEV "/%s", disk);
    /* The reading end is made a stream before there is a child: one that could
     * not be read from would fill the pipe and never end (#332). */
    in = pipe(p) == 0 ? fdopen(p[0], "r") : 0;
    if (!in) {
        snprintf(g_wrong, sizeof(g_wrong), "The installation could not start: %s.", strerror(errno));
        snprintf(g_means, sizeof(g_means), "Nothing was written on %s.", disk);
        return 0;
    }
    fflush(stdout);
    child = fork();
    if (child == 0) {
        (void)dup2(p[1], 1);
        close(p[0]);
        close(p[1]);
        if (again) {
            execl(SETUP_REINSTALL, "giano-reinstall", path, (char *)0);
            _exit(127);
        }
        execl(SETUP_INSTALL, "giano-install", path, SETUP_ANSWERS, (char *)0);
        _exit(127);
    }
    close(p[1]);
    while (child > 0 && fgets(line, sizeof(line), in)) {
        const char *w = line + skip;
        unsigned at, of;

        line[strcspn(line, "\r\n")] = 0;
        if (strncmp(line, tag, skip) != 0) {
            continue;
        }
        if (sscanf(w, "progress %u %u", &at, &of) == 2 && of > 0u && at <= of) {
            tell_step(again, COPYING(again), (int)(at * 100u / of));
        } else if (strncmp(w, "failed=", 7) == 0) {
            snprintf(why, sizeof(why), "%.120s", w + 7);
        } else if (strncmp(w, "medium=ok", 9) == 0) {
            touched = 1;
        } else if (strncmp(w, "done ", 5) == 0) {
            done = 1;
        } else if (strcmp(w, "accounts=none") == 0) {
            *no_accounts = 1;
        }
        for (i = 0; i < steps; i++) {
            const char *says = again ? g_again[i].says : g_new[i].says;

            if (strncmp(w, says, strlen(says)) == 0) {
                tell_step(again, i, -1);
            }
        }
    }
    fclose(in);
    while (child > 0 && waitpid(child, &status, 0) < 0 && errno == EINTR) {
    }
    if (child > 0 && done && WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        return 1;
    }
    snprintf(g_wrong, sizeof(g_wrong), "The installation failed: %s.", why);
    snprintf(g_means, sizeof(g_means),
             !touched ? "Nothing was written on %s."
             : again  ? "%s cannot start a system as it is now; reinstalling again is safe, and\n"
                        "nothing was written to /home."
                      : "%s cannot start a system as it is now; installing on it again is safe.",
             disk);
    return 0;
}

static void restart(void) {
#ifndef SETUP_TEST
    (void)kill(1, SIGTERM);     /* init restarts the machine */
    pause();
#endif
}

/* The end of both: what was done, and the restart. */
static int finish(int ok, const char *said) {
    char line[64];

    if (!ok) {
        printf("\n" WARN "%s" PLAIN "\n%s\n", g_wrong, g_means);
        (void)ask("Press Enter to start over. ", line, sizeof(line));
        return 0;
    }
    printf("\n" TITLE "%s" PLAIN "\n", said);
    (void)ask("Take out the installation medium and press Enter to restart. ", line, sizeof(line));
    fflush(stdout);
    restart();
    return 0;
}

/* A disk that has a Giano OS: 1 to put its system back, 0 to install anew, -1
 * when nobody answers. */
static int ask_again(const disk_t *disk) {
    char line[64];

    printf("\n%s has a Giano OS.\n"
           "   1  Put its system back: accounts and /home stay, other settings do not\n"
           "   2  Erase it and install anew\n", disk->name);
    for (;;) {
        if (!ask("Which one? ", line, sizeof(line))) {
            return -1;
        }
        if (strcmp(line, "1") == 0 || strcmp(line, "2") == 0) {
            return line[0] == '1';
        }
    }
}

static int reinstall(const disk_t *disk) {
    char line[64];
    int ok, none = 0;

    title(3, "Summary");
    printf("   Disk    %s, %llu GB: %s\n   Kept    the accounts, their passwords and all of /home\n"
           "   Lost    what else was changed in /etc, /root and /var, and the other version\n"
           "           of the system beside this one\n\n",
           disk->name, (unsigned long long)(disk->bytes >> 30), disk->holds);
    snprintf(line, sizeof(line), "Type %s to go on, anything else to start over: ", disk->name);
    if (!ask(line, line, sizeof(line)) || strcmp(line, disk->name) != 0) {
        printf("Nothing was written.\n");
        return 0;
    }
    title(4, "Reinstalling");
    ok = install(disk->name, 1, &none);
    if (ok && none) {
        printf(WARN "No accounts could be read from the old system." PLAIN " root chooses a password at the\n"
               "first start; the files in /home are there.\n");
    }
    return finish(ok, "The system is back.");
}

/* ---- the same questions, on the screen -------------------------------------------- */

typedef struct {
    char keymap[16], user[40], computer[40], city[64], zone[64], desktop[64], root_hash[160], user_hash[160];
    disk_t disk;
    int key, kind, text_only, zones, has_desktop;
} answers_t;

enum { KEYBOARD, DISK, AGAIN, ROOT, USER, COMPUTER, ZONE, START, SUMMARY, PAGES };

/* Whether a page is asked, with what was answered so far. */
static int asked(const answers_t *a, int page) {
    const int keeps = a->disk.giano && a->kind == 0;        /* its accounts, and its settings */

    return page == AGAIN ? a->disk.giano
           : page < AGAIN || page == SUMMARY ? 1
           : keeps ? 0
           : page == ZONE ? a->zones
           : page == START ? a->has_desktop : 1;
}

static void size_of(const disk_t *k, char *out, size_t cap) {
    snprintf(out, cap, "%-4.31s %llu.%llu GB  %s", k->name, (unsigned long long)(k->bytes >> 30),
             (unsigned long long)((k->bytes & 0x3FFFFFFFull) * 10u >> 30), k->holds);
}

static int ask_page(const answers_t *a, int at, window_page_t *p, const char **wrong) {
    int i, r;

    p->steps = 0;
    for (i = 0; i < PAGES; i++) {
        p->steps += asked(a, i);
        p->step += i <= at && asked(a, i);
    }
    p->back = at > 0;
    p->next = p->next ? p->next : "Next";
    p->wrong = *wrong;
    r = window_page(p);
    *wrong = 0;
    return r;
}

/* A password twice, with the name it is for when that is asked too. What is wrong
 * with it is `*wrong`, and then the page is asked again. */
static int password_page(answers_t *a, int at, char *hash, size_t cap, const char **wrong) {
    char one[128] = "", two[128] = "";
    window_page_t p = {.title = at == ROOT ? "The administrator" : "Your user",
                       .text = at == ROOT ? "root can change everything on the system." : 0};
    int r;

    if (at == USER) {
        p.field[p.fields++] = (window_field_t){"Name", a->user, sizeof(a->user), 0};
    }
    p.field[p.fields++] = (window_field_t){at == ROOT ? "Password for root" : "Password", one, sizeof(one), 1};
    p.field[p.fields++] = (window_field_t){"The same again", two, sizeof(two), 1};
    r = ask_page(a, at, &p, wrong);
    if (r == WINDOW_NEXT) {
        *wrong = at == USER ? bad_name(a->user) : 0;
        *wrong = *wrong                       ? *wrong
                 : strlen(one) < MIN_PASSWORD ? "A password has at least 8 characters."
                 : strcmp(one, two) != 0      ? "The two passwords differ."
                 : !ask_new_hash(one, hash, cap) ? "The password could not be kept. Try again."
                                                 : 0;
    }
    explicit_bzero(one, sizeof(one));
    explicit_bzero(two, sizeof(two));
    return r;
}

static int disk_page(answers_t *a, const char **wrong) {
    static char shown[MAX_DISKS][160];
    window_page_t p = {.title = "The disk", .text = "The system is put on one disk of this computer.\n"
                                                    "Nothing is written before you confirm at the end."};
    int i, r;

    find_disks();
    for (i = 0; i < g_disks; i++) {
        size_of(&g_disk[i], shown[i], sizeof(shown[i]));
        p.choice[i] = shown[i];
        p.pick = strcmp(g_disk[i].name, a->disk.name) == 0 ? i : p.pick;
    }
    p.choices = g_disks;
    if (g_disks == 0) {
        p.text = "No disk to install on: one of 2 GB or more is needed, besides the one this\n"
                 "installation started from. Connect one.";
        p.next = "Look again";
    }
    r = ask_page(a, DISK, &p, wrong);
    if (r == WINDOW_NEXT && g_disks == 0) {
        *wrong = "There is still none.";
    } else if (r == WINDOW_NEXT) {
        a->disk = g_disk[p.pick];
    }
    return r;
}

static int summary_page(answers_t *a, const char **wrong) {
    const int keeps = a->disk.giano && a->kind == 0;
    char text[700], label[80], typed[40] = "", disk[160];
    window_page_t p = {.title = "Summary", .text = text, .next = keeps ? "Reinstall" : "Install"};
    int r;

    size_of(&a->disk, disk, sizeof(disk));
    if (keeps) {
        snprintf(text, sizeof(text), "Disk     %s\nKept     the accounts, their passwords and all of /home\n"
                 "Lost     what else was changed in /etc, /root and /var, and the other\n"
                 "         version of the system beside this one", disk);
    } else {
        snprintf(text, sizeof(text), "Disk     %s\nUser     %s\nName     %s\nTime     %s\nStart    %s\n"
                 "!Everything on %s will be erased.",
                 disk, a->user, a->computer, a->zones ? a->zone : "UTC",
                 a->has_desktop && !a->text_only ? "the desktop" : "text only", a->disk.name);
    }
    snprintf(label, sizeof(label), "Type %s to go on", a->disk.name);
    p.field[p.fields++] = (window_field_t){label, typed, sizeof(typed), 0};
    r = ask_page(a, SUMMARY, &p, wrong);
    if (r == WINDOW_NEXT && strcmp(typed, a->disk.name) != 0) {
        *wrong = "That is not the disk's name. Nothing was written.";
    }
    return r;
}

/* One page: WINDOW_NEXT with `*wrong` set means that it is asked again. */
static int one_page(answers_t *a, int at, const char **wrong) {
    static char near[600];
    window_page_t p = {0};
    int i, r;

    switch (at) {
        case KEYBOARD:
            p.title = "The keyboard";
            p.text = "A few questions, and Giano OS is put on a disk of this computer.\n"
                     "!Giano OS is experimental and comes with no warranty: its authors are not\n"
                     "!liable for lost data or any other damage. Keep a backup.";
            for (i = 0; i < KEYS; i++) {
                p.choice[p.choices++] = g_key[i].shown;
            }
            p.pick = a->key;
            p.text_key = 1;
            r = ask_page(a, at, &p, wrong);
            a->key = p.pick;
            if (r == WINDOW_NEXT) {
                snprintf(a->keymap, sizeof(a->keymap), "%s", g_key[p.pick].name);
                (void)use_keyboard(a->keymap);
            }
            return r;
        case DISK:
            return disk_page(a, wrong);
        case AGAIN:
            p.title = "There is a Giano OS";
            p.text = "Put back, it keeps its accounts and /home; its other settings are lost.";
            p.choice[p.choices++] = "Put its system back";
            p.choice[p.choices++] = "Erase it and install anew";
            p.pick = a->kind;
            r = ask_page(a, at, &p, wrong);
            a->kind = p.pick;
            return r;
        case ROOT:
            return password_page(a, at, a->root_hash, sizeof(a->root_hash), wrong);
        case USER:
            return password_page(a, at, a->user_hash, sizeof(a->user_hash), wrong);
        case COMPUTER:
            p.title = "This computer";
            p.text = "The name it goes by, on a network too.";
            p.field[p.fields++] = (window_field_t){"Name", a->computer, sizeof(a->computer), 0};
            r = ask_page(a, at, &p, wrong);
            if (r == WINDOW_NEXT) {
                *wrong = a->computer[0] ? bad_computer(a->computer) : "It needs one.";
            }
            return r;
        case ZONE:
            p.title = "The time zone";
            p.text = "A city whose time is yours: Rome, New York, Tokyo; or UTC.";
            p.field[p.fields++] = (window_field_t){"City", a->city, sizeof(a->city), 0};
            r = ask_page(a, at, &p, wrong);
            if (r == WINDOW_NEXT) {
                char names[512];

                if (!answered_zone(a->city, "UTC", a->zone, sizeof(a->zone), names, sizeof(names))) {
                    snprintf(near, sizeof(near), names[0] ? "Did you mean: %s?" : "%sNo such city in the list. A large one nearby will do.",
                             names);
                    *wrong = near;
                }
            }
            return r;
        case START:
            p.title = "After logging in";
            p.text = "Both are installed, and this can be changed later.";
            p.choice[p.choices++] = "Desktop: windows and a mouse";
            p.choice[p.choices++] = "Text only: the command line";
            p.pick = a->text_only;
            r = ask_page(a, at, &p, wrong);
            a->text_only = p.pick;
            return r;
        default:
            return summary_page(a, wrong);
    }
}

static int window_end(int ok, const char *said, const char *text) {
    window_page_t p = {.title = ok ? said : "It did not work", .text = text, .next = ok ? "Restart" : "Start over"};

    return window_page(&p);
}

/* 1 when the questions are to be asked as text, 0 when this is over. */
static int on_the_screen(void) {
    answers_t a = {.computer = "giano"};
    const char *wrong = 0;
    char near[8], text[600];
    int at = KEYBOARD, r, ok, none = 0, keeps;

    a.zones = find_zone("", a.zone, sizeof(a.zone), near, sizeof(near)) >= 0;
    a.has_desktop = has_desktop(a.desktop, sizeof(a.desktop));
    while (at < PAGES) {
        r = one_page(&a, at, &wrong);
        if (r == WINDOW_TEXT || r == WINDOW_END) {
            return r == WINDOW_TEXT;
        }
        if (r == WINDOW_NEXT && wrong) {
            continue;
        }
        wrong = 0;
        if (at == KEYBOARD && !a.city[0]) {
            strcpy(a.city, strcmp(a.keymap, "it") == 0 ? "Rome" : "UTC");
        }
        do {
            at += r == WINDOW_NEXT ? 1 : -1;
        } while (at > KEYBOARD && at < PAGES && !asked(&a, at));
    }
    keeps = a.disk.giano && a.kind == 0;
    ok = keeps || write_answers(a.user, a.root_hash, a.user_hash, a.computer,
                                !a.has_desktop ? "" : a.text_only ? "text" : a.desktop, a.keymap, a.zones ? a.zone : "");
    if (!ok) {
        snprintf(g_wrong, sizeof(g_wrong), "The answers could not be kept: %s.", strerror(errno));
        snprintf(g_means, sizeof(g_means), "Nothing was written on %s.", a.disk.name);
    } else {
        ok = install(a.disk.name, keeps, &none);
    }
    forget_answers();
    if (ok) {
        snprintf(text, sizeof(text), "Take out the installation medium, then restart.%s",
                 none && keeps ? "\n!No accounts could be read from the old system: root chooses a password at the\n"
                                 "!first start. The files in /home are there." : "");
    } else {
        snprintf(text, sizeof(text), "!%s\n%s", g_wrong, g_means);
        ask_say(g_wrong);       /* on the terminal too, for who reads a log */
        ask_say("\n");
    }
    r = window_end(ok, keeps ? "The system is back." : "Giano OS is installed.", text);
    if (ok && r == WINDOW_NEXT) {
        window_close();
        restart();
    }
    return 0;
}

int main(void) {
    char user[40], computer[40], root_hash[160], user_hash[160], line[64], session[64] = "", keymap[16], zone[64];
    const disk_t *disk;
    const char *wrong;
    int ok, none = 0, step = 6, desktop = 0;

    (void)signal(SIGINT, SIG_IGN);
    /* The kernel's log leaves the screen to the first program that reads the
     * terminal: read, though nobody has typed yet, and then clear it. */
    ok = fcntl(0, F_GETFL);
    if (ok >= 0 && fcntl(0, F_SETFL, ok | O_NONBLOCK) == 0) {
        (void)!read(0, line, 1);
        (void)fcntl(0, F_SETFL, ok);
    }
    g_window = window_open();
    if (g_window) {
        ok = on_the_screen();
        window_close();
        g_window = 0;
        if (!ok) {
            return 0;
        }
    }
    printf("\033[H\033[2J\n" TITLE "Giano OS - installation" PLAIN "\n"
           "A few questions, then the system is put on a disk of this computer.\n"
           DIM "Nothing is written before you confirm at the end." PLAIN "\n\n"
           WARN "Giano OS is experimental and comes with no warranty." PLAIN " You use it at your own\n"
           "risk: its authors are not liable for lost data or any other damage. Keep a\n"
           "backup of anything you care about.\n");
    if (!ask_keyboard(keymap, sizeof(keymap))) {
        return 0;
    }
    disk = ask_disk();
    if (!disk) {
        return 0;
    }
    if (disk->giano) {
        ok = ask_again(disk);
        if (ok != 0) {
            return ok > 0 ? reinstall(disk) : 0;
        }
    }
    title(3, "The administrator");
    printf("root can change everything on the system.\n");
    if (!ask_hash("root", root_hash, sizeof(root_hash))) {
        return 0;
    }
    title(4, "Your user");
    do {
        if (!ask("Name: ", user, sizeof(user))) {
            return 0;
        }
        wrong = bad_name(user);
        if (wrong) {
            printf("%s\n", wrong);
        }
    } while (wrong);
    if (!ask_hash(user, user_hash, sizeof(user_hash))) {
        return 0;
    }
    title(5, "This computer");
    printf("The name it goes by, on a network too. Enter alone for giano.\n");
    do {
        if (!ask("Computer: ", computer, sizeof(computer))) {
            return 0;
        }
        if (!computer[0]) {
            strcpy(computer, "giano");
        }
        wrong = bad_computer(computer);
        if (wrong) {
            printf("%s\n", wrong);
        }
    } while (wrong);
    if (!ask_zone(step, strcmp(keymap, "it") == 0 ? "Rome" : "UTC", zone, sizeof(zone))) {
        return 0;
    }
    step += zone[0] != 0;
    /* For every user: /etc/giano/session. */
    if (has_desktop(session, sizeof(session))) {
        title(step++, "After logging in");
        printf("   1  Desktop: windows, panels and a mouse\n"
               "   2  Text only: the command line\n"
               DIM "Both are installed: /etc/giano/session says which, and can be changed later." PLAIN "\n");
        do {
            if (!ask("Which one? ", line, sizeof(line))) {
                return 0;
            }
        } while (strcmp(line, "1") != 0 && strcmp(line, "2") != 0);
        desktop = line[0] == '1';
        if (!desktop) {
            strcpy(session, "text");
        }
    } else {
        session[0] = 0;
    }
    title(step++, "Summary");
    printf("   Disk    %s, %llu GB: %s\n   User    %s\n   Name    %s\n   Time    %s\n   Start   %s\n   System  Giano OS, with room beside it for its next version\n\n"
           WARN "Everything on %s will be erased." PLAIN "\n",
           disk->name, (unsigned long long)(disk->bytes >> 30), disk->holds, user, computer,
           zone[0] ? zone : "UTC", desktop ? "the desktop" : "text only", disk->name);
    snprintf(line, sizeof(line), "Type %s to install, anything else to start over: ", disk->name);
    if (!ask(line, line, sizeof(line)) || strcmp(line, disk->name) != 0) {
        printf("Nothing was written.\n");
        return 0;
    }
    title(step, "Installing");
    ok = write_answers(user, root_hash, user_hash, computer, session, keymap, zone);
    if (!ok) {
        snprintf(g_wrong, sizeof(g_wrong), "The answers could not be kept: %s.", strerror(errno));
        snprintf(g_means, sizeof(g_means), "Nothing was written on %s.", disk->name);
    } else {
        ok = install(disk->name, 0, &none);
    }
    forget_answers();
    return finish(ok, "Giano OS is installed.");
}
