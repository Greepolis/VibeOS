/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Linux ABI: epoll (docs/abi/ L4 step 5) - an interest list as a file.
 *
 * An entry is a description, the descriptor number it was added under, the
 * events asked and the program's word to hand back. A look asks each entry's
 * description what it can do (`ready`, as poll asks - poll.c), and the waiting
 * is poll's: look, give up the core, look again (linux_wait_ready). So there is
 * nothing to wake and no callback into the file types; epoll is poll with a
 * set that outlives the call.
 *
 * Three rules are Linux's and decide the shape:
 *
 *  - An entry belongs to the *description*, not the descriptor, and holds no
 *    reference to it: closing one descriptor of a duplicated file leaves the
 *    entry, and the last reference going takes it away. That is the release
 *    hook (vibeos_file_on_release), which runs before the slot can be handed
 *    out again - so a pointer here never names a slot's next tenant.
 *  - Edge-triggered is Linux's "something happened": what `ready` says now that
 *    it did not say at the last look, and the input again when the description
 *    counted an arrival since (`happened`, file.h). It used to be the rise
 *    alone, and a runtime that wakes its workers by writing an eventfd it never
 *    reads - tokio's - wrote into one already readable and woke nobody: S7's
 *    FinalCommander sat on "reading" for good. Only eventfd counts arrivals so
 *    far; a pipe or socket that was readable and got more is still a rise
 *    (phases.md).
 *  - An epoll can be in another's set, or in poll's; a cycle is ELOOP. A look
 *    therefore calls `ready` on descriptions that may be epolls themselves, so
 *    it never does that under this file's lock: it takes what it needs - a
 *    reference to each description, by try-get - and lets go before asking.
 *
 * The entries are one pool for every instance, so that the release hook has one
 * table to search and an instance needs no memory of its own. */

#include "linux_internal.h"

#define EP_MAX 512u      /* entries, in every instance together */
#define EP_PER_PROCESS (EP_MAX / 2u)   /* M-307; past it ENOSPC, as Linux's max_user_watches */
#define EP_DEPTH 5u      /* epolls in one chain: the top and Linux's EP_MAX_NESTS (4) below it */
#define EP_WAIT_MAX (0x7fffffffu / (uint32_t)sizeof(linux_epoll_event_t))   /* Linux's EP_MAX_EVENTS */

typedef struct {
    vibeos_file_t *owner;   /* the epoll; 0 for a free entry */
    vibeos_file_t *file;    /* what it watches */
    int32_t fd;
    uint32_t events;        /* asked, with EPOLLET / EPOLLONESHOT */
    uint64_t data;
    uint32_t seen;          /* what `ready` said at the last look, for an edge */
    uint32_t heard;         /* the description's `happened` at the last look */
    uint32_t gen;          /* moves on every change, so a look's update is refused */
    uint32_t maker;         /* the process that added it, for its share */
    uint32_t uid;           /* and the user, for theirs (M-266) */
    uint8_t armed;          /* 0 once a one-shot entry has fired, until EPOLL_CTL_MOD */
    uint32_t noted;         /* the `heard` a suppressed edge was last logged at (M-162) */
    uint32_t next;          /* the owner's next entry, plus one; the list is in index order */
} linux_ep_entry_t;

/* quota: EP_PER_PROCESS entries a process, enforced in ep_ctl_locked. */
static linux_ep_entry_t g_ep[EP_MAX];
static vibeos_lock_t g_ep_lock;

/* An instance's entries are a list through `next`, from its description's
 * `ep_first`, kept in index order so that a look resuming at an index finds
 * its place by walking its own entries and never the pool's (#80, M-188).
 * Under g_ep_lock. */
#define EP_FIRST(ep) ((ep)->ep_first)

static void ep_link(vibeos_file_t *ep, uint32_t at) {
    uint32_t *link = &EP_FIRST(ep);

    while (*link != 0u && *link - 1u < at) {
        link = &g_ep[*link - 1u].next;
    }
    g_ep[at].next = *link;
    *link = at + 1u;
}

static void ep_unlink(vibeos_file_t *ep, uint32_t at) {
    uint32_t *link = &EP_FIRST(ep);

    while (*link != 0u && *link != at + 1u) {
        link = &g_ep[*link - 1u].next;
    }
    if (*link != 0u) {
        *link = g_ep[at].next;
    }
    g_ep[at].next = 0u;
}

