/* SPDX-License-Identifier: GPL-3.0-or-later */
/* NT personality: a directory watched for changes (WO-118).
 *
 * NtNotifyChangeDirectoryFile asks to be told of the next change to the names
 * in a directory, or anywhere under it. What the first call on a handle asks -
 * the filter, the subtree - holds for the handle's life, and from then on what
 * happens between two calls is kept for the next: Windows' rules, from
 * ntdll:change and kernel32:change.
 *
 * What happened comes from the file layer, in the context of whoever did it.
 * The answer - records, a status block - goes into the memory of whoever asked,
 * which is another process's as often as not. So a change is only written down
 * here, and the asking process writes its own answer: any thread of it does, on
 * its way out of a service or at a look of a wait, before the event or the
 * handle says that it is there. */

#include "nt_internal.h"

#define CH_DIRS       32u     /* handles watched, on the whole machine */
#define CH_REQUESTS   64u     /* calls not answered yet */
#define CH_DIRS_EACH  (CH_DIRS / 4u)      /* a process's */
#define CH_REQUESTS_EACH (CH_REQUESTS / 4u)
#define CH_QUEUE      1024u   /* bytes of what happened, for one handle */
#define CH_HEAD       3u      /* a record in it: the action, the name's length, the name */
#define CH_PATH       256u
#define CH_FILTERS    0xFFFu
#define CH_LIST_DIRECTORY 0x0001u

#define CH_FILE_NAME  0x001u
#define CH_DIR_NAME   0x002u
#define CH_ATTRIBUTES 0x004u
#define CH_SIZE       0x008u
#define CH_LAST_WRITE 0x010u
#define CH_ACCESS     0x020u
#define CH_CREATION   0x040u
#define CH_SECURITY   0x100u

#define CH_ADDED      1u
#define CH_REMOVED    2u
#define CH_MODIFIED   3u
#define CH_OLD_NAME   4u
#define CH_NEW_NAME   5u

typedef struct {
    vibeos_file_t *f;         /* the watched description; no reference: its release clears this */
    vibeos_fsmount_t *mnt;
    uint64_t node;
    uint32_t owner;           /* the process */
    uint32_t filter;
    uint32_t used;            /* bytes of q */
    uint32_t last;            /* where its last record is */
    uint32_t cookie;          /* the last record is half of this rename; 0 */
    uint64_t half_at;         /* and came at this tick */
    uint8_t subtree, lost, gone;
    uint8_t blind;            /* its first call had no buffer: it is only ever told to look */
    uint8_t q[CH_QUEUE];
} ch_dir_t;

typedef struct {
    uint32_t used;            /* the order it came in, 0 free */
    vibeos_file_t *f;         /* 0: cancelled */
    vibeos_file_t *event;     /* a reference, or 0: the handle itself is signalled */
    vibeos_file_t *port;      /* a reference, or 0: the one the handle was joined to */
    uint64_t key;
    uint32_t owner, tid;
    int slot;
    uint32_t seq;
    uint32_t len;
    uint64_t iosb, buf, apc, ctx;
} ch_req_t;

/* quota: CH_DIRS_EACH a process, enforced in dir_for */
static ch_dir_t g_dir[CH_DIRS];
/* quota: CH_REQUESTS_EACH a process, enforced in nt_notify_change */
static ch_req_t g_req[CH_REQUESTS];
static uint32_t g_order;
static uint32_t g_ready;      /* something may be there to hand over */
static vibeos_lock_t g_ch_lock;

static ch_dir_t *dir_of(const vibeos_file_t *f) {
    uint32_t i;

    for (i = 0; f && i < CH_DIRS; i++) {
        if (g_dir[i].f == f) {
            return &g_dir[i];
        }
    }
    return 0;
}

/* ---- what happened --------------------------------------------------------------------- */

/* What a filter asks for that `fsn` is, and the action it is reported as; 0
 * for what no filter names. */
static uint32_t wanted(uint32_t fsn, int is_dir, uint32_t *action) {
    const uint32_t name = is_dir ? CH_DIR_NAME : CH_FILE_NAME;

    *action = CH_MODIFIED;
    switch (fsn) {
        case VIBEOS_FSN_CREATE:
            *action = CH_ADDED;
            return name | CH_CREATION;
        case VIBEOS_FSN_MOVED_TO:
            *action = CH_ADDED;
            return name;
        case VIBEOS_FSN_DELETE:
        case VIBEOS_FSN_MOVED_FROM:
            *action = CH_REMOVED;
            return name;
        case VIBEOS_FSN_MODIFY: return CH_SIZE | CH_LAST_WRITE;
        case VIBEOS_FSN_ATTRIB: return CH_ATTRIBUTES | CH_SECURITY;
        case VIBEOS_FSN_ACCESS: return CH_ACCESS;
        default: return 0;
    }
}

