/* SPDX-License-Identifier: GPL-3.0-or-later */
/* /proc. See include/vibeos/procfs.h. */

#include "vibeos/procfs.h"
#include "vibeos/abi_linux.h"

/* ---- writing a file's text ----------------------------------------------------- */

/* A window onto the text: what falls before `skip` or past `cap` is counted and
 * dropped. A file is generated straight into the reader's buffer at whatever
 * offset it asked for, and never whole on a kernel stack - which is 8 KiB here,
 * and a process's maps can be longer than that. */
typedef struct {
    char *buf;
    uint32_t cap;
    uint64_t skip;
    uint64_t len;     /* counted past the end too: the length is what was wanted */
} pf_out_t;

static void pf_char(pf_out_t *o, char c) {
    if (o->len >= o->skip && o->len - o->skip < o->cap) {
        o->buf[o->len - o->skip] = c;
    }
    o->len++;
}

static void pf_str(pf_out_t *o, const char *s) {
    while (s && *s) {
        pf_char(o, *s++);
    }
}

/* `v` in decimal, at least `width` columns, padded on the left with `pad`. */
static void pf_num(pf_out_t *o, uint64_t v, uint32_t width, char pad) {
    char d[20];
    uint32_t n = 0, i;

    do {
        d[n++] = (char)('0' + v % 10u);
        v /= 10u;
    } while (v != 0u);
    for (i = n; i < width; i++) {
        pf_char(o, pad);
    }
    while (n > 0u) {
        pf_char(o, d[--n]);
    }
}

static void pf_u(pf_out_t *o, uint64_t v) {
    pf_num(o, v, 0, ' ');
}

static void pf_i(pf_out_t *o, int64_t v) {
    if (v < 0) {
        pf_char(o, '-');
        pf_u(o, (uint64_t)(-(v + 1)) + 1u);
    } else {
        pf_u(o, (uint64_t)v);
    }
}

/* Lower-case hexadecimal, zero-padded to `width` digits. */
static void pf_x(pf_out_t *o, uint64_t v, uint32_t width) {
    char d[16];
    uint32_t n = 0, i;

    do {
        d[n++] = "0123456789abcdef"[v & 15u];
        v >>= 4;
    } while (v != 0u);
    for (i = n; i < width; i++) {
        pf_char(o, '0');
    }
    while (n > 0u) {
        pf_char(o, d[--n]);
    }
}

/* "Name:" padded to sixteen columns, the number right-aligned in eight, " kB":
 * Linux's own meminfo line, which programs read with scanf and with awk both. */
static void pf_kb(pf_out_t *o, const char *name, uint64_t kb) {
    uint32_t col = 0;

    for (; *name; name++, col++) {
        pf_char(o, *name);
    }
    pf_char(o, ':');
    for (col++; col < 16u; col++) {
        pf_char(o, ' ');
    }
    pf_num(o, kb, 8, ' ');
    pf_str(o, " kB\n");
}

/* status's "Name:\t" lines. */
static void pf_tag(pf_out_t *o, const char *name) {
    pf_str(o, name);
    pf_str(o, ":\t");
}

static void pf_tag_u(pf_out_t *o, const char *name, uint64_t v) {
    pf_tag(o, name);
    pf_u(o, v);
    pf_char(o, '\n');
}

/* ---- the files that are about the machine ------------------------------------------ */

static void pf_meminfo(const vibeos_procfs_t *pf, pf_out_t *o) {
    vibeos_procfs_mem_t m = {0, 0, 0, 0, 0, 0};

    if (pf->mem) {
        pf->mem(&m);
    }
    pf_kb(o, "MemTotal", m.total_kb);
    pf_kb(o, "MemFree", m.free_kb);
    pf_kb(o, "MemAvailable", m.available_kb);
    pf_kb(o, "Buffers", 0);
    pf_kb(o, "Cached", m.cached_kb);
    pf_kb(o, "SwapTotal", m.swap_total_kb);
    pf_kb(o, "SwapFree", m.swap_free_kb);
}

static void pf_entropy_avail(const vibeos_procfs_t *pf, pf_out_t *o) {
    pf_u(o, pf->entropy_avail ? pf->entropy_avail() : 0u);
    pf_char(o, '\n');
}

static void pf_inotify_queued(const vibeos_procfs_t *pf, pf_out_t *o) {
    pf_u(o, pf->inotify_queued);
    pf_char(o, '\n');
}

static void pf_inotify_instances(const vibeos_procfs_t *pf, pf_out_t *o) {
    pf_u(o, pf->inotify_instances);
    pf_char(o, '\n');
}

static void pf_inotify_watches(const vibeos_procfs_t *pf, pf_out_t *o) {
    pf_u(o, pf->inotify_watches);
    pf_char(o, '\n');
}

static void pf_pid_max(const vibeos_procfs_t *pf, pf_out_t *o) {
    pf_u(o, pf->pid_max);
    pf_char(o, '\n');
}

static void pf_node_name(const vibeos_procfs_t *pf, pf_out_t *o, int domain) {
    char name[65];

    if (pf->node_name) {
        pf->node_name(name, domain);
        pf_str(o, name);
        pf_char(o, '\n');
    }
}

static void pf_hostname(const vibeos_procfs_t *pf, pf_out_t *o) {
    pf_node_name(pf, o, 0);
}

static void pf_domainname(const vibeos_procfs_t *pf, pf_out_t *o) {
    pf_node_name(pf, o, 1);
}

/* Linux's taint mask: what made the kernel's word less trustworthy - a module
 * from outside the tree, a warning, a forced unload. None of those exists here,
 * so it is 0. LTP reads it before and after a test that might provoke a warning
 * (tst_taint.c), and refuses to run without it (timerfd_settime02, L4). */
static void pf_tainted(const vibeos_procfs_t *pf, pf_out_t *o) {
    (void)pf;
    pf_str(o, "0\n");
}

/* Linux's layout, one record per processor and a blank line after each. The
 * clock is measured, not configured; bogomips is twice it, as Linux's has been
 * on every x86 since it stopped measuring a delay loop. */
static void pf_cpuinfo(const vibeos_procfs_t *pf, pf_out_t *o) {
    const vibeos_procfs_cpu_t *c = &pf->cpu;
    uint32_t khz = pf->cpu_khz ? pf->cpu_khz() : 0u;
    uint32_t n = pf->cpus ? pf->cpus() : 1u, i;

    for (i = 0; i < n; i++) {
        pf_str(o, "processor\t: ");
        pf_u(o, i);
        pf_str(o, "\nvendor_id\t: ");
        pf_str(o, c->vendor);
        pf_str(o, "\ncpu family\t: ");
        pf_u(o, c->family);
        pf_str(o, "\nmodel\t\t: ");
        pf_u(o, c->model);
        pf_str(o, "\nmodel name\t: ");
        pf_str(o, c->model_name);
        pf_str(o, "\nstepping\t: ");
        pf_u(o, c->stepping);
        pf_str(o, "\ncpu MHz\t\t: ");
        pf_u(o, khz / 1000u);
        pf_char(o, '.');
        pf_num(o, khz % 1000u, 3, '0');
        pf_str(o, "\nphysical id\t: 0\nsiblings\t: ");
        pf_u(o, n);
        pf_str(o, "\ncore id\t\t: ");
        pf_u(o, i);
        pf_str(o, "\ncpu cores\t: ");
        pf_u(o, n);
        pf_str(o, "\napicid\t\t: ");
        pf_u(o, i);
        pf_str(o, "\ninitial apicid\t: ");
        pf_u(o, i);
        pf_str(o, "\nfpu\t\t: yes\nfpu_exception\t: yes\ncpuid level\t: ");
        pf_u(o, c->cpuid_level);
        pf_str(o, "\nwp\t\t: yes\nflags\t\t: ");
        pf_str(o, c->flags);
        pf_str(o, "\nbogomips\t: ");
        pf_u(o, (2u * (uint64_t)khz) / 1000u);
        pf_char(o, '.');
        pf_num(o, ((2u * (uint64_t)khz) % 1000u) / 10u, 2, '0');
        pf_str(o, "\nclflush size\t: 64\ncache_alignment\t: 64\naddress sizes\t: ");
        pf_u(o, c->phys_bits);
        pf_str(o, " bits physical, ");
        pf_u(o, c->virt_bits);
        pf_str(o, " bits virtual\npower management:\n\n");
    }
}

