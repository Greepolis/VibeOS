/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Giano OS shell: a real user-space program that reads commands from the console
 * and runs them, using only syscalls (read/write/fork/execve/wait4/exit).
 *
 * Builtins: help, echo <text>, exit [code]
 * Anything else is treated as a program path on the filesystem and run as a
 * child process (fork + execve + wait), e.g. "/usr/lib/giano/test/TASK.ELF".
 */

#define SYS_read   0
#define SYS_write  1
#define SYS_fork   57
#define SYS_execve 59
#define SYS_exit   60
#define SYS_wait4  61
#define SYS_open   2
#define SYS_close  3
#define SYS_getdents64 217
#define SYS_unlink 87
#define SYS_mkdir  83
#define SYS_netctl 1000
#define SYS_setpgid 109
#define SYS_ioctl 16
#define TIOCSPGRP 0x5410
#define SYS_rt_sigaction 13
#define SYS_getpgrp 111
#define SIGTTOU 22

static long sys3(long nr, long a1, long a2, long a3) {
    long ret;
    /* r10, r8 and r9 zero, not what the compiler left there: a fourth
     * argument is read whether or not it was meant (see init.c's sys3). */
    register long r10 __asm__("r10") = 0;
    register long r8 __asm__("r8") = 0;
    register long r9 __asm__("r9") = 0;
    __asm__ __volatile__("syscall"
                         : "=a"(ret)
                         : "a"(nr), "D"(a1), "S"(a2), "d"(a3),
                           "r"(r10), "r"(r8), "r"(r9)
                         : "rcx", "r11", "memory");
    return ret;
}

static unsigned long slen(const char *s) {
    unsigned long n = 0;
    while (s[n]) {
        n++;
    }
    return n;
}

static void put(const char *s) {
    sys3(SYS_write, 1, (long)(unsigned long)s, (long)slen(s));
}

