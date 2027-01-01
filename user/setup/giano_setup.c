/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The guided installation (docs/filesystems/hierarchy/f4.md step 3): what an
 * install medium runs in place of login.
 *
 * It asks; giano-install does. Nothing is written to a disk before the last
 * question, which wants the disk's name typed, and the answers go to
 * giano-install as arguments and files, so that a graphical one can ask them
 * instead and run the same installation. */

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

/* The keyboard, before anything is typed that matters: a password is typed on it.
 * It is this one from the answer on. 0 when nobody answers. */
static int ask_keyboard(char *keymap, size_t cap) {
    static const struct { const char *name, *shown; } key[] = {{"it", "Italian"}, {"us", "English (US)"}};
    const int keys = (int)(sizeof(key) / sizeof(key[0]));
    char line[64];
    int i, pick = -1, fd;

    title(1, "The keyboard");
    for (i = 0; i < keys; i++) {
        printf("   %d  %s\n", i + 1, key[i].shown);
    }
    while (pick < 0) {
        if (!ask("Which one? Enter alone for 1. ", line, sizeof(line))) {
            return 0;
        }
        for (i = 0; i < keys; i++) {
            if ((line[0] == '1' + i && !line[1]) || (i == 0 && !line[0])) {
                pick = i;
            }
        }
    }
    snprintf(keymap, cap, "%s", key[pick].name);
    fd = open(SETUP_KEYMAP, O_WRONLY);
    if (fd < 0 || write(fd, keymap, strlen(keymap)) < 0) {
        printf(WARN "The keyboard stays as it is for now: %s." PLAIN "\n", strerror(errno));
    }
    if (fd >= 0) {
        close(fd);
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
 * that only contain what was typed are shown. -1 when this system has no zones. */
static int find_zone(const char *want, char *zone, size_t cap) {
    char line[256], is[64], near[512] = "";
    FILE *f = fopen(SETUP_ZONES, "r");
    int found = 0;
    size_t i, n = 0;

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
        } else if (strlen(is) > 2 && strcasestr(name, is) && n + strlen(name) + 3 < sizeof(near)) {
            n += (size_t)snprintf(near + n, sizeof(near) - n, "%s%s", n ? ", " : "", name);
        }
    }
    fclose(f);
    if (!found && n > 0) {
        printf("Not that one, but there is: %s\n", near);
    }
    return found;
}

/* `zone` is "" afterwards on a system without zones, which has UTC alone. */
static int ask_zone(int step, const char *usual, char *zone, size_t cap) {
    char line[64], prompt[96];

    zone[0] = 0;
    if (find_zone("", zone, cap) < 0) {
        return 1;
    }
    title(step, "The time zone");
    printf("A city whose time is yours: Rome, New York, Tokyo; or UTC.\n");
    snprintf(prompt, sizeof(prompt), "City (Enter alone for %s): ", usual);
    while (!zone[0]) {
        if (!ask(prompt, line, sizeof(line))) {
            return 0;
        }
        if (strcasecmp(line[0] ? line : usual, "UTC") == 0) {
            snprintf(zone, cap, "Etc/UTC");
        } else if (find_zone(line[0] ? line : usual, zone, cap) != 1) {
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

/* Installs on a disk, or puts the system back on one that has it (`again`). */
static int install(const char *disk, int again, int *no_accounts) {
    const char *tag = again ? "REINSTALL " : "INSTALL ";
    const size_t skip = strlen(tag);
    const int steps = again ? (int)(sizeof(g_again) / sizeof(g_again[0])) : (int)(sizeof(g_new) / sizeof(g_new[0]));
    char path[128], line[256], why[128] = "it ended without saying why";
    int p[2], done = 0, touched = 0, status = 0, i;
    pid_t child;
    FILE *in;

    snprintf(path, sizeof(path), SETUP_DEV "/%s", disk);
    /* The reading end is made a stream before there is a child: one that could
     * not be read from would fill the pipe and never end (#332). */
    in = pipe(p) == 0 ? fdopen(p[0], "r") : 0;
    if (!in) {
        printf(WARN "The installation could not start: %s." PLAIN " Nothing was written on %s.\n",
               strerror(errno), disk);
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
            printf("\r   [%d/%d] %s  %3u%%", COPYING(again) + 1, steps, "Copying the system", at * 100u / of);
            if (at == of) {
                printf("\n");
            }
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
                printf("   [%d/%d] %s%s", i + 1, steps, again ? g_again[i].shown : g_new[i].shown,
                       i == COPYING(again) ? "" : "\n");
            }
        }
        fflush(stdout);
    }
    fclose(in);
    while (child > 0 && waitpid(child, &status, 0) < 0 && errno == EINTR) {
    }
    if (child > 0 && done && WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        return 1;
    }
    printf("\n" WARN "The installation failed: %s." PLAIN "\n", why);
    if (touched && again) {
        printf("%s cannot start a system as it is now; reinstalling again is safe, and\n"
               "nothing was written to /home.\n", disk);
    } else if (touched) {
        printf("%s cannot start a system as it is now; installing on it again is safe.\n", disk);
    } else {
        printf("Nothing was written on %s.\n", disk);
    }
    return 0;
}

/* The end of both: what was done, and the restart. */
static int finish(int ok, const char *said) {
    char line[64];

    if (!ok) {
        (void)ask("Press Enter to start over. ", line, sizeof(line));
        return 0;
    }
    printf("\n" TITLE "%s" PLAIN "\n", said);
    (void)ask("Take out the installation medium and press Enter to restart. ", line, sizeof(line));
    fflush(stdout);
#ifndef SETUP_TEST
    (void)kill(1, SIGTERM);     /* init restarts the machine */
    pause();
#endif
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
        printf(WARN "The answers could not be kept: %s." PLAIN "\n", strerror(errno));
    } else {
        ok = install(disk->name, 0, &none);
    }
    forget_answers();
    return finish(ok, "Giano OS is installed.");
}