static void pf_version(const vibeos_procfs_t *pf, pf_out_t *o) {
    pf_str(o, pf->version ? pf->version : "Giano OS");
    pf_char(o, '\n');
}

/* What the loader told the kernel. There is no command line to give it, so this
 * is what a program would look for in one, spelled as on Android and ChromeOS. */
static void pf_cmdline(const vibeos_procfs_t *pf, pf_out_t *o) {
    pf_str(o, pf->boot_line ? pf->boot_line : "");
    pf_char(o, '\n');
}

/* Seconds since boot to the hundredth, then the time every core spent idle -
 * which nothing here counts, so it says none. */
/* The cores whose time is known. */
static uint32_t pf_cpus(const vibeos_procfs_t *pf) {
    return !pf->cpu_time ? 0u : pf->cpus ? pf->cpus() : 1u;
}

static void pf_uptime(const vibeos_procfs_t *pf, pf_out_t *o) {
    uint64_t ms = pf->uptime_ms ? pf->uptime_ms() : 0u;
    uint64_t user, system, one, idle = 0;
    uint32_t i;

    pf_u(o, ms / 1000u);
    pf_char(o, '.');
    pf_num(o, (ms % 1000u) / 10u, 2, '0');
    /* The cores' idle time together, as Linux adds it. */
    for (i = 0; i < pf_cpus(pf); i++) {
        pf->cpu_time(i, &user, &system, &one);
        idle += one;
    }
    pf_char(o, ' ');
    pf_u(o, idle / 100u);
    pf_char(o, '.');
    pf_num(o, idle % 100u, 2, '0');
    pf_char(o, '\n');
}

/* Linux's ten columns: user, nice, system, idle, iowait, irq, softirq, steal,
 * guest, guest_nice. The time of niced programs is in user's, and an
 * interrupt's in that of whoever it interrupted: neither is told apart. */
static void pf_stat_cpu(pf_out_t *o, uint64_t user, uint64_t system, uint64_t idle) {
    pf_char(o, ' ');
    pf_u(o, user);
    pf_str(o, " 0 ");
    pf_u(o, system);
    pf_char(o, ' ');
    pf_u(o, idle);
    pf_str(o, " 0 0 0 0 0 0\n");
}

/* The machine's totals. No intr and softirq lines: interrupts are not counted,
 * and a line of zeros would say there were none. */
static void pf_stat(const vibeos_procfs_t *pf, pf_out_t *o) {
    vibeos_procfs_stat_t st = {0, 0, 0, 0, {0, 0, 0}};
    uint64_t t[3], all[3] = {0, 0, 0};
    uint32_t i, k, cpus = pf_cpus(pf);

    for (i = 0; i < cpus; i++) {
        pf->cpu_time(i, &t[0], &t[1], &t[2]);
        for (k = 0; k < 3u; k++) {
            all[k] += t[k];
        }
    }
    pf_str(o, "cpu ");
    pf_stat_cpu(o, all[0], all[1], all[2]);
    for (i = 0; i < cpus; i++) {
        pf->cpu_time(i, &t[0], &t[1], &t[2]);
        pf_str(o, "cpu");
        pf_u(o, i);
        pf_stat_cpu(o, t[0], t[1], t[2]);
    }
    if (pf->stat) {
        pf->stat(&st);
    }
    pf_str(o, "ctxt ");
    pf_u(o, st.switches);
    pf_str(o, "\nbtime ");
    pf_u(o, st.boot_time);
    pf_str(o, "\nprocesses ");
    pf_u(o, st.created);
    pf_str(o, "\nprocs_running ");
    pf_u(o, st.running);
    pf_str(o, "\nprocs_blocked 0\n");   /* nobody is ever shown in state D */
}

/* Linux's net/pnp: what the network's own configuration said of names, in the
 * format /etc/resolv.conf has. Empty while nobody has named a server. */
static void pf_pnp(const vibeos_procfs_t *pf, pf_out_t *o) {
    uint32_t ip = pf->nameserver ? pf->nameserver() : 0u, i;

    if (ip == 0u) {
        return;
    }
    pf_str(o, "#PROTO: DHCP\nnameserver ");
    for (i = 0; i < 4u; i++) {
        pf_u(o, (ip >> (24u - 8u * i)) & 255u);
        pf_char(o, i < 3u ? '.' : '\n');
    }
}

/* The load averages with two decimals, then processes running, processes in all, the newest pid. */
static void pf_loadavg(const vibeos_procfs_t *pf, pf_out_t *o) {
    uint32_t pid = 0, all = 0, running = 0, last = 0, i;
    vibeos_procfs_stat_t st = {0, 0, 0, 0, {0, 0, 0}};
    vibeos_procfs_proc_t p;

    while (pf->next_pid && (pid = pf->next_pid(pid)) != 0u) {
        if (pf->proc && pf->proc(pid, &p) == 0) {
            all++;
            running += p.state == 'R' ? 1u : 0u;
            last = pid;
        }
    }
    if (pf->stat) {
        pf->stat(&st);
    }
    for (i = 0; i < 3u; i++) {
        const uint32_t v = st.load[i] + 2048u / 200u;   /* rounded, as Linux does */

        pf_u(o, v / 2048u);
        pf_char(o, '.');
        pf_u(o, v % 2048u * 10u / 2048u);
        pf_u(o, v % 2048u * 100u / 2048u % 10u);
        pf_char(o, ' ');
    }
    pf_u(o, running);
    pf_char(o, '/');
    pf_u(o, all);
    pf_char(o, ' ');
    pf_u(o, last);
    pf_char(o, '\n');
}

/* Every mount, as Linux's mounts file lists them: the source, where, the type,
 * the options, two zeros. A filesystem here has no device name to give, so the
 * source is its type, as it is for Linux's own virtual ones. */
/* A mount point's name as Linux writes it in a line whose fields are apart by
 * spaces: a space, a tab, a newline and a backslash in octal. A directory's
 * name could otherwise add a mount of its own to the list. */
static void pf_mount_name(pf_out_t *o, const char *s) {
    for (; *s; s++) {
        const uint32_t c = (uint8_t)*s;

        if (c == ' ' || c == '\t' || c == '\n' || c == '\\') {
            pf_char(o, '\\');
            pf_char(o, '0' + (char)(c >> 6));
            pf_char(o, '0' + (char)((c >> 3) & 7u));
            pf_char(o, '0' + (char)(c & 7u));
        } else {
            pf_char(o, *s);
        }
    }
}