static int same_as_last(const ch_dir_t *d, uint32_t action, const char *name, uint32_t n) {
    const uint8_t *q = d->q + d->last;
    uint32_t i;

    if (d->used == 0u || q[0] != action || (uint32_t)(q[1] | (q[2] << 8)) != n) {
        return 0;
    }
    for (i = 0; i < n && q[CH_HEAD + i] == (uint8_t)name[i]; i++) {
    }
    return i == n;
}

/* One more thing for `d` to tell. A rename inside what it watches is its old
 * name and then its new one; one that only leaves, or arrives, is a name gone
 * or a name made. A file written ten times between two looks is told once. */
static void keep(ch_dir_t *d, uint32_t action, const char *name, uint32_t fsn, uint32_t cookie) {
    uint32_t n = 0, i;

    while (name[n]) {
        n++;
    }
    if (fsn == VIBEOS_FSN_MOVED_TO && cookie != 0u && d->cookie == cookie) {
        d->q[d->last] = CH_OLD_NAME;
        action = CH_NEW_NAME;
    }
    d->cookie = 0;
    if (d->lost || (action == CH_MODIFIED && same_as_last(d, action, name, n))) {
        return;
    }
    if (d->used + CH_HEAD + n > CH_QUEUE) {
        d->lost = 1;   /* said as "look for yourself", STATUS_NOTIFY_ENUM_DIR */
        d->used = 0;
        return;
    }
    d->last = d->used;
    d->q[d->used] = (uint8_t)action;
    d->q[d->used + 1u] = (uint8_t)n;
    d->q[d->used + 2u] = (uint8_t)(n >> 8);
    for (i = 0; i < n; i++) {
        d->q[d->used + CH_HEAD + i] = (uint8_t)name[i];
    }
    d->used += CH_HEAD + n;
    if (fsn == VIBEOS_FSN_MOVED_FROM) {
        d->cookie = cookie;
        d->half_at = ks_ticks();
    }
}

/* The file layer's hook: what happened at `path` inside `mnt`, to the node
 * `id`. The directories above it are looked up outside the lock, the nearest
 * first, and the rest only for a watch of a subtree. */
static void ch_notify(vibeos_fsmount_t *mnt, const char *path, uint64_t id, uint32_t fsn, uint32_t cookie,
                      int is_dir) {
    char dir[CH_PATH];
    uint32_t action, want = wanted(fsn, is_dir, &action), i, at, near = 1u, told = 0;
    int any = 0, deep = 0;

    if (want == 0u && fsn != VIBEOS_FSN_DELETE_SELF) {
        return;
    }
    ks_lock(&g_ch_lock, __func__);
    for (i = 0; i < CH_DIRS; i++) {
        ch_dir_t *d = &g_dir[i];

        if (!d->f || d->mnt != mnt) {
            continue;
        }
        if (fsn == VIBEOS_FSN_DELETE_SELF) {
            if (d->node == id) {
                d->gone = 1;
                told = 1;
            }
        } else if (d->filter & want) {
            any = 1;
            deep |= d->subtree;
        }
    }
    if (told) {
        __atomic_store_n(&g_ready, 1u, __ATOMIC_RELEASE);
    }
    ks_unlock(&g_ch_lock);
    for (at = 0; path[at] && at + 1u < sizeof(dir); at++) {
        dir[at] = path[at];
    }
    if (path[at]) {
        any = 0;   /* longer than any path a program could have opened */
    }
    while (any && (near || deep)) {
        vibeos_fs_node_t n;

        while (at > 0u && dir[at - 1u] != '/') {
            at--;
        }
        if (path[at] == 0) {
            break;   /* the root, which is in no directory of its mount's */
        }
        if (at <= 1u) {
            dir[0] = '/';   /* a driver spells its root so, and a path in it with or without */
            dir[1] = 0;
        } else {
            dir[at - 1u] = 0;
        }
        if (vibeos_fs_lookup(mnt, dir, &n) == 0) {
            ks_lock(&g_ch_lock, __func__);
            for (i = 0; i < CH_DIRS; i++) {
                ch_dir_t *d = &g_dir[i];

                if (d->f && d->mnt == mnt && d->node == n.id && (d->filter & want) && (near || d->subtree)) {
                    keep(d, action, path + at, fsn, cookie);
                    told = 1;
                    __atomic_store_n(&g_ready, 1u, __ATOMIC_RELEASE);
                }
            }
            ks_unlock(&g_ch_lock);
        }
        near = 0;
        if (at <= 1u) {
            break;
        }
        at--;
    }
    if (told) {
        ks_wake_waiters();
    }
}