#define EP_FLAGS (LINUX_EPOLLET | LINUX_EPOLLONESHOT | LINUX_EPOLLWAKEUP | LINUX_EPOLLEXCLUSIVE)
/* What may go with EPOLLEXCLUSIVE - Linux's EPOLLEXCLUSIVE_OK_BITS; ONESHOT may not. */
#define EP_EXCLUSIVE_OK ((uint32_t)(LINUX_EPOLLEXCLUSIVE | LINUX_EPOLLET | LINUX_EPOLLWAKEUP | LINUX_POLLIN | \
                                    LINUX_POLLOUT | LINUX_POLLERR | LINUX_POLLHUP))

/* ---- the file type ------------------------------------------------------------------- */

typedef struct {
    uint32_t at;            /* index in g_ep */
    uint32_t gen;
    vibeos_file_t *file;    /* with a reference */
    uint32_t events;
    uint64_t data;
    uint32_t seen;
    uint32_t heard;
} linux_ep_snap_t;

/* How many entries one look takes; more stay for the next look, in pool order.
 * Bounded so that a look is a stack array, not an allocation. */
#define EP_LOOK 64u

/* How many entries ep_ready takes at a time. It is the one that recurses - an
 * epoll inside an epoll asks its own entries through linux_revents, down to
 * EP_DEPTH levels - and with EP_LOOK's 2.5 KiB a level, five levels were
 * twelve kilobytes on an eight-kilobyte kernel stack with no guard page below
 * it (external review, 2026-10-07). It only answers yes or no, so a few at a
 * time cost it nothing but turns of the loop. */
#define EP_READY_LOOK 4u
_Static_assert(EP_DEPTH * EP_READY_LOOK * sizeof(linux_ep_snap_t) <= 1024u,
               "ep_ready recurses EP_DEPTH deep: its snapshot must stay small");

/* Take a reference to each armed entry of `ep`, from `from` on, under the lock,
 * at most `cap` of them. A description whose last reference is going is
 * skipped: its entry is about to be removed by the release hook, which is
 * waiting for this lock. */
static uint32_t ep_snapshot(vibeos_file_t *ep, uint32_t from, linux_ep_snap_t *out, uint32_t cap,
                            uint32_t *next) {
    uint32_t n = 0, i;

    uint32_t link;

    ks_lock(&g_ep_lock, __func__);
    for (link = EP_FIRST(ep); link != 0u && link - 1u < from; link = g_ep[link - 1u].next) {
    }
    for (; link != 0u && n < cap; link = g_ep[link - 1u].next) {
        linux_ep_entry_t *e = &g_ep[link - 1u];

        i = link - 1u;
        if (!e->armed || !vibeos_file_try_get(e->file)) {
            continue;
        }
        out[n].at = i;
        out[n].gen = e->gen;
        out[n].file = e->file;
        out[n].events = e->events;
        out[n].data = e->data;
        out[n].seen = e->seen;
        out[n].heard = e->heard;
        n++;
    }
    ks_unlock(&g_ep_lock);
    /* The entry this look stopped before, or the end when the list ran out. */
    *next = link != 0u ? link - 1u : EP_MAX;
    return n;
}

/* What an entry reports now: its events as poll would say them, the hangup and
 * the error always - and for an edge-triggered one what has risen, and the
 * input again if something arrived since the last look (`happened`, file.h).
 * The count is read before the state, so an arrival between the two is heard
 * at the next look rather than lost. */
static uint32_t ep_judge(const linux_ep_snap_t *s, uint32_t *now, uint32_t *heard) {
    uint32_t h = __atomic_load_n(&s->file->happened, __ATOMIC_ACQUIRE) +
                 (s->file->ops->arrivals ? s->file->ops->arrivals(s->file) : 0u);
    uint32_t got = linux_revents(s->file, s->events & ~(uint32_t)EP_FLAGS);
    uint32_t rep;

    *now = got;
    *heard = h;
    if (!(s->events & LINUX_EPOLLET)) {
        return got;
    }
    rep = got & ~s->seen;
    if (h != s->heard) {
        rep |= got & (uint32_t)(LINUX_POLLIN | LINUX_POLLRDNORM);
    }
    return rep;
}