static void pf_mounts(pf_out_t *o) {
    uint32_t i, n = vibeos_fs_mount_count();

    for (i = 0; i < n; i++) {
        vibeos_fsmount_t *m = vibeos_fs_mount_at(i);
        const char *path = vibeos_fs_mount_path(i);
        const char *type = m ? vibeos_fs_type(m) : 0;

        if (!m || !path || !type) {
            continue;
        }
        if (type[0] == 'f' && type[1] == 'a' && type[2] == 't' && type[3] == 0) {
            type = "vfat";   /* Linux's name for FAT with long names */
        }
        pf_str(o, type);
        pf_char(o, ' ');
        pf_mount_name(o, path);
        pf_char(o, ' ');
        pf_str(o, type);
        /* A volume stopped for faults it met (hierarchy F3 step 3) is read-only
         * whatever the mount was made as, and says why, as Linux's does. */
        pf_str(o, vibeos_fs_writable(m) && (vibeos_fs_errors(m) & 0x80000000u) == 0u ? " rw" : " ro");
        /* The options the mount was made with (hierarchy F2 step 4), in the
         * order Linux prints them. */
        if (vibeos_fs_flags(m) & VIBEOS_MNT_NOSUID) {
            pf_str(o, ",nosuid");
        }
        if (vibeos_fs_flags(m) & VIBEOS_MNT_NODEV) {
            pf_str(o, ",nodev");
        }
        if (vibeos_fs_flags(m) & VIBEOS_MNT_NOEXEC) {
            pf_str(o, ",noexec");
        }
        if (vibeos_fs_errors(m) != 0u) {
            pf_str(o, ",errors=remount-ro");
        }
        pf_str(o, " 0 0\n");
    }
}

/* This kernel's own, and so in a directory of its own: `name value` a line, a
 * time as how many, how long together and the longest. */
static void pf_counter(pf_out_t *o, const char *name, const char *what, uint64_t v) {
    pf_str(o, name);
    pf_str(o, what);
    pf_char(o, ' ');
    pf_u(o, v);
    pf_char(o, '\n');
}

static void pf_counters(const vibeos_procfs_t *pf, pf_out_t *o) {
    vibeos_lat_line_t l;
    uint32_t i;

    for (i = 0; pf->counter && pf->counter(i, &l) == 0; i++) {
        if (l.timed) {
            pf_counter(o, l.name, "_n", l.time.n);
            pf_counter(o, l.name, "_ns", l.time.ns);
            pf_counter(o, l.name, "_max_ns", l.time.max_ns);
        } else {
            pf_counter(o, l.name, "", l.value);
        }
    }
}

typedef struct {
    const char *path;                         /* under /proc, no leading slash */
    void (*text)(const vibeos_procfs_t *pf, pf_out_t *o);
} pf_file_t;

static const pf_file_t g_files[] = {
    {"cpuinfo", pf_cpuinfo},
    {"loadavg", pf_loadavg},
    {"meminfo", pf_meminfo},
    {"net/pnp", pf_pnp},
    {"stat", pf_stat},
    {"uptime", pf_uptime},
    {"version", pf_version},
    {"cmdline", pf_cmdline},
    {"sys/kernel/pid_max", pf_pid_max},
    {"sys/kernel/hostname", pf_hostname},
    {"sys/kernel/domainname", pf_domainname},
    {"sys/kernel/random/entropy_avail", pf_entropy_avail},
    {"sys/kernel/tainted", pf_tainted},
    {"sys/fs/inotify/max_queued_events", pf_inotify_queued},
    {"sys/fs/inotify/max_user_instances", pf_inotify_instances},
    {"sys/fs/inotify/max_user_watches", pf_inotify_watches},
    {"giano/counters", pf_counters},
};
#define PF_FILES ((uint32_t)(sizeof(g_files) / sizeof(g_files[0])))

/* The owner's files come after the fixed ones (docs/abi/ L7: sysvipc/ and the
 * IPC tunables under sys/kernel/), in one numbering, so that every walk over
 * the tree - a lookup, a listing, a read - finds them as it finds the others. */
static uint32_t pf_files(const vibeos_procfs_t *pf) {
    return PF_FILES + (pf->extra ? pf->extras : 0u);
}

static const char *pf_path(const vibeos_procfs_t *pf, uint32_t i) {
    return i < PF_FILES ? g_files[i].path : pf->extra[i - PF_FILES].path;
}

static void pf_put(void *o, const char *s, uint32_t n) {
    while (n-- > 0u) {
        pf_char((pf_out_t *)o, *s++);
    }
}

static void pf_text(const vibeos_procfs_t *pf, uint32_t i, pf_out_t *o) {
    if (i < PF_FILES) {
        g_files[i].text(pf, o);
    } else {
        pf->extra[i - PF_FILES].text(pf_put, o);
    }
}

/* A file a write reaches: an owner's file that says what writing it does. */
static const vibeos_procfs_extra_t *pf_tunable(const vibeos_procfs_t *pf, uint32_t i) {
    return (i >= PF_FILES && i < pf_files(pf) && pf->extra[i - PF_FILES].write)
               ? &pf->extra[i - PF_FILES] : 0;
}

/* ---- the files that are about a process --------------------------------------------- */

static void pf_p_stat(const vibeos_procfs_t *pf, const vibeos_procfs_proc_t *p, pf_out_t *o) {
    uint32_t i;

    (void)pf;
    pf_u(o, p->pid);
    pf_str(o, " (");
    pf_str(o, p->comm);
    pf_str(o, ") ");
    pf_char(o, p->state);
    pf_char(o, ' ');
    pf_u(o, p->ppid);
    pf_char(o, ' ');
    pf_u(o, p->pgid);
    pf_char(o, ' ');
    pf_u(o, p->sid);
    pf_char(o, ' ');
    pf_u(o, p->tty);
    pf_char(o, ' ');
    pf_i(o, p->tty ? (int64_t)p->tty_pgid : -1);
    pf_str(o, " 0 ");                  /* flags */
    pf_u(o, p->ev[0]);
    pf_char(o, ' ');
    pf_u(o, p->ev_children[0]);
    pf_char(o, ' ');
    pf_u(o, p->ev[1]);
    pf_char(o, ' ');
    pf_u(o, p->ev_children[1]);
    pf_char(o, ' ');
    pf_u(o, p->utime);
    pf_char(o, ' ');
    pf_u(o, p->stime);
    pf_char(o, ' ');
    pf_u(o, p->cutime);
    pf_char(o, ' ');
    pf_u(o, p->cstime);
    pf_char(o, ' ');
    pf_i(o, 20 + (int64_t)p->nice);    /* priority, as Linux prints a normal task's */
    pf_char(o, ' ');
    pf_i(o, p->nice);
    pf_char(o, ' ');
    pf_u(o, p->threads);
    pf_str(o, " 0 ");                   /* itrealvalue, always 0 since 2.6.17 */
    pf_u(o, p->start);
    pf_char(o, ' ');
    pf_u(o, p->vsize);
    pf_char(o, ' ');
    pf_u(o, p->rss);
    pf_char(o, ' ');
    pf_u(o, p->rss_limit);
    pf_str(o, " 0 0 0 0 0 ");          /* code, stack and the saved registers */
    pf_u(o, p->sig_pending);
    pf_char(o, ' ');
    pf_u(o, p->sig_blocked);
    pf_char(o, ' ');
    pf_u(o, p->sig_ignored);
    pf_char(o, ' ');
    pf_u(o, p->sig_caught);
    pf_str(o, " 0 0 0 17");            /* wchan, nswap, cnswap; exit_signal SIGCHLD */
    for (i = 39; i <= 52u; i++) {
        pf_str(o, " 0");               /* processor to exit_code */
    }
    pf_char(o, '\n');
}