static int seq(const char *a, const char *b) {
    while (*a && *b && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

/* Split off the first word of `line`; returns a pointer to the remainder. */
static char *split_word(char *line) {
    char *p = line;
    while (*p && *p != ' ') {
        p++;
    }
    if (*p == ' ') {
        *p++ = 0;
        while (*p == ' ') {
            p++;
        }
    }
    return p;
}

/* Print an unsigned decimal number. */
static void put_u(unsigned long v) {
    char b[24];
    int i = 0;
    if (v == 0) {
        put("0");
        return;
    }
    while (v > 0 && i < 23) {
        b[i++] = (char)('0' + (v % 10));
        v /= 10;
    }
    while (i > 0) {
        char one[2];
        one[0] = b[--i];
        one[1] = 0;
        put(one);
    }
}

static void put_ip(unsigned long ip) {
    int shift;
    for (shift = 24; shift >= 0; shift -= 8) {
        put_u((ip >> shift) & 0xFF);
        if (shift > 0) {
            put(".");
        }
    }
}

static unsigned long parse_ip(const char *s) {
    unsigned long v = 0, part = 0;
    int parts = 0, digits = 0;
    for (;;) {
        char c = *s++;
        if (c >= '0' && c <= '9') {
            part = part * 10 + (unsigned long)(c - '0');
            digits++;
        } else if (c == '.' || c == 0) {
            if (!digits || part > 255) {
                return 0;
            }
            v = (v << 8) | part;
            part = 0;
            digits = 0;
            parts++;
            if (c == 0) {
                break;
            }
        } else {
            return 0;
        }
    }
    return (parts == 4) ? v : 0;
}

/* Split a command line into an argument vector, in place.
 *
 * A shell that cannot pass arguments can only run programs that need none,
 * which excludes almost every real one - BusyBox decides which applet to be
 * from its arguments. Quoting is not supported: whitespace separates, and
 * that is stated rather than half-implemented. */
#define SH_MAX_ARGS 12

static int split_args(char *line, char **argv) {
    int n = 0;
    char *p = line;

    while (*p && n < SH_MAX_ARGS) {
        while (*p == ' ' || *p == '\t') {
            *p++ = 0;
        }
        if (!*p) {
            break;
        }
        /* Quoted arguments are not a refinement here, they are the difference
         * between being able to invoke another shell and not: `sh -c "a; b"`
         * is one argument containing spaces, and splitting it gives the shell
         * a command it never wrote. Only grouping is supported - no escapes,
         * no expansion - and that limit is stated rather than half-built. */
        if (*p == '"' || *p == '\'') {
            char quote = *p;
            *p++ = 0;
            argv[n++] = p;
            while (*p && *p != quote) {
                p++;
            }
            if (*p == quote) {
                *p++ = 0;
            }
            continue;
        }
        argv[n++] = p;
        while (*p && *p != ' ' && *p != '\t') {
            p++;
        }
    }
    argv[n] = 0;
    return n;
}

/* The name a program is run under, as opposed to where its file lives.
 *
 * argv[0] is chosen by whoever calls exec, not by the filesystem - that is why
 * a single BusyBox binary can be twenty commands, and why "exec -a" exists.
 * Here the distinction is forced: this volume is FAT, which stores names in
 * upper case with an 8.3 extension, so the file is BUSYBOX.ELF while the
 * program it contains looks itself up as "busybox". Every system that mounts a
 * FAT volume presents its names folded to lower case for the same reason.
 *
 * So the path is used to open the file, and this is used to name it. */
static char g_argv0[24];

static const char *program_name(const char *path) {
    const char *base = path;
    const char *p = path;
    int i = 0;

    while (*p) {
        if (*p == '/' || *p == '\\') {
            base = p + 1;
        }
        p++;
    }
    /* The bound is tested before the subscript, not after it. Reading
      * base[i] first and only then asking whether i is in range means the read
      * that goes out of bounds has already happened. */
    while (i < (int)sizeof(g_argv0) - 1 && base[i] && base[i] != '.') {
        char c = base[i];
        g_argv0[i] = (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
        i++;
    }
    g_argv0[i] = 0;
    return g_argv0;
}

/* The environment handed to programs.
 *
 * PATH is the whole point: a shell finds a command by searching it, and
 * without one BusyBox's shell reports "not found" for commands that are
 * sitting on the volume. HOME and TERM are there because programs read them
 * and an absent value is a different case from an empty one. */
static char *g_envp[] = {
    (char *)"PATH=/usr/bin",
    (char *)"HOME=/",
    (char *)"TERM=dumb",
    0
};

/* SIGTTOU's disposition. A shell takes the terminal back from a job that has
 * ended while it is itself in the background, which the terminal answers with
 * SIGTTOU unless the signal is ignored (docs/shell/s1.md step 2): refused, the
 * foreground stayed the dead job's and the next read of the script was EIO -
 * "sh: end of input", on the boots where the child's setpgid won the race. The
 * job gets the default back: an ignored signal survives exec. */
static void sigttou(unsigned long handler) {
    unsigned long act[4];
    register long r10 __asm__("r10") = 8;   /* the size of the signal set */
    register long r8 __asm__("r8") = 0;
    register long r9 __asm__("r9") = 0;
    long ret;

    act[0] = handler;
    act[1] = act[2] = act[3] = 0;
    __asm__ __volatile__("syscall"
                         : "=a"(ret)
                         : "a"(SYS_rt_sigaction), "D"(SIGTTOU), "S"(act), "d"(0),
                           "r"(r10), "r"(r8), "r"(r9)
                         : "rcx", "r11", "memory");
    (void)ret;
}

static void run_program(char *line) {
    /* Not static: these point into the caller's line buffer, and a static
     * array keeps them reachable after that buffer is gone. The array is a
     * dozen words - there is nothing to save by sharing it. */
    char *argv[SH_MAX_ARGS + 1];
    long child;
    const char *path;

    if (split_args(line, argv) == 0) {
        return;
    }
    path = argv[0];
    argv[0] = (char *)(unsigned long)program_name(path);
    child = sys3(SYS_fork, 0, 0, 0);
    if (child == 0) {
        /* Give each foreground job its own group before exec. */
        sys3(SYS_setpgid, 0, 0, 0);
        sigttou(0);
        sys3(SYS_execve, (long)(unsigned long)path,
             (long)(unsigned long)argv, (long)(unsigned long)g_envp);
        put("sh: cannot exec\n");
        sys3(SYS_exit, 127, 0, 0);
    } else if (child > 0) {
        /* In the parent too, as every job-control shell: whichever of the
         * two runs first, the group exists before the terminal is given it. */
        sys3(SYS_setpgid, child, child, 0);
        sys3(SYS_ioctl, 1, TIOCSPGRP, (long)(unsigned long)&child);
        sys3(SYS_wait4, child, 0, 0);
        {
            long self = sys3(SYS_getpgrp, 0, 0, 0);
            sys3(SYS_ioctl, 1, TIOCSPGRP, (long)(unsigned long)&self);
        }
    } else {
        put("sh: fork failed\n");
    }
}

/* Shell entry point.
 *
 * Reads a line at a time from the console and dispatches it: builtins are
 * handled here, anything else is treated as a program path and run as a child
 * process. Every operation goes through syscalls - there is no libc - so this
 * also serves as a working example of the system call surface.
 */
int vibeos_main(int argc, char **argv, char **envp) {
    (void)argc; (void)argv; (void)envp;
    char line[128];
    /* split_word() cuts the line at the first space so the built-in commands
     * can see their argument text. A program invoked from the same line needs
     * the whole thing, so it is kept before the cut rather than reconstructed
     * afterwards - reversing a destructive parse is how a shell ends up losing
     * exactly the arguments it was asked to pass. */
    char cmdline[128];

    sigttou(1);   /* SIG_IGN */
    put("Giano OS shell. Commands: help, echo <text>, exit, <program path>\n");

    for (;;) {
        long n;
        char *args;
        int i;

        /* Prompt, then block until the console hands us a line. The kernel
         * echoes keystrokes and handles editing, so this just reads. */
        put("$ ");
        n = sys3(SYS_read, 0, (long)(unsigned long)line, (long)sizeof(line) - 1);
        if (n <= 0) {
            put("\nsh: end of input\n");
            sys3(SYS_exit, 0, 0, 0);
        }
        /* Trim the trailing newline; the console echoes keystrokes itself. */
        for (i = 0; i < (int)n; i++) {
            if (line[i] == '\n' || line[i] == '\r') {
                break;
            }
        }
        line[i] = 0;

        if (line[0] == 0) {
            continue;
        }
        for (i = 0; i < (int)sizeof(cmdline) - 1 && line[i]; i++) {
            cmdline[i] = line[i];
        }
        cmdline[i] = 0;

        /* First word selects the command, the rest is its argument text. */
        args = split_word(line);

        if (seq(line, "help")) {
            put("help              show this text\n"
                "echo <text>       print text\n"
                "ls [dir]          list a directory\n"
                "cat <file>        print a file\n"
                "write <f> <text>  create a file with text\n"
                "mkdir <dir>       create a directory\n"
                "rm <file>         delete a file\n"
                "net               show the network interface\n"
                "ping <a.b.c.d>    ICMP echo a host\n"
                "resolve <name>    look a name up in DNS\n"
                "exit              leave the shell\n"
                "<path>            run a program, e.g. /usr/lib/giano/test/TASK.ELF\n");
        } else if (seq(line, "echo")) {
            put(args);
            put("\n");
        } else if (seq(line, "ls")) {
            long fd = sys3(SYS_open, (long)(unsigned long)(args[0] ? args : "/"), 0, 0);
            if (fd < 0) {
                put("ls: cannot open\n");
            } else {
                char dbuf[512];
                long dn;
                /* Until it says there is no more: one buffer is about twenty
                 * names (#334). */
                while ((dn = sys3(SYS_getdents64, fd, (long)(unsigned long)dbuf, sizeof(dbuf))) > 0) {
                    long o = 0;
                    while (o + 19 < dn) {
                        unsigned short reclen = (unsigned char)dbuf[o + 16] |
                                                ((unsigned char)dbuf[o + 17] << 8);
                        if (reclen == 0) {
                            break;
                        }
                        /* Not the two dots, which every directory lists since
                         * docs/abi/ L1 step 6: this is ls, not ls -a. */
                        if (!(dbuf[o + 19] == '.' && (dbuf[o + 20] == 0 ||
                              (dbuf[o + 20] == '.' && dbuf[o + 21] == 0)))) {
                            put(&dbuf[o + 19]);
                            put(dbuf[o + 18] == 4 ? "/\n" : "\n");
                        }
                        o += reclen;
                    }
                }
                if (dn < 0) {
                    put("ls: cannot read\n");
                }
                sys3(SYS_close, fd, 0, 0);
            }
        } else if (seq(line, "cat")) {
            long fd = sys3(SYS_open, (long)(unsigned long)args, 0, 0);
            if (fd < 0) {
                put("cat: no such file\n");
            } else {
                char fbuf[256];
                long cn;
                while ((cn = sys3(SYS_read, fd, (long)(unsigned long)fbuf, sizeof(fbuf))) > 0) {
                    sys3(SYS_write, 1, (long)(unsigned long)fbuf, cn);
                }
                sys3(SYS_close, fd, 0, 0);
            }
        } else if (seq(line, "write")) {
            char *text = split_word(args);
            /* Open to write, and say so. This used to pass O_CREAT alone,
             * which is O_RDONLY: it worked while a file was replaced on
             * release from whatever had been written, and from docs/abi/ L1
             * step 4 - when a write went into the file at once and a
             * read-only descriptor refused it - it made an empty file and
             * printed "written", because the writes' results were not looked
             * at. Every cat of that file printed nothing for three steps. */
            long fd = sys3(SYS_open, (long)(unsigned long)args,
                           01101 /* O_WRONLY|O_CREAT|O_TRUNC */, 0644);
            if (fd < 0) {
                put("write: cannot create\n");
            } else {
                long want = (long)slen(text);
                long a = sys3(SYS_write, fd, (long)(unsigned long)text, want);
                long b = sys3(SYS_write, fd, (long)(unsigned long)"\n", 1);
                if (sys3(SYS_close, fd, 0, 0) == 0 && a == want && b == 1) {
                    put("written\n");
                } else {
                    put("write: failed\n");
                }
            }
        } else if (seq(line, "rm")) {
            put(sys3(SYS_unlink, (long)(unsigned long)args, 0, 0) == 0 ? "removed\n"
                                                                      : "rm: failed\n");
        } else if (seq(line, "mkdir")) {
            put(sys3(SYS_mkdir, (long)(unsigned long)args, 0755, 0) == 0 ? "created\n"
                                                                     : "mkdir: failed\n");
        } else if (seq(line, "net")) {
            unsigned int cfg[5];
            unsigned long stats[4];
            if (sys3(SYS_netctl, 0, (long)(unsigned long)cfg, 0) != 0) {
                put("net: interface down\n");
            } else {
                put("ip      ");  put_ip(cfg[0]); put("\n");
                put("netmask ");  put_ip(cfg[1]); put("\n");
                put("gateway ");  put_ip(cfg[2]); put("\n");
                put("dns     ");  put_ip(cfg[3]); put("\n");
                put("dhcp    ");  put(cfg[4] ? "bound\n" : "static\n");
                if (sys3(SYS_netctl, 3, (long)(unsigned long)stats, 0) == 0) {
                    put("frames  tx="); put_u(stats[0]);
                    put(" rx=");        put_u(stats[1]);
                    put(" dropped=");   put_u(stats[2]);
                    put(" retrans=");   put_u(stats[3]);
                    put("\n");
                }
            }
        } else if (seq(line, "ping")) {
            unsigned long ip = parse_ip(args);
            long rtt;
            if (ip == 0) {
                put("ping: usage: ping <a.b.c.d>\n");
            } else if ((rtt = sys3(SYS_netctl, 1, (long)ip, 0)) < 0) {
                put("ping: no reply\n");
            } else {
                put("reply from "); put_ip(ip);
                put(" time="); put_u((unsigned long)rtt); put("ms\n");
            }
        } else if (seq(line, "resolve")) {
            long ip = sys3(SYS_netctl, 2, (long)(unsigned long)args, 0);
            if (ip <= 0) {
                put("resolve: not found\n");
            } else {
                put(args); put(" is "); put_ip((unsigned long)ip); put("\n");
            }
        } else if (seq(line, "sh")) {
            /* Hand the console over to BusyBox's shell, in place, so it
             * inherits this session rather than running underneath it. argv[0]
             * is "sh" because that is the name the program looks itself up by;
             * the path is where the file happens to live. Nothing after this
             * line runs if it succeeds.
             *
             * Since docs/abi/ L1 step 7 the console is a terminal, so the shell
             * that starts here is interactive: it prints a prompt, puts the
             * terminal in raw mode and edits its own command line, asking
             * poll() before every key. */
            static char *ash_argv[] = {(char *)"sh", 0};
            put("handing the console to BusyBox sh\n");
            sys3(SYS_execve, (long)(unsigned long)"/usr/bin/busybox",
                 (long)(unsigned long)ash_argv, (long)(unsigned long)g_envp);
            put("sh: cannot exec BusyBox\n");
        } else if (seq(line, "exit")) {
            put("sh: bye\n");
            sys3(SYS_exit, 0, 0, 0);
        } else {
            run_program(cmdline);
        }
    }
}