/* An epoll is readable while one of its entries would be reported. */
static uint32_t ep_ready(vibeos_file_t *ep) {
    linux_ep_snap_t s[EP_READY_LOOK];
    uint32_t from = 0, n, i, now, heard, r = 0;

    while (from < EP_MAX && r == 0) {
        n = ep_snapshot(ep, from, s, EP_READY_LOOK, &from);
        for (i = 0; i < n; i++) {
            if (r == 0 && ep_judge(&s[i], &now, &heard) != 0) {
                r = VIBEOS_READY_IN;
            }
            vibeos_file_put(s[i].file);
        }
    }
    if (r != 0u) {
        ks_wait_name(~0ull);   /* the entries after that one were not asked */
    }
    return r;
}

static int ep_stat(vibeos_file_t *f, vibeos_file_stat_t *out) {
    (void)f;
    out->mode = VIBEOS_S_IFREG | 0600u;   /* Linux's anonymous inode */
    out->size = 0;
    return 0;
}

static void ep_release(vibeos_file_t *ep);

const vibeos_file_ops_t linux_fops_epoll = {
    .name = "eventpoll",
    .stat = ep_stat,
    .ready = ep_ready,
    .release = ep_release,
};

static uint32_t g_ep_used;

static void ep_drop(vibeos_file_t *ep, uint32_t at) {
    ep_unlink(ep, at);
    __atomic_sub_fetch(&g_ep[at].file->ep_watched, 1u, __ATOMIC_ACQ_REL);
    g_ep[at].owner = 0;
    g_ep[at].file = 0;
    g_ep[at].gen++;
    __atomic_sub_fetch(&g_ep_used, 1u, __ATOMIC_ACQ_REL);
}

/* A description going: every entry it owns, if it is an epoll, and every entry
 * that watches it. Registered with the file layer (linux_epoll_init); runs for
 * every description, and nearly none was ever in a set: those return at once,
 * without the lock or a search of the pool (M-188). Whoever adds an entry
 * holds a reference, so the last one going sees the count it left. */
static void ep_forget(vibeos_file_t *f) {
    uint32_t i;

    if (__atomic_load_n(&f->ep_watched, __ATOMIC_ACQUIRE) == 0u &&
        __atomic_load_n(&EP_FIRST(f), __ATOMIC_ACQUIRE) == 0u) {
        return;
    }
    ks_lock(&g_ep_lock, __func__);
    while (EP_FIRST(f) != 0u) {
        ep_drop(f, EP_FIRST(f) - 1u);
    }
    for (i = 0; i < EP_MAX && f->ep_watched != 0u; i++) {
        if (g_ep[i].owner != 0 && g_ep[i].file == f) {
            ep_drop(g_ep[i].owner, i);
        }
    }
    ks_unlock(&g_ep_lock);
}

static void ep_release(vibeos_file_t *ep) {
    ep_forget(ep);
}

/* Entries in use in every instance: for the host test that a description's
 * going takes its entries with it, which could not be seen from a program
 * (sabotage case 4 of abi-epoll.txt went NOT RED: the slot a new description
 * lands in is not always the freed one). */
uint32_t linux_epoll_entries(void) {
    return __atomic_load_n(&g_ep_used, __ATOMIC_ACQUIRE);
}

/* Once on the machine; before every test on the host, whose file table is reset
 * under the pool - so the pool is emptied here, not assumed empty. */
void linux_epoll_init(void) {
    uint32_t i;

    for (i = 0; i < EP_MAX; i++) {
        g_ep[i].owner = 0;
        g_ep[i].file = 0;
        g_ep[i].next = 0;
    }
    __atomic_store_n(&g_ep_used, 0u, __ATOMIC_RELEASE);
    vibeos_file_on_release(ep_forget);
    linux_close_rules_register();
}

/* ---- epoll_create, epoll_create1 ----------------------------------------------------- */