/* Linux's form: the number, the six arguments, and the stack and instruction
 * pointers - zero here - or "running" when it is in no call. */
static void pf_p_syscall(const vibeos_procfs_t *pf, const vibeos_procfs_proc_t *p, pf_out_t *o) {
    uint32_t i;

    (void)pf;
    if (p->syscall_nr < 0) {
        pf_str(o, "running\n");
        return;
    }
    pf_u(o, (uint64_t)p->syscall_nr);
    for (i = 0; i < 6u; i++) {
        pf_str(o, " 0x");
        pf_x(o, p->syscall_args[i], 1);
    }
    pf_str(o, " 0x0 0x0\n");
}

static void pf_p_statm(const vibeos_procfs_t *pf, const vibeos_procfs_proc_t *p, pf_out_t *o) {
    (void)pf;
    pf_u(o, p->vsize / 4096u);
    pf_char(o, ' ');
    pf_u(o, p->rss);
    pf_str(o, " 0 0 0 0 0\n");
}

static const char *pf_state_name(char s) {
    switch (s) {
        case 'R': return "R (running)";
        case 'T': return "T (stopped)";
        case 'Z': return "Z (zombie)";
        default: return "S (sleeping)";
    }
}

static void pf_p_status(const vibeos_procfs_t *pf, const vibeos_procfs_proc_t *p, pf_out_t *o) {
    uint32_t i;
    int root = p->uid[1] == 0u;

    (void)pf;
    pf_tag(o, "Name");
    pf_str(o, p->comm);
    pf_char(o, '\n');
    pf_tag(o, "Umask");
    pf_num(o, (p->umask >> 9) & 7u, 1, '0');
    pf_num(o, (p->umask >> 6) & 7u, 1, '0');
    pf_num(o, (p->umask >> 3) & 7u, 1, '0');
    pf_num(o, p->umask & 7u, 1, '0');
    pf_char(o, '\n');
    pf_tag(o, "State");
    pf_str(o, pf_state_name(p->state));
    pf_char(o, '\n');
    pf_tag_u(o, "Tgid", p->tgid ? p->tgid : p->pid);
    pf_tag_u(o, "Ngid", 0);
    pf_tag_u(o, "Pid", p->pid);
    pf_tag_u(o, "PPid", p->ppid);
    pf_tag_u(o, "TracerPid", 0);
    pf_tag(o, "Uid");
    for (i = 0; i < 4u; i++) {
        pf_u(o, p->uid[i]);
        pf_char(o, i < 3u ? '\t' : '\n');
    }
    pf_tag(o, "Gid");
    for (i = 0; i < 4u; i++) {
        pf_u(o, p->gid[i]);
        pf_char(o, i < 3u ? '\t' : '\n');
    }
    pf_tag_u(o, "FDSize", 64);
    pf_tag(o, "Groups");
    pf_char(o, '\n');
    pf_tag(o, "VmSize");
    pf_num(o, p->vsize / 1024u, 8, ' ');
    pf_str(o, " kB\n");
    pf_tag(o, "VmRSS");
    pf_num(o, p->rss * 4u, 8, ' ');
    pf_str(o, " kB\n");
    pf_tag_u(o, "Threads", p->threads);
    pf_tag(o, "SigPnd");
    pf_x(o, p->sig_pending, 16);
    pf_str(o, "\nShdPnd:\t0000000000000000\nSigBlk:\t");
    pf_x(o, p->sig_blocked, 16);
    pf_str(o, "\nSigIgn:\t");
    pf_x(o, p->sig_ignored, 16);
    pf_str(o, "\nSigCgt:\t");
    pf_x(o, p->sig_caught, 16);
    /* Capabilities do not exist here: the superuser may do everything and
     * nobody else anything extra, which is what these masks say. */
    pf_str(o, "\nCapInh:\t0000000000000000\nCapPrm:\t");
    pf_str(o, root ? "000001ffffffffff" : "0000000000000000");
    pf_str(o, "\nCapEff:\t");
    pf_str(o, root ? "000001ffffffffff" : "0000000000000000");
    pf_str(o, "\nCapBnd:\t000001ffffffffff\nCapAmb:\t0000000000000000\nNoNewPrivs:\t0\nSeccomp:\t0\n");
    pf_tag_u(o, "voluntary_ctxt_switches", p->ev[2]);
    pf_tag_u(o, "nonvoluntary_ctxt_switches", p->ev[3]);
}

static void pf_p_cmdline(const vibeos_procfs_t *pf, const vibeos_procfs_proc_t *p, pf_out_t *o) {
    char args[256];
    long n = pf->cmdline ? pf->cmdline(p->pid, args, (uint32_t)sizeof(args)) : 0;
    long i;

    for (i = 0; i < n && i < (long)sizeof(args); i++) {
        pf_char(o, args[i]);
    }
}

/* What its threads did with futexes lately, a line each: tick, thread, the
 * event, the word's address, the value (vibeos_procfs_futex_t). Made for the
 * thread nobody woke (M-162): whether a wake came to its word, and woke whom. */
static void pf_p_futexlog(const vibeos_procfs_t *pf, const vibeos_procfs_proc_t *p, pf_out_t *o) {
    vibeos_procfs_futex_t ev[48];
    uint32_t n = pf->futexes ? pf->futexes(p->tgid ? p->tgid : p->pid, ev, 48u) : 0u, i;

    for (i = 0; i < n; i++) {
        pf_u(o, ev[i].tick);
        pf_char(o, ' ');
        pf_u(o, ev[i].tid);
        pf_char(o, ' ');
        pf_char(o, ev[i].op);
        pf_str(o, " 0x");
        pf_x(o, ev[i].addr, 1);
        pf_str(o, " 0x");
        pf_x(o, ev[i].val, 1);
        pf_str(o, " f=0x");
        pf_x(o, ev[i].frame, 1);
        pf_char(o, 10);
    }
}

static void pf_p_comm(const vibeos_procfs_t *pf, const vibeos_procfs_proc_t *p, pf_out_t *o) {
    (void)pf;
    pf_str(o, p->comm);
    pf_char(o, '\n');
}

/* One map line: range, permissions, offset, device, inode, and the name from
 * column 73 when there is one. */
static void pf_map_line(const vibeos_procfs_map_t *m, pf_out_t *o) {
    uint64_t at = o->len;

    pf_x(o, m->start, 8);
    pf_char(o, '-');
    pf_x(o, m->end, 8);
    pf_char(o, ' ');
    pf_char(o, (m->prot & VIBEOS_PROCFS_MAP_R) ? 'r' : '-');
    pf_char(o, (m->prot & VIBEOS_PROCFS_MAP_W) ? 'w' : '-');
    pf_char(o, (m->prot & VIBEOS_PROCFS_MAP_X) ? 'x' : '-');
    pf_char(o, (m->prot & VIBEOS_PROCFS_MAP_SHARED) ? 's' : 'p');
    pf_char(o, ' ');
    pf_x(o, m->offset, 8);
    pf_str(o, " 00:00 0 ");
    if (m->name[0]) {
        while (o->len - at < 73u) {
            pf_char(o, ' ');
        }
        pf_str(o, m->name);
    }
    pf_char(o, '\n');
}