/* ---- the answer ------------------------------------------------------------------------ */

/* Has `d` something to tell? The first half of a rename waits for the second,
 * which is behind it by a few instructions - or, for one that left what is
 * watched, never comes. */
static int has_news(const ch_dir_t *d) {
    return d->gone || d->lost || (d->used != 0u && (d->cookie == 0u || ks_ticks() - d->half_at >= 2u));
}

static int answerable(const ch_req_t *r) {
    const ch_dir_t *d;

    return r->used != 0u && (!r->f || ((d = dir_of(r->f)) != 0 && has_news(d)));
}

/* The records of `q` into the program's buffer as FILE_NOTIFY_INFORMATION: the
 * bytes they took, or 0 when they do not fit or it is not there. */
static uint32_t put_records(uint64_t buf, uint32_t len, const uint8_t *q, uint32_t used) {
    uint8_t rec[12u + 2u * CH_PATH];
    char name[CH_PATH];
    uint32_t at = 0, in = 0;

    while (in < used) {
        const uint32_t n = (uint32_t)(q[in + 1u] | (q[in + 2u] << 8));
        uint32_t i, bytes, next, head[3];

        for (i = 0; i < n && i + 1u < sizeof(name); i++) {
            name[i] = (char)q[in + CH_HEAD + i];
        }
        name[i] = 0;
        bytes = 2u * nt_utf16_put(name, rec, 12u, sizeof(rec));
        next = (12u + bytes + 3u) & ~3u;
        if (12u + bytes > sizeof(rec) || at + 12u + bytes > len) {
            return 0;
        }
        head[1] = q[in];
        head[2] = bytes;
        in += CH_HEAD + n;
        head[0] = in < used ? next : 0u;
        for (i = 0; i < 12u; i++) {
            rec[i] = (uint8_t)(head[i / 4u] >> (8u * (i % 4u)));
        }
        if (nt_copy_out(buf + at, rec, 12u + bytes) != 0) {
            return 0;
        }
        at += in < used ? next : 12u + bytes;
    }
    return at;
}

void nt_change_deliver(void) {
    const int me = ks_current();
    uint8_t q[CH_QUEUE];

    if (!__atomic_load_n(&g_ready, __ATOMIC_ACQUIRE) || me < 0) {
        return;
    }
    for (;;) {
        ch_req_t r = { 0 };
        ch_dir_t *d;
        vibeos_nt_iosb_t iosb;
        uint32_t i, used = 0, at = CH_REQUESTS, any = 0;

        iosb.status = VIBEOS_STATUS_CANCELLED;
        iosb.information = 0;
        ks_lock(&g_ch_lock, __func__);
        for (i = 0; i < CH_REQUESTS; i++) {
            if (answerable(&g_req[i])) {
                any = 1;
                if (g_req[i].owner == ks_id(me)->tgid && (at == CH_REQUESTS || g_req[i].used < g_req[at].used)) {
                    at = i;
                }
            } else if (g_req[i].used && (d = dir_of(g_req[i].f)) != 0 && d->used != 0u) {
                any = 1;   /* half a rename */
            }
        }
        if (at == CH_REQUESTS) {
            __atomic_store_n(&g_ready, any, __ATOMIC_RELEASE);
            ks_unlock(&g_ch_lock);
            return;
        }
        r = g_req[at];
        g_req[at].used = 0;
        d = dir_of(r.f);
        if (d) {
            iosb.status = d->gone ? VIBEOS_STATUS_DELETE_PENDING : VIBEOS_STATUS_NOTIFY_ENUM_DIR;
            if (!d->gone && !d->lost && !d->blind) {
                used = d->used;
                for (i = 0; i < used; i++) {
                    q[i] = d->q[i];
                }
            }
            d->used = 0;
            d->cookie = 0;
            d->lost = 0;
        }
        ks_unlock(&g_ch_lock);

        /* Outside the lock: the program's pages may have to be read in. */
        if (used != 0u) {
            iosb.information = put_records(r.buf, r.len, q, used);
            if (iosb.information != 0u) {
                iosb.status = VIBEOS_STATUS_SUCCESS;
            }
        }
        (void)nt_copy_out(r.iosb, &iosb, sizeof(iosb));
        if (r.event) {
            nt_event_set(r.event);
            vibeos_file_put(r.event);
        } else {
            ks_lock(&g_ch_lock, __func__);
            if (r.f && dir_of(r.f)) {
                __atomic_store_n(&r.f->nt_busy, 0u, __ATOMIC_RELEASE);
            }
            ks_unlock(&g_ch_lock);
        }
        if (r.port) {
            nt_port_post(r.port, r.key, r.ctx, iosb.status, iosb.information);
            vibeos_file_put(r.port);
        }
        if (r.apc != 0u) {
            (void)nt_apc_put(r.slot, r.seq, r.owner, r.apc, r.ctx, r.iosb, 0);
        }
    }
}