static long linux_sys_epoll_create1(uint64_t flags) {
    vibeos_file_t *f;

    if (flags & ~(uint64_t)LINUX_EPOLL_CLOEXEC) {
        return -VIBEOS_EINVAL;
    }
    if (!(f = vibeos_file_alloc(&linux_fops_epoll, 0))) {
        return -VIBEOS_ENFILE;
    }
    return linux_fd_install(f, (flags & LINUX_EPOLL_CLOEXEC) ? VIBEOS_FD_CLOEXEC : 0u, 0);
}

/* The size is a hint nobody has read since Linux 2.6.8; it must be positive. */
static long linux_sys_epoll_create(uint64_t size) {
    return VIBEOS_ARG_INT(size) <= 0 ? -VIBEOS_EINVAL : linux_sys_epoll_create1(0);
}

/* ---- epoll_ctl ----------------------------------------------------------------------- */

static int ep_find(vibeos_file_t *ep, vibeos_file_t *f, int32_t fd) {
    uint32_t i;

    uint32_t link;

    for (link = EP_FIRST(ep); link != 0u; link = g_ep[link - 1u].next) {
        i = link - 1u;
        if (g_ep[i].file == f && g_ep[i].fd == fd) {
            return (int)i;
        }
    }
    return -1;
}

/* The entries one look may come to ask, through every epoll below it: Linux
 * bounds the same thing by counting the paths to a file (EINVAL there too).
 * Depth alone did not: twelve epolls a level, five levels, and a look asked a
 * quarter of a million entries in one system call, interrupts masked (M-267).
 * Above the pool's size, so a set with no epoll in it is never refused. */
#define EP_REACH 1024u
_Static_assert(EP_REACH > EP_MAX, "a plain set always fits");

/* Is every instance still within bounds, with the entry just linked? -ELOOP for
 * a cycle or a chain longer than Linux allows: five epolls is the most -
 * EP_MAX_NESTS is four levels below the top - and LTP's epoll_ctl04 builds
 * exactly five and asks for a sixth. -EINVAL for a look that would ask too many.
 *
 * Every instance's depth and reach at once, from those a level shorter, in
 * EP_DEPTH passes over the pool: walking the chains instead took as long as
 * there are paths, which is what this is here to refuse. An instance is known
 * by its first entry; one with none is a chain of one that reaches nothing.
 * A cycle never settles, so it comes out too deep. Under the lock. */
static long ep_bounds(void) {
    static uint16_t depth[2][EP_MAX + 1u], reach[2][EP_MAX + 1u];
    uint32_t pass, i, was = 0, now = 1;

    for (i = 0; i <= EP_MAX; i++) {
        depth[0][i] = depth[1][i] = 1;
        reach[0][i] = reach[1][i] = 0;
    }
    for (pass = 0; pass < EP_DEPTH; pass++) {
        for (i = 0; i <= EP_MAX; i++) {
            depth[now][i] = 1;
            reach[now][i] = 0;
        }
        for (i = 0; i < EP_MAX; i++) {
            uint32_t top, r = 1;

            if (g_ep[i].owner == 0) {
                continue;
            }
            top = EP_FIRST(g_ep[i].owner);
            if (g_ep[i].file->ops == &linux_fops_epoll) {
                uint32_t in = EP_FIRST(g_ep[i].file);

                r += reach[was][in];
                if (depth[was][in] + 1u > depth[now][top]) {
                    depth[now][top] = (uint16_t)(depth[was][in] + 1u);
                }
            }
            r += reach[now][top];
            reach[now][top] = (uint16_t)(r > EP_REACH ? EP_REACH + 1u : r);
        }
        was = now;
        now ^= 1u;
    }
    for (i = 1; i <= EP_MAX; i++) {
        if (depth[was][i] > EP_DEPTH) {
            return -VIBEOS_ELOOP;
        }
    }
    for (i = 1; i <= EP_MAX; i++) {
        if (reach[was][i] > EP_REACH) {
            return -VIBEOS_EINVAL;
        }
    }
    return 0;
}