/* Linux's maps. A region here does not remember which file it came from by
 * name, so only the heap and the stack are named. Sixteen regions a call,
 * each batch from where the last ended. */
static void pf_p_maps(const vibeos_procfs_t *pf, const vibeos_procfs_proc_t *p, pf_out_t *o) {
    vibeos_procfs_map_t batch[16];
    uint64_t after = 0;
    int n = 16, k;

    while (pf->maps && n == 16 && (n = pf->maps(p->pid, after, batch, 16u)) > 0) {
        for (k = 0; k < n; k++) {
            batch[k].name[sizeof(batch[k].name) - 1u] = 0;
            pf_map_line(&batch[k], o);
        }
        after = batch[n - 1].end;
    }
}

static void pf_p_mounts(const vibeos_procfs_t *pf, const vibeos_procfs_proc_t *p, pf_out_t *o) {
    (void)pf;
    (void)p;
    pf_mounts(o);
}

#define PF_E_FILE  0u
#define PF_E_LINK  1u
#define PF_E_DIR   2u   /* fd/: a link per descriptor; fdinfo/, whose `link` is 1: a file */
#define PF_E_TASKS 3u   /* task/: a directory per thread */

typedef struct {
    const char *name;
    uint32_t type;
    uint32_t mode;
    uint32_t link;            /* VIBEOS_PROCFS_LINK_*, for a link */
    void (*text)(const vibeos_procfs_t *pf, const vibeos_procfs_proc_t *p, pf_out_t *o);
    uint32_t inspect;         /* 1: only for who may look inside (may_inspect) */
} pf_pid_entry_t;

static const pf_pid_entry_t g_pid_files[] = {
    {"cmdline", PF_E_FILE, 0444u, 0, pf_p_cmdline, 0},
    {"comm", PF_E_FILE, 0644u, 0, pf_p_comm, 0},
    {"cwd", PF_E_LINK, 0777u, VIBEOS_PROCFS_LINK_CWD, 0, 1},
    {"exe", PF_E_LINK, 0777u, VIBEOS_PROCFS_LINK_EXE, 0, 1},
    {"fd", PF_E_DIR, 0500u, 0, 0, 0},
    /* 0500 as fd, where Linux has 0555 and asks may_inspect at the listing. */
    {"fdinfo", PF_E_DIR, 0500u, 1u, 0, 0},
    {"futexlog", PF_E_FILE, 0400u, 0, pf_p_futexlog, 1},
    {"maps", PF_E_FILE, 0444u, 0, pf_p_maps, 1},
    {"mounts", PF_E_FILE, 0444u, 0, pf_p_mounts, 0},
    {"root", PF_E_LINK, 0777u, VIBEOS_PROCFS_LINK_ROOT, 0, 1},
    {"stat", PF_E_FILE, 0444u, 0, pf_p_stat, 0},
    {"statm", PF_E_FILE, 0444u, 0, pf_p_statm, 0},
    {"status", PF_E_FILE, 0444u, 0, pf_p_status, 0},
    {"syscall", PF_E_FILE, 0400u, 0, pf_p_syscall, 1},
    {"task", PF_E_TASKS, 0555u, 0, 0, 0},
};
#define PF_PID_FILES ((uint32_t)(sizeof(g_pid_files) / sizeof(g_pid_files[0])))

/* ---- names ------------------------------------------------------------------------------ */

/* Node ids: what kind of thing, which one of its kind, and whose. The static
 * tree's directories are all 1 - nothing is ever done to one by id. */
#define PF_K_DIR     1u   /* a directory of the static tree, the root among them */
#define PF_K_FILE    2u   /* g_files[arg] */
#define PF_K_SELF    3u   /* the link "self" */
#define PF_K_MOUNTS  4u   /* the link "mounts" */
#define PF_K_PID     5u   /* a process's directory */
#define PF_K_ENTRY   6u   /* g_pid_files[arg] in it */
#define PF_K_FD      7u   /* descriptor arg's link in its fd directory */
#define PF_K_FDINFO  8u   /* and its file in fdinfo */
#define PF_ID(kind, arg, pid) (((uint64_t)(pid) << 32) | ((uint64_t)(arg) << 8) | (uint64_t)(kind))

typedef struct {
    uint32_t kind;
    uint32_t arg;
    uint32_t pid;
    vibeos_procfs_proc_t p;   /* the process, when there is one */
} pf_where_t;

/* There are no directories stored anywhere in the static tree: one exists
 * because a file's path runs through it. `path` names a directory when it is
 * empty or is the start of some file's path up to a slash; this returns how
 * much of that file's path it covers, slash included (0 for the root), or -1. */
static int pf_dir_prefix(const vibeos_procfs_t *pf, const char *path, uint32_t file) {
    const char *f = pf_path(pf, file);
    uint32_t i = 0;

    if (*path == 0) {
        return 0;
    }
    while (path[i] && path[i] == f[i]) {
        i++;
    }
    while (path[i] == '/') {
        path++;          /* trailing slashes */
    }
    return (path[i] == 0 && f[i] == '/') ? (int)(i + 1u) : -1;
}

static int pf_same(const char *a, const char *b) {
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == 0 && *b == 0;
}

/* Does the component at `c`, `n` bytes long, spell `name`? */
static int pf_is(const char *c, uint32_t n, const char *name) {
    uint32_t i;

    for (i = 0; i < n; i++) {
        if (name[i] != c[i]) {
            return 0;
        }
    }
    return name[n] == 0;
}

/* A component of decimal digits, as a number; 0 if it is not one. */
static uint32_t pf_number(const char *c, uint32_t n) {
    uint64_t v = 0;
    uint32_t i;

    if (n == 0u || n > 10u || (n > 1u && c[0] == '0')) {
        return 0;
    }
    for (i = 0; i < n; i++) {
        if (c[i] < '0' || c[i] > '9') {
            return 0;
        }
        v = v * 10u + (uint64_t)(c[i] - '0');
    }
    return v > 0xffffffffull ? 0u : (uint32_t)v;
}

/* The next component of *p: its start and length, *p moved past it and the
 * slashes after it. */
static const char *pf_component(const char **p, uint32_t *n) {
    const char *c = *p;
    uint32_t k = 0;

    while (c[k] && c[k] != '/') {
        k++;
    }
    *n = k;
    *p = c + k;
    while (**p == '/') {
        (*p)++;
    }
    return c;
}