/* ---- asked, and no longer ---------------------------------------------------------------- */

/* A description released: whoever still waits on it is told so. */
static void ch_release(vibeos_file_t *f) {
    ch_dir_t *d;
    uint32_t i, left = 0;

    nt_port_leave(f);
    if (!f->isdir || f->nt_watch == 0u) {
        return;
    }
    ks_lock(&g_ch_lock, __func__);
    d = dir_of(f);
    if (d) {
        d->f = 0;
        for (i = 0; i < CH_REQUESTS; i++) {
            if (g_req[i].used && g_req[i].f == f) {
                g_req[i].f = 0;
                __atomic_store_n(&g_ready, 1u, __ATOMIC_RELEASE);
            }
        }
        for (i = 0; i < CH_DIRS; i++) {
            left += g_dir[i].f != 0;
        }
        if (left == 0u) {
            vibeos_fs_listen(VIBEOS_FS_LISTENER_NT, 0);   /* the file layer stops asking */
        }
    }
    ks_unlock(&g_ch_lock);
}

/* What a thread asked for ends with it, as its I/O does on Windows; the process
 * may be ending too, so nothing is written. */
void nt_change_thread_gone(uint32_t tid) {
    uint32_t i;

    for (i = 0; i < CH_REQUESTS; i++) {
        vibeos_file_t *event = 0, *port = 0;

        ks_lock(&g_ch_lock, __func__);
        if (g_req[i].used && g_req[i].tid == tid) {
            event = g_req[i].event;
            port = g_req[i].port;
            g_req[i].used = 0;
        }
        ks_unlock(&g_ch_lock);
        if (port) {
            vibeos_file_put(port);
        }
        if (event) {
            vibeos_file_put(event);
        }
    }
}

uint32_t nt_change_cancel(const vibeos_file_t *f, uint64_t iosb, int any_thread) {
    const uint32_t tid = ks_id(ks_current())->pid;
    uint32_t i, n = 0;

    ks_lock(&g_ch_lock, __func__);
    for (i = 0; i < CH_REQUESTS; i++) {
        ch_req_t *r = &g_req[i];

        if (r->used && r->f == f && (any_thread || r->tid == tid) && (iosb == 0u || r->iosb == iosb) &&
            r->owner == ks_id(ks_current())->tgid) {
            r->f = 0;
            n++;
            __atomic_store_n(&g_ready, 1u, __ATOMIC_RELEASE);
        }
    }
    ks_unlock(&g_ch_lock);
    return n;
}

void nt_change_reset(void) {
    uint32_t i;

    for (i = 0; i < CH_DIRS; i++) {
        g_dir[i].f = 0;
    }
    for (i = 0; i < CH_REQUESTS; i++) {
        g_req[i].used = 0;
    }
    g_ready = 0;
    vibeos_fs_listen(VIBEOS_FS_LISTENER_NT, 0);
    vibeos_file_on_release(ch_release);
}

/* The handle's slot, made by its first call. 0: no room. Under the lock. */
static ch_dir_t *dir_for(vibeos_file_t *f, uint32_t owner, uint32_t filter, int subtree, uint32_t len) {
    ch_dir_t *d = dir_of(f), *free_ = 0;
    uint32_t i, mine = 0;

    if (d) {
        return d;
    }
    for (i = 0; i < CH_DIRS; i++) {
        mine += g_dir[i].f != 0 && g_dir[i].owner == owner;
        free_ = !free_ && !g_dir[i].f ? &g_dir[i] : free_;
    }
    if (!free_ || mine >= CH_DIRS_EACH) {
        return 0;
    }
    free_->f = f;
    free_->mnt = f->mnt;
    free_->node = f->node;
    free_->owner = owner;
    free_->filter = filter;
    free_->subtree = subtree != 0;
    free_->used = free_->last = free_->cookie = 0;
    free_->lost = free_->gone = 0;
    free_->blind = len == 0u;
    f->nt_watch = 1;
    vibeos_fs_listen(VIBEOS_FS_LISTENER_NT, ch_notify);   /* under the lock: see ch_release */
    return free_;
}