static long ep_ctl_locked(vibeos_file_t *ep, uint64_t op, vibeos_file_t *f, int32_t fd,
                          const linux_epoll_event_t *ev) {
    int at = ep_find(ep, f, fd);
    uint32_t i, k, mine = 0, me, nested, uid = vibeos_files_charge(), his = 0, users = 0;
    long r;

    switch (op) {
        case LINUX_EPOLL_CTL_ADD:
            if (at >= 0) {
                return -VIBEOS_EEXIST;
            }
            for (i = 0; i < EP_MAX && g_ep[i].owner != 0; i++) {
            }
            me = ks_id(ks_current())->tgid;
            nested = f->ops == &linux_fops_epoll;
            for (k = 0; k < EP_MAX; k++) {
                mine += g_ep[k].owner != 0 && g_ep[k].maker == me;
                his += g_ep[k].owner != 0 && g_ep[k].uid == uid;
                users += g_ep[k].owner != 0 && g_ep[k].uid != 0u;
                nested |= g_ep[k].owner != 0 && g_ep[k].file == ep;
            }
            if (i == EP_MAX || mine >= EP_PER_PROCESS || vibeos_share_refused(uid, his, users, 1u, EP_MAX)) {
                return -VIBEOS_ENOSPC;
            }
            g_ep[i].maker = me;
            g_ep[i].uid = uid;
            g_ep[i].file = f;
            g_ep[i].fd = fd;
            g_ep[i].events = ev->events;
            g_ep[i].data = ev->data;
            g_ep[i].seen = 0;
            g_ep[i].heard = __atomic_load_n(&f->happened, __ATOMIC_ACQUIRE);
            g_ep[i].armed = 1;
            g_ep[i].gen++;
            g_ep[i].owner = ep;
            ep_link(ep, i);
            __atomic_add_fetch(&f->ep_watched, 1u, __ATOMIC_ACQ_REL);
            __atomic_add_fetch(&g_ep_used, 1u, __ATOMIC_ACQ_REL);
            /* Only an epoll in another makes a chain, or an entry in one that
             * others look through. */
            if (nested && (r = ep_bounds()) != 0) {
                ep_drop(ep, i);
                return r;
            }
            return 0;
        case LINUX_EPOLL_CTL_MOD:
            if (at < 0) {
                return -VIBEOS_ENOENT;
            }
            /* An entry added with EPOLLEXCLUSIVE stays as it is (Linux's EINVAL). */
            if (g_ep[at].events & LINUX_EPOLLEXCLUSIVE) {
                return -VIBEOS_EINVAL;
            }
            g_ep[at].events = ev->events;
            g_ep[at].data = ev->data;
            g_ep[at].seen = 0;      /* a modified entry reports what is ready now */
            g_ep[at].armed = 1;
            g_ep[at].gen++;
            return 0;
        case LINUX_EPOLL_CTL_DEL:
            if (at < 0) {
                return -VIBEOS_ENOENT;
            }
            ep_drop(ep, (uint32_t)at);
            return 0;
        default:
            return -VIBEOS_EINVAL;
    }
}

/* epoll_ctl(epfd, op, fd, event): the event is read for ADD and MOD, and not for
 * DEL, which old programs call with a null one. */
static long linux_sys_epoll_ctl(uint64_t epfd, uint64_t op, uint64_t fd, uint64_t ev_uptr) {
    linux_epoll_event_t ev;
    vibeos_file_t *ep, *f;
    long r;

    ev.events = 0;
    ev.data = 0;
    if (op != LINUX_EPOLL_CTL_DEL) {
        if (!linux_user_ok(ev_uptr, sizeof(ev), 0) ||
            vibeos_uaccess_copy(&ev, (const void *)(uintptr_t)ev_uptr, sizeof(ev)) != 0) {
            return -VIBEOS_EFAULT;
        }
    }
    if (!(ep = linux_file_get(epfd))) {
        return -VIBEOS_EBADF;
    }
    if (!(f = linux_file_get(fd))) {
        vibeos_file_put(ep);
        return -VIBEOS_EBADF;
    }
    if (f->ops->ready == 0) {
        r = -VIBEOS_EPERM;          /* a regular file or a directory: always ready */
    } else if (ep->ops != &linux_fops_epoll || f == ep) {
        r = -VIBEOS_EINVAL;
    } else if ((ev.events & LINUX_EPOLLEXCLUSIVE) &&
               (op == LINUX_EPOLL_CTL_MOD || (ev.events & ~EP_EXCLUSIVE_OK) || f->ops == &linux_fops_epoll)) {
        r = -VIBEOS_EINVAL;         /* EXCLUSIVE to MOD, with ONESHOT, or on an epoll */
    } else {
        ks_lock(&g_ep_lock, __func__);
        r = ep_ctl_locked(ep, op, f, VIBEOS_ARG_INT(fd), &ev);
        ks_unlock(&g_ep_lock);
        if (r == 0) {
            ks_wake_waiters();   /* what was added may be ready, for a thread waiting already */
        }
    }
    vibeos_file_put(f);
    vibeos_file_put(ep);
    return r;
}