static int pf_parse(const vibeos_procfs_t *pf, const char *path, pf_where_t *w) {
    const char *rest, *c;
    uint32_t n, pid, i;

    while (*path == '/') {
        path++;
    }
    w->kind = PF_K_DIR;
    w->arg = 0;
    w->pid = 0;
    if (*path == 0) {
        return 0;
    }
    rest = path;
    c = pf_component(&rest, &n);
    pid = pf_number(c, n);
    if (pf_is(c, n, "self")) {
        pid = pf->self ? pf->self() : 0u;
        if (*rest == 0) {
            w->kind = PF_K_SELF;
            return pid ? 0 : -VIBEOS_ENOENT;
        }
        /* "self/..." in one piece: a walk replaces the link before it gets
         * here, but the kernel asking for itself by name need not walk. */
    }
    if (pid != 0u) {
        if (!pf->proc || pf->proc(pid, &w->p) != 0) {
            return -VIBEOS_ENOENT;
        }
        /* Once round for <pid>/, and once more for each task/<tid>/ - which is
         * <tid>/ under another name, so a node in it is named by the tid. */
        for (;;) {
            uint32_t tgid;

            w->pid = pid;
            if (*rest == 0) {
                w->kind = PF_K_PID;
                return 0;
            }
            c = pf_component(&rest, &n);
            for (i = 0; i < PF_PID_FILES; i++) {
                if (pf_is(c, n, g_pid_files[i].name)) {
                    break;
                }
            }
            if (i == PF_PID_FILES) {
                return -VIBEOS_ENOENT;
            }
            w->kind = PF_K_ENTRY;
            w->arg = i;
            if (g_pid_files[i].type == PF_E_DIR && *rest != 0) {
                uint32_t fd, got;

                c = pf_component(&rest, &n);
                fd = pf_number(c, n);
                if (fd == 0u && !pf_is(c, n, "0")) {
                    return -VIBEOS_ENOENT;
                }
                if (*rest != 0) {
                    return -VIBEOS_ENOTDIR;
                }
                if (!pf->next_fd || pf->next_fd(pid, fd, &got) != 0 || got != fd) {
                    return -VIBEOS_ENOENT;
                }
                w->kind = g_pid_files[i].link ? PF_K_FDINFO : PF_K_FD;
                w->arg = fd;
                return 0;
            }
            if (g_pid_files[i].type != PF_E_TASKS || *rest == 0) {
                return *rest == 0 ? 0 : -VIBEOS_ENOTDIR;
            }
            /* A thread of this process, and nobody else's. */
            tgid = w->p.tgid ? w->p.tgid : w->p.pid;
            c = pf_component(&rest, &n);
            pid = pf_number(c, n);
            if (pid == 0u || pf->proc(pid, &w->p) != 0 || (w->p.tgid ? w->p.tgid : w->p.pid) != tgid) {
                return -VIBEOS_ENOENT;
            }
        }
    }
    if (pf_is(c, n, "mounts") && *rest == 0) {
        w->kind = PF_K_MOUNTS;
        return 0;
    }
    for (i = 0; i < pf_files(pf); i++) {
        if (pf_same(path, pf_path(pf, i))) {
            w->kind = PF_K_FILE;
            w->arg = i;
            return 0;
        }
    }
    for (i = 0; i < pf_files(pf); i++) {
        if (pf_dir_prefix(pf, path, i) >= 0) {
            return 0;   /* a directory of the static tree */
        }
    }
    return -VIBEOS_ENOENT;
}

/* A descriptor of the process, in Linux's words. The bus daemon finds who a
 * pidfd it was handed names by reading "Pid:" here. */
static int pf_fdinfo(const vibeos_procfs_t *pf, uint32_t pid, uint32_t fd, pf_out_t *o) {
    vibeos_procfs_fdinfo_t info = {0, 0, 0, 0};
    int r = pf->fdinfo ? pf->fdinfo(pid, fd, &info) : -VIBEOS_ENOENT, bit;

    if (r != 0) {
        return r;
    }
    pf_tag_u(o, "pos", info.pos);
    pf_str(o, "flags:\t0");
    for (bit = 30; bit > 0 && (info.flags >> bit) == 0u; bit -= 3) {
    }
    for (; bit >= 0; bit -= 3) {
        pf_char(o, (char)('0' + ((info.flags >> bit) & 7u)));
    }
    pf_char(o, '\n');
    if (info.is_pidfd) {
        pf_tag(o, "Pid");
        pf_i(o, info.pid);
        pf_str(o, "\nNSpid:\t");
        pf_i(o, info.pid);
        pf_char(o, '\n');
    }
    return 0;
}

/* The text of a file the parse found, through `o`; -ESRCH if its process has
 * gone since. */
static int pf_generate(const vibeos_procfs_t *pf, pf_where_t *w, pf_out_t *o) {
    if (w->kind == PF_K_FILE && w->arg < pf_files(pf)) {
        pf_text(pf, w->arg, o);
        return 0;
    }
    if (w->kind == PF_K_ENTRY && g_pid_files[w->arg].type == PF_E_FILE) {
        g_pid_files[w->arg].text(pf, &w->p, o);
        return 0;
    }
    if (w->kind == PF_K_FDINFO) {
        return pf_fdinfo(pf, w->pid, w->arg, o);
    }
    return -VIBEOS_EINVAL;
}

/* ---- the operations ---------------------------------------------------------------------- */

static int pf_lookup(void *fs, const char *path, vibeos_fs_node_t *out) {
    const vibeos_procfs_t *pf = (const vibeos_procfs_t *)fs;
    pf_where_t w;
    int r = pf_parse(pf, path, &w);

    if (r != 0) {
        return r;
    }
    out->id = PF_ID(w.kind, w.arg, w.pid);
    out->size = 0;
    out->is_dir = 0;
    out->nlink = 1u;
    if (w.pid != 0u) {
        out->uid = w.p.uid[1];
        out->gid = w.p.gid[1];
    }
    switch (w.kind) {
        case PF_K_DIR:
            out->id = 1u;
            out->is_dir = 1;
            out->mode = VIBEOS_S_IFDIR | 0555u;
            out->nlink = 2u;
            break;
        case PF_K_FILE: {
            /* A machine file says how long it is, as it always has here: its
             * text is short and asked for whole. A process's says 0, as Linux's
             * do, and is read to its end. */
            pf_out_t o = {0, 0, 0, 0};
            (void)pf_generate(pf, &w, &o);
            out->size = o.len;
            out->mode = VIBEOS_S_IFREG | (pf_tunable(pf, w.arg) ? 0644u : 0444u);
            break;
        }
        case PF_K_SELF:
        case PF_K_MOUNTS:
            out->mode = VIBEOS_S_IFLNK | 0777u;
            break;
        case PF_K_PID:
            out->is_dir = 1;
            out->mode = VIBEOS_S_IFDIR | 0555u;
            out->nlink = 2u;
            break;
        case PF_K_ENTRY: {
            const pf_pid_entry_t *e = &g_pid_files[w.arg];
            out->is_dir = e->type == PF_E_DIR || e->type == PF_E_TASKS;
            out->mode = e->mode | (out->is_dir ? VIBEOS_S_IFDIR
                                   : e->type == PF_E_LINK ? VIBEOS_S_IFLNK : VIBEOS_S_IFREG);
            out->nlink = out->is_dir ? 2u : 1u;
            break;
        }
        case PF_K_FDINFO:
            out->mode = VIBEOS_S_IFREG | 0444u;
            break;
        default:   /* PF_K_FD */
            out->mode = VIBEOS_S_IFLNK | 0700u;
            break;
    }
    return 0;
}