/* NtNotifyChangeDirectoryFile(File, Event, ApcRoutine, ApcContext,
 * IoStatusBlock, Buffer, Length, CompletionFilter, WatchTree). Always PENDING,
 * for a handle opened for synchronous I/O as well: kernel32 waits. */
static long nt_notify_change(uint64_t h, uint64_t event, uint64_t apc, uint64_t ctx, uint64_t iosb,
                             uint64_t buf, uint32_t len, uint32_t filter, int subtree) {
    const int me = ks_current();
    const uint32_t owner = ks_id(me)->tgid;
    vibeos_file_t *f, *ev = 0, *port = 0;
    uint64_t key = 0;
    uint32_t st, i, mine = 0, at = CH_REQUESTS;

    if (filter == 0u || (filter & ~CH_FILTERS) != 0u || (apc != 0u && !nt_user_ok(apc, 1u, 0))) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER);
    }
    st = nt_handle_ref(h, 0, CH_LIST_DIRECTORY, &f, 0);
    if (st != VIBEOS_STATUS_SUCCESS) {
        return NT_STATUS(st);
    }
    if (!f->isdir || !f->mnt) {
        st = VIBEOS_STATUS_INVALID_PARAMETER;
    } else if (event != 0u) {
        st = nt_io_event(event, 0);
        if (st == VIBEOS_STATUS_SUCCESS) {
            st = nt_handle_ref(event, &g_nt_event_ops, VIBEOS_EVENT_MODIFY_STATE, &ev, 0);
        }
    }
    if (st == VIBEOS_STATUS_SUCCESS) {
        port = ctx != 0u && apc == 0u ? nt_port_of(f, &key) : 0;
        ks_lock(&g_ch_lock, __func__);
        for (i = 0; i < CH_REQUESTS; i++) {
            mine += g_req[i].used != 0u && g_req[i].owner == owner;
            at = at == CH_REQUESTS && !g_req[i].used ? i : at;
        }
        if (at == CH_REQUESTS || mine >= CH_REQUESTS_EACH || !dir_for(f, owner, filter, subtree, len)) {
            st = VIBEOS_STATUS_INSUFFICIENT_RESOURCES;
        } else {
            ch_req_t *r = &g_req[at];

            g_order = g_order + 1u == 0u ? 1u : g_order + 1u;
            r->used = g_order;
            r->f = f;
            r->event = ev;
            r->port = port;
            r->key = key;
            r->owner = owner;
            r->tid = ks_id(me)->pid;
            r->slot = me;
            r->seq = ks_seq(me);
            r->len = len;
            r->iosb = iosb;
            r->buf = buf;
            r->apc = apc;
            r->ctx = ctx;
            /* Not signalled from here on, and by an answer only when no event
             * was given (ntdll:change waits on both). */
            __atomic_store_n(&f->nt_busy, 1u, __ATOMIC_RELEASE);
            ev = port = 0;
            st = VIBEOS_STATUS_PENDING;
            __atomic_store_n(&g_ready, 1u, __ATOMIC_RELEASE);   /* what was kept since the last */
        }
        ks_unlock(&g_ch_lock);
    }
    if (ev) {
        vibeos_file_put(ev);
    }
    if (port) {
        vibeos_file_put(port);
    }
    vibeos_file_put(f);
    return NT_STATUS(st);
}

#define NT_CHANGE_SERVICES(X) \
    X(VIBEOS_NT_NR_NtNotifyChangeDirectoryFile, NtNotifyChangeDirectoryFile, READ, \
      PTRS(OUT(4, sizeof(vibeos_nt_iosb_t)), NT_OUT_BUF(5, 6)), \
      nt_notify_change(ARG(0), ARG(1), ARG(2), ARG(3), ARG(4), ARG(5), NT_ARG32(6), NT_ARG32(7), \
                       (ARG(8) & 0xFFu) != 0u))

NT_DEFINE_SERVICES(change, NT_CHANGE_SERVICES)