/* ---- epoll_wait, epoll_pwait, epoll_pwait2 -------------------------------------------- */

typedef struct {
    vibeos_file_t *ep;
    uint64_t out;
    uint32_t max;
} linux_ep_wait_t;

/* One look: entries reported into the program's array, up to max. An
 * edge-triggered entry remembers what it saw; a one-shot one that was reported
 * is disarmed. Both are written back only to the entry as it was looked at - if
 * a ctl changed it meanwhile, the change stands. */
static long ep_look(void *ctx) {
    const linux_ep_wait_t *w = (const linux_ep_wait_t *)ctx;
    linux_ep_snap_t s[EP_LOOK];
    uint32_t from = 0, n, i, got = 0;
    long fault = 0;

    while (from < EP_MAX && got < w->max) {
        n = ep_snapshot(w->ep, from, s, EP_LOOK, &from);
        for (i = 0; i < n; i++) {
            uint32_t now = 0, heard = 0, rep = 0;
            int fired = 0, judged = got < w->max;

            if (judged) {
                rep = ep_judge(&s[i], &now, &heard);
            }

            if (rep != 0u && fault == 0) {
                linux_epoll_event_t o;

                o.events = rep;
                o.data = s[i].data;
                if (vibeos_uaccess_copy((void *)(uintptr_t)(w->out + got * sizeof(o)), &o, sizeof(o)) != 0) {
                    fault = -VIBEOS_EFAULT;
                } else {
                    got++;
                    fired = 1;
                }
            }
            /* A readiness counts as seen only once it has been reported: an
             * event whose copy failed was never delivered, and an
             * edge-triggered entry marked seen would not report it again
             * (#27). Nothing to report still records the state, as before. */
            if (judged && (fired || (rep == 0u && (s[i].events & LINUX_EPOLLET)))) {
                int suppressed = 0;
                int32_t sfd = 0;

                ks_lock(&g_ep_lock, __func__);
                if (g_ep[s[i].at].gen == s[i].gen) {
                    /* Readable, edge-triggered, and not reported: an edge
                     * this look judged already seen. Logged once per arrival
                     * count, beside the futex events (M-162): the Linux
                     * fcmd's F7 key was never read, with its input thread in
                     * epoll_wait for good. */
                    if (!fired && (now & (LINUX_POLLIN | LINUX_POLLRDNORM)) != 0u &&
                        g_ep[s[i].at].noted != heard) {
                        g_ep[s[i].at].noted = heard;
                        suppressed = 1;
                        sfd = g_ep[s[i].at].fd;
                    }
                    if (s[i].events & LINUX_EPOLLET) {
                        g_ep[s[i].at].seen = now;
                        g_ep[s[i].at].heard = heard;
                    }
                    if (fired && (s[i].events & LINUX_EPOLLONESHOT)) {
                        g_ep[s[i].at].armed = 0;
                    }
                }
                ks_unlock(&g_ep_lock);
                if (suppressed) {
                    linux_futex_note('S', ((uint64_t)(uint32_t)sfd << 32) | heard, now);
                }
            }
            vibeos_file_put(s[i].file);
        }
    }
    return got != 0u ? (long)got : fault;
}

/* The common call: `ticks` < 0 waits for ever, 0 looks once. */
static long ep_wait(uint64_t epfd, uint64_t events, uint64_t maxevents, int64_t ticks, int has_mask,
                    uint64_t mask) {
    linux_ep_wait_t w;
    long r;
    int32_t max = VIBEOS_ARG_INT(maxevents);

    /* The array was judged by the row (OUT_VEC) when max is in range. */
    if (max <= 0 || (uint64_t)max > EP_WAIT_MAX) {
        return -VIBEOS_EINVAL;
    }
    if (!(w.ep = linux_file_get(epfd))) {
        return -VIBEOS_EBADF;
    }
    if (w.ep->ops != &linux_fops_epoll) {
        vibeos_file_put(w.ep);
        return -VIBEOS_EINVAL;
    }
    w.out = events;
    w.max = (uint32_t)max;
    if (has_mask) {
        linux_mask_swap(mask);
    }
    r = linux_wait_ready(ep_look, &w, ticks, 0);
    if (has_mask) {
        linux_mask_back(r);
    }
    vibeos_file_put(w.ep);
    return r;
}