static long pf_read_at(void *fs, const vibeos_fs_node_t *node, uint64_t off, void *buf, uint32_t len) {
    const vibeos_procfs_t *pf = (const vibeos_procfs_t *)fs;
    pf_where_t w;
    pf_out_t o;
    int r;

    w.kind = (uint32_t)(node->id & 0xffu);
    w.arg = (uint32_t)((node->id >> 8) & 0xffffffu);
    w.pid = (uint32_t)(node->id >> 32);
    if (w.kind == PF_K_DIR || w.kind == PF_K_PID ||
        (w.kind == PF_K_ENTRY && w.arg < PF_PID_FILES &&
         (g_pid_files[w.arg].type == PF_E_DIR || g_pid_files[w.arg].type == PF_E_TASKS))) {
        return -VIBEOS_EISDIR;
    }
    if (w.kind == PF_K_ENTRY) {
        if (w.arg >= PF_PID_FILES || !pf->proc || pf->proc(w.pid, &w.p) != 0) {
            return -VIBEOS_ESRCH;   /* the process ended after the file was opened */
        }
        if (g_pid_files[w.arg].inspect && pf->may_inspect) {
            int deny = pf->may_inspect(w.pid);

            if (deny != 0) {
                return deny;   /* another user's maps: Linux's EACCES */
            }
        }
    } else if (w.kind == PF_K_FDINFO) {
        if (pf->may_inspect && (r = pf->may_inspect(w.pid)) != 0) {
            return r;
        }
    } else if (w.kind != PF_K_FILE || w.arg >= pf_files(pf)) {
        return -VIBEOS_EINVAL;
    }
    o.buf = (char *)buf;
    o.cap = len;
    o.skip = off;
    o.len = 0;
    if ((r = pf_generate(pf, &w, &o)) != 0) {
        return r;
    }
    if (o.len <= off) {
        return 0;
    }
    return (long)(o.len - off < len ? o.len - off : len);
}

static long pf_readlink(void *fs, const char *path, char *buf, uint32_t cap) {
    const vibeos_procfs_t *pf = (const vibeos_procfs_t *)fs;
    pf_where_t w;
    pf_out_t o = {buf, cap, 0, 0};
    int r = pf_parse(pf, path, &w);

    if (r != 0) {
        return r;
    }
    switch (w.kind) {
        case PF_K_SELF:
            pf_u(&o, pf->self ? pf->self() : 0u);
            break;
        case PF_K_MOUNTS:
            pf_str(&o, "self/mounts");
            break;
        case PF_K_ENTRY:
            if (g_pid_files[w.arg].type != PF_E_LINK || !pf->link) {
                return -VIBEOS_EINVAL;
            }
            if (g_pid_files[w.arg].inspect && pf->may_inspect && (r = pf->may_inspect(w.pid)) != 0) {
                return r;   /* where another user's process stands, and what it runs */
            }
            return pf->link(w.pid, g_pid_files[w.arg].link, 0, buf, cap);
        case PF_K_FD:
            if (pf->may_inspect && (r = pf->may_inspect(w.pid)) != 0) {
                return r;
            }
            return pf->link ? pf->link(w.pid, VIBEOS_PROCFS_LINK_FD, w.arg, buf, cap) : -VIBEOS_EINVAL;
        default:
            return -VIBEOS_EINVAL;
    }
    return (long)(o.len < cap ? o.len : cap);
}

static void pf_name(char *name, uint32_t cap, const char *src, uint32_t n) {
    uint32_t k;

    for (k = 0; k + 1u < cap && k < n; k++) {
        name[k] = src[k];
    }
    name[k] = 0;
}

/* The `index`th entry of a static directory: the next component of every
 * file's path that runs through it, each once - the first file that has a
 * component names it, and a later file with the same one is passed over.
 * 0, or -1 past the last. */
static int pf_static_entry(const vibeos_procfs_t *pf, const char *path, uint32_t index, char *name,
                           uint32_t cap, uint64_t *out_size, int *out_is_dir) {
    uint32_t i, seen = 0;

    for (i = 0; i < pf_files(pf); i++) {
        int at = pf_dir_prefix(pf, path, i);
        const char *c;
        uint32_t len = 0, j, k;
        int dup = 0;

        if (at < 0) {
            continue;
        }
        c = pf_path(pf, i) + at;
        while (c[len] && c[len] != '/') {
            len++;
        }
        for (j = 0; j < i && !dup; j++) {
            int at2 = pf_dir_prefix(pf, path, j);
            if (at2 == at) {
                const char *d = pf_path(pf, j) + at2;
                for (k = 0; k < len && d[k] == c[k]; k++) {
                }
                dup = k == len && (d[len] == 0 || d[len] == '/');
            }
        }
        if (dup || seen++ != index) {
            continue;
        }
        pf_name(name, cap, c, len);
        if (out_is_dir) {
            *out_is_dir = c[len] == '/';
        }
        if (out_size) {
            pf_out_t o = {0, 0, 0, 0};
            if (c[len] != '/') {
                pf_text(pf, i, &o);
            }
            *out_size = o.len;
        }
        return 0;
    }
    return -1;
}

/* The `index`th name in a directory, as the file layer asks for them one at a
 * time. Four kinds of directory, and each counts differently: the root is the
 * static tree, then "self" and "mounts", then one entry a process, found by
 * walking the pids from the bottom each time (nothing is cached, so a process
 * that ends between two calls is simply not listed); a process's directory is
 * the fixed table g_pid_files; task/ walks its threads and fd/ its open
 * descriptors the same way. Walking from the start is quadratic in a long
 * listing and is fine at this machine's sixty-four slots. */
static int pf_list(void *fs, const char *path, uint32_t index, char *name, uint32_t cap,
                   uint64_t *out_size, int *out_is_dir) {
    const vibeos_procfs_t *pf = (const vibeos_procfs_t *)fs;
    pf_where_t w;
    uint32_t n = 0, k;
    int r = pf_parse(pf, path, &w);

    if (r != 0) {
        return r;
    }
    if (cap == 0u) {
        return -1;
    }
    if (out_size) {
        *out_size = 0;
    }
    if (out_is_dir) {
        *out_is_dir = 0;
    }
    while (*path == '/') {
        path++;
    }
    /* The root, and the static tree under it: the static entries first, then
     * "self" and "mounts", then a directory for each process. */
    if (w.kind == PF_K_DIR) {
        if (pf_static_entry(pf, path, index, name, cap, out_size, out_is_dir) == 0) {
            return 0;
        }
        if (*path != 0) {
            return -1;   /* only the root has more than the static tree */
        }
        while (pf_static_entry(pf, path, n, name, cap, 0, 0) == 0) {
            n++;
        }
        if (index == n) {
            pf_name(name, cap, "self", 4);
            return 0;
        }
        if (index == n + 1u) {
            pf_name(name, cap, "mounts", 6);
            return 0;
        }
        {
            uint32_t pid = 0;
            pf_out_t o = {name, cap - 1u, 0, 0};

            /* The process directories are numbered after the fixed names:
             * walk the pids from the bottom, one step for each index past
             * them. */
            for (k = n + 2u; k <= index; k++) {
                pid = pf->next_pid ? pf->next_pid(pid) : 0u;
                if (pid == 0u) {
                    return -1;
                }
            }
            pf_u(&o, pid);
            name[o.len < cap - 1u ? o.len : cap - 1u] = 0;
            if (out_is_dir) {
                *out_is_dir = 1;
            }
            return 0;
        }
    }
    /* A process's own directory: the fixed table of its files. */
    if (w.kind == PF_K_PID) {
        if (index >= PF_PID_FILES) {
            return -1;
        }
        k = 0;
        while (g_pid_files[index].name[k]) {
            k++;
        }
        pf_name(name, cap, g_pid_files[index].name, k);
        if (out_is_dir) {
            *out_is_dir = g_pid_files[index].type == PF_E_DIR || g_pid_files[index].type == PF_E_TASKS;
        }
        return 0;
    }
    /* task/: one directory for each thread of the process. */
    if (w.kind == PF_K_ENTRY && g_pid_files[w.arg].type == PF_E_TASKS) {
        uint32_t tid = 0, tgid = w.p.tgid ? w.p.tgid : w.p.pid;
        pf_out_t o = {name, cap - 1u, 0, 0};

        for (k = 0; k <= index; k++) {
            tid = pf->next_tid ? pf->next_tid(tgid, tid) : 0u;
            if (tid == 0u) {
                return -1;
            }
        }
        pf_u(&o, tid);
        name[o.len < cap - 1u ? o.len : cap - 1u] = 0;
        if (out_is_dir) {
            *out_is_dir = 1;
        }
        return 0;
    }
    /* fd/ and fdinfo/: one entry for each open descriptor, found from the one after the
     * last, so a descriptor closed meanwhile is skipped rather than repeated. */
    if (w.kind == PF_K_ENTRY && g_pid_files[w.arg].type == PF_E_DIR) {
        uint32_t fd = 0, at = 0;
        pf_out_t o = {name, cap - 1u, 0, 0};

        for (k = 0; k <= index; k++) {
            if (!pf->next_fd || pf->next_fd(w.pid, at, &fd) != 0) {
                return -1;
            }
            at = fd + 1u;
        }
        pf_u(&o, fd);
        name[o.len < cap - 1u ? o.len : cap - 1u] = 0;
        return 0;
    }
    return -VIBEOS_ENOTDIR;   /* a file, not a directory: nothing to list */
}