/* A timeout in milliseconds as ticks, rounded up; negative is for ever. */
static int64_t ep_ms(uint64_t timeout) {
    int32_t ms = VIBEOS_ARG_INT(timeout);

    return ms < 0 ? -1 : (int64_t)(((uint64_t)ms * ks_hz() + 999u) / 1000u);
}

/* The mask, if there is one: Linux's size must be its own (8), else EINVAL. */
static long ep_mask(uint64_t uptr, uint64_t size, int *has, uint64_t *mask) {
    *has = 0;
    if (uptr == 0u) {
        return 0;
    }
    if (size != 8u) {
        return -VIBEOS_EINVAL;
    }
    if (!linux_user_ok(uptr, 8, 0) || vibeos_uaccess_copy(mask, (const void *)(uintptr_t)uptr, 8) != 0) {
        return -VIBEOS_EFAULT;
    }
    *has = 1;
    return 0;
}

static long linux_sys_epoll_pwait(uint64_t epfd, uint64_t events, uint64_t max, uint64_t timeout,
                                  uint64_t mask_uptr, uint64_t size) {
    uint64_t mask = 0;
    int has;
    long r = ep_mask(mask_uptr, size, &has, &mask);

    return r != 0 ? r : ep_wait(epfd, events, max, ep_ms(timeout), has, mask);
}

static long linux_sys_epoll_pwait2(uint64_t epfd, uint64_t events, uint64_t max, uint64_t ts_uptr,
                                   uint64_t mask_uptr, uint64_t size) {
    uint64_t mask = 0;
    int64_t ticks = -1;
    int has;
    long r = ep_mask(mask_uptr, size, &has, &mask);

    if (r != 0) {
        return r;
    }
    if (ts_uptr != 0u) {
        linux_timespec_t ts;

        if (vibeos_uaccess_copy(&ts, (const void *)(uintptr_t)ts_uptr, sizeof(ts)) != 0) {
            return -VIBEOS_EFAULT;
        }
        if ((ticks = linux_ticks_of(&ts)) < 0) {
            return -VIBEOS_EINVAL;
        }
    }
    return ep_wait(epfd, events, max, ticks, has, mask);
}

#define LINUX_EPOLL_SYSCALLS(X) \
    X(213, epoll_create,  EPOLL, NOPTR, linux_sys_epoll_create(ARG(0))) \
    X(291, epoll_create1, EPOLL, NOPTR, linux_sys_epoll_create1(ARG(0))) \
    X(233, epoll_ctl,     EPOLL, NOPTR, linux_sys_epoll_ctl(ARG(0), ARG(1), ARG(2), ARG(3))) \
    X(232, epoll_wait,    EPOLL, PTRS(OUT_VEC32(1, 2, sizeof(linux_epoll_event_t), EP_WAIT_MAX)), ep_wait(ARG(0), ARG(1), ARG(2), ep_ms(ARG(3)), 0, 0)) \
    X(281, epoll_pwait,   EPOLL, PTRS(OUT_VEC32(1, 2, sizeof(linux_epoll_event_t), EP_WAIT_MAX)), linux_sys_epoll_pwait(ARG(0), ARG(1), ARG(2), ARG(3), ARG(4), ARG(5))) \
    X(441, epoll_pwait2,  EPOLL, PTRS(IN_OPT(3, sizeof(linux_timespec_t)), OUT_VEC32(1, 2, sizeof(linux_epoll_event_t), EP_WAIT_MAX)), linux_sys_epoll_pwait2(ARG(0), ARG(1), ARG(2), ARG(3), ARG(4), ARG(5)))

LINUX_DEFINE_SYSCALLS(epoll, LINUX_EPOLL_SYSCALLS)