/* The same by position. A process, a thread and a descriptor stand where their
 * own number puts them, as on Linux: `ps` reads /proc while processes end, and
 * counted from the first pid each time, one that ended moved every later one
 * down and a live process was left out of the list (M-334). */
static int pf_list_from(void *fs, const char *path, uint64_t pos, char *name, uint32_t cap, int *out_is_dir,
                        uint64_t *next) {
    const vibeos_procfs_t *pf = (const vibeos_procfs_t *)fs;
    pf_where_t w;
    pf_out_t o = {name, cap - 1u, 0, 0};
    uint64_t fixed = 0, size;
    uint32_t id = 0;
    int r = cap == 0u ? -1 : pf_parse(pf, path, &w), dir = 1;

    if (r != 0) {
        return r;
    }
    while (*path == '/') {
        path++;
    }
    if (w.kind == PF_K_DIR && *path == 0) {
        while (pf_static_entry(pf, path, (uint32_t)fixed, name, cap, 0, 0) == 0) {
            fixed++;
        }
        fixed += 2u;   /* self and mounts */
        if (pos >= fixed) {
            id = pf->next_pid && pos - fixed < 0xFFFFFFFFull ? pf->next_pid((uint32_t)(pos - fixed)) : 0u;
        }
    } else if (w.kind == PF_K_ENTRY && g_pid_files[w.arg].type == PF_E_TASKS) {
        id = pf->next_tid && pos < 0xFFFFFFFFull ? pf->next_tid(w.p.tgid ? w.p.tgid : w.p.pid, (uint32_t)pos) : 0u;
    } else if (w.kind == PF_K_ENTRY && g_pid_files[w.arg].type == PF_E_DIR) {
        if (!pf->next_fd || pos >= 0xFFFFFFFFull || pf->next_fd(w.pid, (uint32_t)pos, &id) != 0) {
            return -1;
        }
        dir = 0;
        fixed = 1;   /* a descriptor is numbered from nought: the next is one on */
    } else {
        fixed = ~0ull;
    }
    if (pos < fixed && dir) {
        *next = pos + 1u;
        return pos < (1u << 20) ? pf_list(fs, path, (uint32_t)pos, name, cap, &size, out_is_dir) : -1;
    }
    if (dir && id == 0u) {
        return -1;
    }
    pf_u(&o, id);
    name[o.len < cap - 1u ? o.len : cap - 1u] = 0;
    if (out_is_dir) {
        *out_is_dir = dir;
    }
    *next = fixed + id;
    return 0;
}

/* Writing (docs/abi/ L7). A tunable takes what is written as its new value;
 * any other file opens for writing, as Linux's do for the superuser, and
 * refuses the write itself with EIO. A write of nothing is the open asking
 * whether the file can be written at all, and the answer is yes. */
static long pf_write_at(void *fs, const vibeos_fs_node_t *node, uint64_t off, const void *buf,
                        uint32_t len) {
    const vibeos_procfs_t *pf = (const vibeos_procfs_t *)fs;
    const uint32_t kind = (uint32_t)(node->id & 0xffu), arg = (uint32_t)((node->id >> 8) & 0xffffffu);
    const vibeos_procfs_extra_t *t = kind == PF_K_FILE ? pf_tunable(pf, arg) : 0;
    int r;

    (void)off;   /* a tunable is its whole text, wherever the write lands */
    if (kind == PF_K_DIR || kind == PF_K_PID) {
        return -VIBEOS_EISDIR;
    }
    if (len == 0u) {
        return 0;
    }
    if (!t) {
        return -VIBEOS_EIO;
    }
    r = t->write((const char *)buf, len);
    return r < 0 ? r : (long)len;
}

/* O_TRUNC on a file here changes nothing: a tunable is replaced by the write
 * that follows, and nothing else can be written. */
static int pf_truncate(void *fs, const vibeos_fs_node_t *node, uint64_t size) {
    (void)fs;
    (void)node;
    (void)size;
    return 0;
}

/* Nothing is made in /proc: a name it does not have is not there, as Linux
 * says, rather than a filesystem that cannot write. */
static int pf_create(void *fs, const char *path, uint32_t mode, vibeos_fs_node_t *out) {
    (void)fs;
    (void)path;
    (void)mode;
    (void)out;
    return -VIBEOS_ENOENT;
}

static int pf_statfs(void *fs, vibeos_fs_statfs_t *out) {
    (void)fs;
    out->magic = 0x9fa0u;   /* PROC_SUPER_MAGIC */
    out->block_size = 4096u;
    out->name_max = 255u;
    out->read_only = 1;
    return 0;
}

/* No lock in this file, because there is nothing to hold one over: it keeps no
 * state. The only data it defines is the tables above and the operations below,
 * all constant; every number it prints is asked of the mount's owner at the
 * moment of the read. */
static const vibeos_fs_ops_t g_procfs_ops = {
    .lookup = pf_lookup,
    .read_at = pf_read_at,
    .write_at = pf_write_at,
    .truncate = pf_truncate,
    .create = pf_create,
    .list = pf_list,
    .list_from = pf_list_from,
    .readlink = pf_readlink,
    .statfs = pf_statfs,
    .names_by_kernel = 1,
};

uint32_t vibeos_procfs_node_pid(const vibeos_fsmount_t *mnt, uint64_t node) {
    if (!mnt || mnt->ops != &g_procfs_ops || (node & 0xffu) != PF_K_PID) {
        return 0;
    }
    return (uint32_t)(node >> 32);
}

const vibeos_fs_ops_t *vibeos_procfs_ops(void) {
    return &g_procfs_ops;
}
