/* SPDX-License-Identifier: GPL-3.0-or-later */
/* NT personality: named pipes (WO-013).
 *
 * A pipe is a name with instances; an instance is one server end and at most
 * one client end, and what each writes the other reads. The bytes travel in
 * the kernel's own pipes (kernel/ipc/pipe.c), one for each direction, made
 * when a client connects - the capacity is theirs, and the quotas a program
 * asks for are only reported back.
 *
 * A pipe of messages carries each with its length in front, in the same ring:
 * a read in message mode stops at the message's end, and one too small for it
 * says BUFFER_OVERFLOW and leaves the rest for the next. That makes a read or
 * a write more than one step on the ring, so an instance admits one reader and
 * one writer for each direction at a time, and the others wait their turn.
 *
 * Every call is synchronous, as everywhere in this personality: a listen
 * returns with a client there, whatever the handle was opened for (WO-113).
 *
 * CreatePipe is this too: kernel32 makes a pipe by a name nobody else has and
 * opens its other end, as Windows' does. */

#include "nt_internal.h"
#include "vibeos/pipe.h"

#define NT_PIPE_MAX 64u
#define NT_PIPE_PER_PROCESS 32u
#define NT_PIPE_PER_USER 48u
#define NT_PIPE_STEP 1024u   /* copied at once, through the kernel's stack */
#define NT_PIPE_DEFAULT_WAIT 500000ll   /* 50 ms, as Windows' */

enum { SERVER = 0, CLIENT = 1 };

typedef struct {
    uint32_t state;           /* 0: free; else FILE_PIPE_*_STATE                */
    uint32_t gen;             /* moved when what the ends hold stops being this */
    uint32_t tgid;            /* its maker, for the shares; and the user        */
    uint32_t uid;
    uint32_t charge;          /* the user its pages are charged to              */
    uint32_t share;           /* what a client may do: FILE_SHARE_READ, _WRITE  */
    uint32_t message;         /* written as messages                            */
    uint32_t max;
    uint32_t quota[2];        /* inbound, outbound                              */
    int64_t wait;             /* the default WaitNamedPipe is told              */
    vibeos_file_t *end[2];    /* no reference: an end's release clears it       */
    int ring[2];              /* the kernel's pipe the server, the client reads */
    uint32_t mode[2];         /* an end reads messages                          */
    uint32_t nowait[2];       /* an end's calls do not wait                     */
    uint32_t reading[2];      /* for each ring: somebody is at it               */
    uint32_t writing[2];
    int64_t left[2];          /* of the message being read; -1 between messages */
    uint32_t messages[2];
    uint32_t len;
    uint16_t name[NT_NAME_MAX];
} nt_pipe_t;

/* quota: NT_PIPE_PER_PROCESS instances a process and NT_PIPE_PER_USER a user
 * but root, enforced in pipe_claim; an instance is given back when both its
 * ends are closed (pipe_release). */
static nt_pipe_t g_pipe[NT_PIPE_MAX];   /* under the object lock */

extern const vibeos_file_ops_t g_nt_pipe_ops;

void nt_pipe_reset(void) {
    uint32_t i;

    for (i = 0; i < NT_PIPE_MAX; i++) {
        g_pipe[i].state = 0;
    }
}

int nt_pipe_is(const vibeos_file_t *f) { return f->ops == &g_nt_pipe_ops; }

static int kcopy(void *dst, const void *src, uint64_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;

    while (n-- != 0u) {
        *d++ = *s++;
    }
    return 0;
}

static uint16_t up(uint16_t c) { return c >= 'a' && c <= 'z' ? (uint16_t)(c - 32u) : c; }

/* Where a pipe's name begins in `n` - \??\pipe\ or \Device\NamedPipe\ - which
 * is its end for the pipes' own directory; 0 for a name of anything else. */
uint32_t nt_pipe_name(const nt_name_t *n) {
    static const char *const at[2] = { "\\??\\PIPE", "\\DEVICE\\NAMEDPIPE" };
    uint32_t i, k;

    for (k = 0; k < 2u; k++) {
        for (i = 0; i < n->len && at[k][i] && up(n->chars[i]) == (uint8_t)at[k][i]; i++) {
        }
        if (!at[k][i] && (i == n->len || n->chars[i] == '\\')) {
            return i == n->len ? i : i + 1u;
        }
    }
    return 0;
}

/* Under the lock: is it an instance of the pipe `chars` names? Pipes' names
 * have no case, whatever a caller asks. */
static int same_name(const nt_pipe_t *p, const uint16_t *chars, uint32_t len) {
    uint32_t i;

    if (p->state == 0u || p->len != len) {
        return 0;
    }
    for (i = 0; i < len && up(p->name[i]) == up(chars[i]); i++) {
    }
    return i == len;
}

/* Under the lock: the instance `f` is an end of, or null for a client its
 * server has disconnected, and for the pipes' directory. */
static nt_pipe_t *pipe_of(const vibeos_file_t *f, int *side) {
    nt_pipe_t *p = f->pipe >= 0 && f->pipe < (int)NT_PIPE_MAX ? &g_pipe[f->pipe] : 0;

    *side = f->pipe_write;
    return p && p->state != 0u && p->end[*side] == f ? p : 0;
}

/* Under the lock: what an end holds of the rings, taken away from it; given
 * back by the caller once the lock is, as a ring's last end frees its pages. */
static void ends_take(const nt_pipe_t *p, int side, int slot[2]) {
    slot[0] = p->ring[side];
    slot[1] = p->ring[!side];
}

static void ends_give(const int slot[2]) {
    if (slot[0] >= 0) {
        vibeos_pipe_release_end(slot[0], 0);
    }
    if (slot[1] >= 0) {
        vibeos_pipe_release_end(slot[1], 1);
    }
}

static void pipe_unconnected(nt_pipe_t *p, uint32_t state) {
    int i;

    p->state = state;
    p->gen++;
    for (i = 0; i < 2; i++) {
        p->ring[i] = -1;
        p->reading[i] = p->writing[i] = 0;
        p->left[i] = -1;
        p->messages[i] = 0;
    }
}

/* ---- moving bytes ------------------------------------------------------------------ */

/* One reader's or writer's turn at a ring, which it holds an end of its own of:
 * the instance may be disconnected, and taken by others, while it waits. */
typedef struct {
    nt_pipe_t *p;
    uint32_t gen;
    int r;                /* which ring */
    int write;
    int slot;
    uint32_t message;
    uint32_t stop;        /* a message-mode read */
    uint32_t nowait;
    int64_t left;
    uint32_t taken;       /* messages begun, or written */
} turn_t;

static uint32_t pipe_pause(void) {
    int me = ks_current();

    if (me >= 0 && nt_signal_ends_wait(me)) {
        return VIBEOS_STATUS_USER_APC;
    }
    ks_wait_tick();
    return VIBEOS_STATUS_SUCCESS;
}

static uint32_t turn_take(vibeos_file_t *f, int write, turn_t *t) {
    for (;;) {
        uint32_t st = VIBEOS_STATUS_SUCCESS, *busy;
        nt_pipe_t *p;
        int side;

        nt_ob_lock();
        p = pipe_of(f, &side);
        if (!p) {
            st = f->pipe >= 0 ? VIBEOS_STATUS_PIPE_DISCONNECTED : VIBEOS_STATUS_INVALID_DEVICE_REQUEST;
        } else if (p->state == VIBEOS_NT_PIPE_LISTENING) {
            st = VIBEOS_STATUS_PIPE_LISTENING;
        } else if (p->state == VIBEOS_NT_PIPE_DISCONNECTED) {
            st = VIBEOS_STATUS_PIPE_DISCONNECTED;
        } else if (p->ring[write ? !side : side] < 0) {
            st = VIBEOS_STATUS_INVALID_PIPE_STATE;   /* nothing goes that way */
        }
        if (st != VIBEOS_STATUS_SUCCESS) {
            nt_ob_unlock();
            return st;
        }
        t->r = write ? !side : side;
        busy = write ? &p->writing[t->r] : &p->reading[t->r];
        if (!*busy) {
            *busy = 1u;
            t->p = p;
            t->gen = p->gen;
            t->write = write;
            t->slot = p->ring[t->r];
            t->message = p->message;
            t->stop = p->message && p->mode[side];
            t->nowait = p->nowait[side];
            t->left = p->left[t->r];
            t->taken = 0;
            vibeos_pipe_add_end(t->slot, write);
            nt_ob_unlock();
            return VIBEOS_STATUS_SUCCESS;
        }
        nt_ob_unlock();
        if ((st = pipe_pause()) != VIBEOS_STATUS_SUCCESS) {
            return st;
        }
    }
}

/* Is it still the connection the turn began in? */
static int turn_stands(const turn_t *t) {
    int same;

    nt_ob_lock();
    same = t->p->gen == t->gen;
    nt_ob_unlock();
    return same;
}

static void turn_give(const turn_t *t) {
    nt_ob_lock();
    if (t->p->gen == t->gen) {
        if (t->write) {
            t->p->writing[t->r] = 0;
            t->p->messages[t->r] += t->taken;
        } else {
            t->p->reading[t->r] = 0;
            t->p->left[t->r] = t->left;
            t->p->messages[t->r] -= t->taken < t->p->messages[t->r] ? t->taken : t->p->messages[t->r];
        }
    }
    nt_ob_unlock();
    vibeos_pipe_release_end(t->slot, t->write);
    ks_wake_waiters();
}

/* What a ring with nothing in it, or no room, means for this turn: SUCCESS to
 * look again. */
static uint32_t turn_wait(const turn_t *t, vibeos_pipe_status_t ps) {
    if (ps == VIBEOS_PIPE_EOF || ps == VIBEOS_PIPE_NO_READER || !turn_stands(t)) {
        return !turn_stands(t) ? VIBEOS_STATUS_PIPE_DISCONNECTED
             : t->write ? VIBEOS_STATUS_PIPE_CLOSING : VIBEOS_STATUS_PIPE_BROKEN;
    }
    return pipe_pause();
}

static uint32_t turn_read(turn_t *t, uint64_t buf, uint32_t len, uint32_t *moved) {
    uint8_t b[NT_PIPE_STEP];

    for (;;) {
        vibeos_pipe_status_t ps = VIBEOS_PIPE_OK;
        uint32_t want = len - *moved, st;
        long n;

        if (t->message && t->left < 0) {
            uint32_t size = 0;

            if (*moved != 0u && *moved == len) {
                return VIBEOS_STATUS_SUCCESS;
            }
            n = vibeos_pipe_read(t->slot, &size, sizeof(size), kcopy, &ps);
            if (n == (long)sizeof(size)) {
                t->left = size;
                t->taken++;
            }
        } else {
            want = want > sizeof(b) ? (uint32_t)sizeof(b) : want;
            if (t->message && (int64_t)want > t->left) {
                want = (uint32_t)t->left;
            }
            n = want ? vibeos_pipe_read(t->slot, b, want, kcopy, &ps) : 0;
            if (n > 0) {
                if (t->message) {
                    t->left -= n;
                }
                if (nt_copy_out(buf + *moved, b, (uint64_t)n) != 0) {
                    return VIBEOS_STATUS_ACCESS_VIOLATION;
                }
                *moved += (uint32_t)n;
            }
        }
        if (t->message && t->left == 0) {
            t->left = -1;   /* the message is over: so is a read that stops at one */
            if (t->stop) {
                return VIBEOS_STATUS_SUCCESS;
            }
            continue;
        }
        if (*moved == len && (!t->message || t->left >= 0)) {
            return t->stop ? VIBEOS_STATUS_BUFFER_OVERFLOW : VIBEOS_STATUS_SUCCESS;
        }
        if (n > 0) {
            continue;
        }
        /* Nothing more there. In the middle of a message the rest is on its
         * way; otherwise what was read is the answer. */
        if (*moved != 0u && !(t->message && t->left > 0)) {
            return VIBEOS_STATUS_SUCCESS;
        }
        if (t->nowait && ps == VIBEOS_PIPE_EMPTY && turn_stands(t) && !(t->message && t->left > 0)) {
            return VIBEOS_STATUS_PIPE_EMPTY;
        }
        if ((st = turn_wait(t, ps)) != VIBEOS_STATUS_SUCCESS) {
            return *moved != 0u ? VIBEOS_STATUS_SUCCESS : st;
        }
    }
}

static uint32_t turn_write(turn_t *t, uint64_t buf, uint32_t len, uint32_t *moved) {
    uint8_t b[NT_PIPE_STEP];
    uint32_t have = 0, at = 0, st;
    int begun = !t->message;

    /* A message that does not fit is not begun by a caller that will not wait. */
    if (t->message && t->nowait &&
        (uint64_t)vibeos_pipe_room(t->slot) < (uint64_t)len + sizeof(len)) {
        return VIBEOS_STATUS_SUCCESS;
    }
    while (!begun || *moved < len) {
        vibeos_pipe_status_t ps = VIBEOS_PIPE_OK;
        long n;

        if (!begun) {
            n = vibeos_pipe_write(t->slot, &len, sizeof(len), kcopy, &ps);
            if (n > 0) {
                begun = 1;   /* so few bytes go in whole or not at all */
                t->taken = 1u;
            }
        } else {
            if (at == have) {
                have = len - *moved > sizeof(b) ? (uint32_t)sizeof(b) : len - *moved;
                at = 0;
                if (nt_copy_in(b, buf + *moved, have) != 0) {
                    return VIBEOS_STATUS_ACCESS_VIOLATION;
                }
            }
            n = vibeos_pipe_write(t->slot, b + at, have - at, kcopy, &ps);
            if (n > 0) {
                at += (uint32_t)n;
                *moved += (uint32_t)n;
            }
        }
        if (n > 0) {
            ks_wake_waiters();
            continue;
        }
        if (t->nowait && ps == VIBEOS_PIPE_FULL && turn_stands(t) && !t->message) {
            return VIBEOS_STATUS_SUCCESS;   /* as much as went in, which may be none */
        }
        if ((st = turn_wait(t, ps)) != VIBEOS_STATUS_SUCCESS) {
            return st;
        }
    }
    return VIBEOS_STATUS_SUCCESS;
}

static void pipe_disconnect(nt_pipe_t *p, uint32_t gen);

uint32_t nt_pipe_rw(vibeos_file_t *f, int write, uint64_t buf, uint32_t len, uint32_t *moved) {
    turn_t t;
    uint32_t st;

    *moved = 0;
    st = turn_take(f, write, &t);
    if (st != VIBEOS_STATUS_SUCCESS) {
        return st;
    }
    st = write ? turn_write(&t, buf, len, moved) : turn_read(&t, buf, len, moved);
    /* A message cut short would make the next one's bytes its own. */
    if (write && t.message && t.taken != 0u && *moved < len) {
        pipe_disconnect(t.p, t.gen);
    }
    turn_give(&t);
    return st;
}

/* ---- an end as a file, for whoever inherits one ------------------------------------ */

static long pipe_errno(uint32_t st, uint32_t moved, int write) {
    if (moved != 0u || st == VIBEOS_STATUS_SUCCESS || st == VIBEOS_STATUS_BUFFER_OVERFLOW) {
        return (long)moved;
    }
    return st == VIBEOS_STATUS_PIPE_BROKEN && !write ? 0
         : st == VIBEOS_STATUS_PIPE_EMPTY ? -VIBEOS_EAGAIN
         : st == VIBEOS_STATUS_ACCESS_VIOLATION ? -VIBEOS_EFAULT
         : st == VIBEOS_STATUS_USER_APC ? -VIBEOS_RESTART_CALL : -VIBEOS_EPIPE;
}

static long pipe_read(vibeos_file_t *f, uint64_t buf, uint64_t len) {
    uint32_t moved, st = nt_pipe_rw(f, 0, buf, len > 0x7FFFFFFFu ? 0x7FFFFFFFu : (uint32_t)len, &moved);

    return pipe_errno(st, moved, 0);
}

static long pipe_write(vibeos_file_t *f, uint64_t buf, uint64_t len) {
    uint32_t moved, st = nt_pipe_rw(f, 1, buf, len > 0x7FFFFFFFu ? 0x7FFFFFFFu : (uint32_t)len, &moved);

    return pipe_errno(st, moved, 1);
}

static int pipe_stat(vibeos_file_t *f, vibeos_file_stat_t *out) {
    out->mode = VIBEOS_S_IFIFO | 0600u;
    out->size = 0;
    out->ino = 0x20000u + (uint64_t)(uint32_t)f->pipe;
    return 0;
}

/* What each direction holds and may take: under the lock. The lengths in front
 * of messages are nobody's data. */
static uint32_t ring_holds(const nt_pipe_t *p, int r) {
    uint32_t n = p->ring[r] >= 0 ? vibeos_pipe_pending(p->ring[r]) : 0u;
    uint32_t lengths = 4u * p->messages[r];

    return n > lengths ? n - lengths : 0u;
}

static uint32_t pipe_ready(vibeos_file_t *f) {
    uint32_t r = 0;
    nt_pipe_t *p;
    int side;

    nt_ob_lock();
    p = pipe_of(f, &side);
    if (!p || p->state == VIBEOS_NT_PIPE_DISCONNECTED) {
        r = VIBEOS_READY_IN | VIBEOS_READY_HUP;
    } else if (p->state != VIBEOS_NT_PIPE_LISTENING) {
        if (p->ring[side] >= 0 && vibeos_pipe_pending(p->ring[side]) != 0u) {
            r |= VIBEOS_READY_IN;
        }
        if (p->ring[!side] >= 0 && vibeos_pipe_room(p->ring[!side]) != 0u) {
            r |= VIBEOS_READY_OUT;
        }
        if (!p->end[!side]) {
            r |= VIBEOS_READY_IN | VIBEOS_READY_HUP;
        }
    }
    nt_ob_unlock();
    return r;
}

static void pipe_release(vibeos_file_t *f) {
    int side, slot[2] = { -1, -1 };
    nt_pipe_t *p;

    nt_ob_lock();
    p = pipe_of(f, &side);
    if (p) {
        ends_take(p, side, slot);
        p->end[side] = 0;
        if (!p->end[!side]) {
            pipe_unconnected(p, 0u);
        } else {
            p->state = VIBEOS_NT_PIPE_CLOSING;   /* the other end may still read what is there */
        }
    }
    f->pipe = -1;
    nt_ob_unlock();
    ends_give(slot);
    ks_wake_waiters();
}

const vibeos_file_ops_t g_nt_pipe_ops = {
    .name = "nt-pipe",
    .read = pipe_read,
    .write = pipe_write,
    .stat = pipe_stat,
    .release = pipe_release,
    .ready = pipe_ready,
};

/* ---- making and opening ------------------------------------------------------------- */

/* A handle to `f`, whose reference goes with it, and the status block. */
static long pipe_handle(vibeos_file_t *f, uint32_t access, uint32_t attributes, uint64_t out,
                        uint64_t iosb_u, uint32_t info) {
    vibeos_nt_iosb_t iosb;
    uint64_t h;
    uint32_t st = nt_handle_install(f, access, attributes, &h);

    if (st != VIBEOS_STATUS_SUCCESS) {
        return NT_STATUS(st);
    }
    iosb.status = VIBEOS_STATUS_SUCCESS;
    iosb.information = info;
    if (nt_copy_out(out, &h, sizeof(h)) != 0 || nt_copy_out(iosb_u, &iosb, sizeof(iosb)) != 0) {
        (void)nt_close_handle(h);
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    return NT_STATUS(VIBEOS_STATUS_SUCCESS);
}

/* A new instance for `f`, which `want` describes: a status, and whether the
 * name was there. */
static uint32_t pipe_claim(vibeos_file_t *f, const nt_pipe_t *want, uint32_t disposition, uint32_t *info) {
    uint32_t i, mine = 0, users = 0, same = 0, st = VIBEOS_STATUS_SUCCESS;
    nt_pipe_t *free_one = 0;
    const nt_pipe_t *first = 0;

    nt_ob_lock();
    for (i = 0; i < NT_PIPE_MAX; i++) {
        nt_pipe_t *p = &g_pipe[i];

        if (p->state == 0u) {
            free_one = free_one ? free_one : p;
            continue;
        }
        mine += p->tgid == want->tgid;
        users += p->uid == want->uid;
        if (same_name(p, want->name, want->len)) {
            first = first ? first : p;
            same += p->end[SERVER] != 0;
        }
    }
    if (first && first->uid != want->uid && want->uid != 0u) {
        st = VIBEOS_STATUS_ACCESS_DENIED;   /* another user's name: not one to serve under */
    } else if (first && same >= first->max) {
        st = VIBEOS_STATUS_INSTANCE_NOT_AVAILABLE;
    } else if (first && (disposition == 2u || first->share != want->share || first->message != want->message)) {
        st = VIBEOS_STATUS_ACCESS_DENIED;
    } else if (!first && disposition == 1u) {
        st = VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND;
    } else if (!free_one || mine >= NT_PIPE_PER_PROCESS || (want->uid != 0u && users >= NT_PIPE_PER_USER)) {
        st = VIBEOS_STATUS_INSUFFICIENT_RESOURCES;
    } else {
        uint32_t gen = free_one->gen;

        (void)kcopy(free_one, want, sizeof(*want));
        free_one->gen = gen;
        free_one->max = first ? first->max : want->max;
        free_one->end[SERVER] = f;
        pipe_unconnected(free_one, VIBEOS_NT_PIPE_LISTENING);
        f->pipe = (int)(free_one - g_pipe);
        f->pipe_write = SERVER;
        *info = first ? 1u : 2u;   /* FILE_OPENED, FILE_CREATED */
    }
    nt_ob_unlock();
    return st;
}

/* NtCreateNamedPipeFile(FileHandle, DesiredAccess, ObjectAttributes,
 * IoStatusBlock, ShareAccess, CreateDisposition, CreateOptions, NamedPipeType,
 * ReadMode, CompletionMode, MaximumInstances, InboundQuota, OutboundQuota,
 * DefaultTimeout). The share access is the pipe's direction: what a client may
 * do with its end. */
static long nt_create_named_pipe(const vibeos_call_t *c) {
    nt_name_t name;
    nt_pipe_t want = { 0 };
    vibeos_cred_t who;
    vibeos_file_t *f;
    uint32_t attributes = 0, st, at, i, info = 0;
    uint32_t disposition = (uint32_t)c->a[5], type = (uint32_t)c->a[7], mode = (uint32_t)c->a[8];
    int me = ks_current();

    want.share = (uint32_t)c->a[4];
    want.max = (uint32_t)c->a[10];
    if (want.share == 0u || (want.share & ~3u) != 0u || disposition < 1u || disposition > 3u || type > 1u ||
        mode > type || (uint32_t)c->a[9] > 1u || want.max == 0u) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER);
    }
    want.wait = -NT_PIPE_DEFAULT_WAIT;
    if (c->a[13] != 0u && nt_copy_in(&want.wait, c->a[13], sizeof(want.wait)) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    st = nt_read_attributes(c->a[2], &name, &attributes);
    at = st == VIBEOS_STATUS_SUCCESS ? nt_pipe_name(&name) : 0u;
    if (st != VIBEOS_STATUS_SUCCESS || at == 0u || at == name.len) {
        return NT_STATUS(st != VIBEOS_STATUS_SUCCESS ? st : VIBEOS_STATUS_OBJECT_NAME_INVALID);
    }
    for (i = at; i < name.len; i++) {
        want.name[want.len++] = name.chars[i];
    }
    nt_cred(&who);
    want.tgid = me >= 0 ? ks_id(me)->tgid : 0u;
    want.uid = who.euid;
    want.charge = who.uid;
    want.message = type;
    want.mode[SERVER] = mode;
    want.nowait[SERVER] = (uint32_t)c->a[9];
    want.quota[0] = (uint32_t)c->a[11];
    want.quota[1] = (uint32_t)c->a[12];
    f = vibeos_file_alloc(&g_nt_pipe_ops, VIBEOS_O_RDWR);
    if (!f) {
        return NT_STATUS(VIBEOS_STATUS_INSUFFICIENT_RESOURCES);
    }
    st = pipe_claim(f, &want, disposition, &info);
    if (st != VIBEOS_STATUS_SUCCESS) {
        vibeos_file_put(f);
        return NT_STATUS(st);
    }
    return pipe_handle(f, nt_map_access_with(nt_file_nt_type(), (uint32_t)c->a[1]), attributes, c->a[0], c->a[3], info);
}

/* A client's end of a listening instance of the pipe at `at` in `name` - or,
 * with nothing there, a handle to the pipes' directory, which WaitNamedPipe
 * asks its question through. `access` is what the handle will grant. */
long nt_pipe_open(const nt_name_t *name, uint32_t at, uint32_t access, uint32_t attributes,
                  uint32_t disposition, uint64_t out, uint64_t iosb_u) {
    vibeos_cred_t who;
    vibeos_file_t *f;

    if (disposition != 1u && disposition != 3u) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER);   /* a client opens; it makes nothing */
    }
    nt_cred(&who);
    f = vibeos_file_alloc(&g_nt_pipe_ops, VIBEOS_O_RDWR);
    if (!f) {
        return NT_STATUS(VIBEOS_STATUS_INSUFFICIENT_RESOURCES);
    }
    while (at < name->len) {
        uint32_t i, st = VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND, share = 0, tgid = 0, charge = 0, gen = 0;
        int ring[2] = { -1, -1 }, r, done;
        nt_pipe_t *p = 0;

        nt_ob_lock();
        for (i = 0; i < NT_PIPE_MAX && !p; i++) {
            if (!same_name(&g_pipe[i], &name->chars[at], name->len - at)) {
                continue;
            }
            /* Whose it is, until pipes carry descriptors (#170): its own user's
             * and root's. */
            if (who.euid != 0u && g_pipe[i].uid != who.euid) {
                st = VIBEOS_STATUS_ACCESS_DENIED;
                break;
            }
            st = VIBEOS_STATUS_PIPE_NOT_AVAILABLE;
            if (g_pipe[i].state == VIBEOS_NT_PIPE_LISTENING) {
                p = &g_pipe[i];
                share = p->share;
                tgid = p->tgid;
                charge = p->charge;
                gen = p->gen;
            }
        }
        nt_ob_unlock();
        if (p && (((access & 1u) && !(share & 1u)) || ((access & 2u) && !(share & 2u)))) {
            st = VIBEOS_STATUS_ACCESS_DENIED;   /* the pipe does not go that way */
            p = 0;
        }
        if (!p) {
            vibeos_file_put(f);
            return NT_STATUS(st);
        }
        /* What a client may write the server reads. */
        for (r = 0; r < 2; r++) {
            if (share & (r == SERVER ? 2u : 1u)) {
                ring[r] = vibeos_pipe_create_as(tgid, charge);
            }
        }
        done = 0;
        if ((ring[0] >= 0 || !(share & 2u)) && (ring[1] >= 0 || !(share & 1u))) {
            nt_ob_lock();
            if (p->gen == gen && p->state == VIBEOS_NT_PIPE_LISTENING) {
                p->state = VIBEOS_NT_PIPE_CONNECTED;
                p->ring[0] = ring[0];
                p->ring[1] = ring[1];
                p->mode[CLIENT] = 0;
                p->nowait[CLIENT] = 0;
                p->end[CLIENT] = f;
                f->pipe = (int)(p - g_pipe);
                f->pipe_write = CLIENT;
                done = 1;
            }
            nt_ob_unlock();
        } else {
            done = -1;
        }
        if (done == 1) {
            ks_wake_waiters();
            break;
        }
        for (r = 0; r < 2; r++) {
            if (ring[r] >= 0) {
                vibeos_pipe_abandon(ring[r]);
            }
        }
        if (done < 0) {
            vibeos_file_put(f);
            return NT_STATUS(VIBEOS_STATUS_INSUFFICIENT_RESOURCES);
        }
        /* Somebody else's by now: another instance may be listening. */
    }
    return pipe_handle(f, access, attributes, out, iosb_u, 1u);
}

/* ---- what else a pipe is asked ------------------------------------------------------ */

/* The client is let go, whatever it had not read is lost, and what its handle
 * does from now on says so. Only the connection of `gen`. */
static void pipe_disconnect(nt_pipe_t *p, uint32_t gen) {
    int server[2] = { -1, -1 }, client[2] = { -1, -1 };

    nt_ob_lock();
    if (p->gen == gen && (p->state == VIBEOS_NT_PIPE_CONNECTED || p->state == VIBEOS_NT_PIPE_CLOSING)) {
        if (p->end[SERVER]) {
            ends_take(p, SERVER, server);
        }
        if (p->end[CLIENT]) {
            ends_take(p, CLIENT, client);
        }
        p->end[CLIENT] = 0;
        pipe_unconnected(p, p->end[SERVER] ? VIBEOS_NT_PIPE_DISCONNECTED : 0u);
    }
    nt_ob_unlock();
    ends_give(server);
    ends_give(client);
    ks_wake_waiters();
}

/* FSCTL_PIPE_DISCONNECT. */
static uint32_t pipe_let_go(vibeos_file_t *f) {
    uint32_t st = VIBEOS_STATUS_ILLEGAL_FUNCTION, gen = 0;
    nt_pipe_t *p;
    int side;

    nt_ob_lock();
    p = pipe_of(f, &side);
    if (p && side == SERVER) {
        gen = p->gen;
        st = p->state == VIBEOS_NT_PIPE_LISTENING ? VIBEOS_STATUS_PIPE_LISTENING
           : p->state == VIBEOS_NT_PIPE_DISCONNECTED ? VIBEOS_STATUS_PIPE_DISCONNECTED : VIBEOS_STATUS_SUCCESS;
    }
    nt_ob_unlock();
    if (st == VIBEOS_STATUS_SUCCESS) {
        pipe_disconnect(p, gen);
    }
    return st;
}

/* FSCTL_PIPE_LISTEN: until a client is there. One that came before the call is
 * PIPE_CONNECTED, and one that came and went PIPE_CLOSING. */
static uint32_t pipe_listen(vibeos_file_t *f) {
    int waited = 0;

    for (;;) {
        uint32_t st = VIBEOS_STATUS_ILLEGAL_FUNCTION;
        nt_pipe_t *p;
        int side;

        nt_ob_lock();
        p = pipe_of(f, &side);
        if (p && side == SERVER) {
            if (p->state == VIBEOS_NT_PIPE_DISCONNECTED && !waited) {
                p->state = VIBEOS_NT_PIPE_LISTENING;
            }
            st = p->state == VIBEOS_NT_PIPE_LISTENING
                     ? (p->nowait[SERVER] ? VIBEOS_STATUS_PIPE_LISTENING : VIBEOS_STATUS_PENDING)
               : p->state == VIBEOS_NT_PIPE_DISCONNECTED ? VIBEOS_STATUS_PIPE_DISCONNECTED
               : waited ? VIBEOS_STATUS_SUCCESS
               : p->state == VIBEOS_NT_PIPE_CONNECTED ? VIBEOS_STATUS_PIPE_CONNECTED : VIBEOS_STATUS_PIPE_CLOSING;
        }
        nt_ob_unlock();
        if (st != VIBEOS_STATUS_PENDING) {
            return st;
        }
        waited = 1;
        if ((st = pipe_pause()) != VIBEOS_STATUS_SUCCESS) {
            return st;
        }
    }
}

/* FSCTL_PIPE_WAIT, by any handle to the pipes' directory: until an instance of
 * the pipe its input names listens. */
static uint32_t pipe_wait(uint64_t in, uint32_t in_len) {
    struct {
        int64_t timeout;
        uint32_t bytes;
        uint8_t given;
        uint8_t pad;
        uint16_t first;
    } w;
    uint16_t name[NT_NAME_MAX];
    uint64_t deadline = 0;
    int timed = 0;

    if (in_len < VIBEOS_NT_PIPE_WAIT_NAME || nt_copy_in(&w, in, VIBEOS_NT_PIPE_WAIT_NAME) != 0) {
        return VIBEOS_STATUS_INVALID_PARAMETER;
    }
    if (w.bytes > in_len - VIBEOS_NT_PIPE_WAIT_NAME || (w.bytes & 1u) != 0u || w.bytes > sizeof(name)) {
        return VIBEOS_STATUS_INVALID_PARAMETER;
    }
    if (nt_copy_in(name, in + VIBEOS_NT_PIPE_WAIT_NAME, w.bytes) != 0) {
        return VIBEOS_STATUS_ACCESS_VIOLATION;
    }
    for (;;) {
        uint32_t i, there = 0, st;
        int64_t t = w.timeout;

        nt_ob_lock();
        for (i = 0; i < NT_PIPE_MAX && there < 2u; i++) {
            if (same_name(&g_pipe[i], name, w.bytes / 2u)) {
                there = g_pipe[i].state == VIBEOS_NT_PIPE_LISTENING ? 2u : 1u;
                t = w.given ? t : g_pipe[i].wait;
            }
        }
        nt_ob_unlock();
        if (there != 1u) {
            return there ? VIBEOS_STATUS_SUCCESS : VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND;
        }
        if (!timed) {
            timed = 1;
            deadline = t == INT64_MIN ? ~0ull : nt_wait_deadline(t);
        }
        if (ks_ticks() >= deadline) {
            return VIBEOS_STATUS_IO_TIMEOUT;
        }
        if ((st = pipe_pause()) != VIBEOS_STATUS_SUCCESS) {
            return st;
        }
    }
}

static void put32(uint8_t *b, uint32_t at, uint32_t v) {
    uint32_t i;

    for (i = 0; i < 4u; i++) {
        b[at + i] = (uint8_t)(v >> (8u * i));
    }
}

/* FSCTL_PIPE_PEEK: the state, what is there to read, how many messages and how
 * long the next, then the bytes themselves, left where they are. */
static uint32_t pipe_peek(vibeos_file_t *f, uint64_t out, uint32_t out_len, uint32_t *moved) {
    uint8_t b[NT_PIPE_STEP];
    uint32_t st, holds, next = 0, skip = 0, got = 0, room;
    vibeos_pipe_status_t ps = VIBEOS_PIPE_OK;
    turn_t t;

    if (out_len < VIBEOS_NT_PIPE_PEEK_DATA) {
        return VIBEOS_STATUS_INFO_LENGTH_MISMATCH;
    }
    st = turn_take(f, 0, &t);   /* nobody else moves the front meanwhile */
    if (st != VIBEOS_STATUS_SUCCESS) {
        return st;
    }
    nt_ob_lock();
    holds = t.p->gen == t.gen ? ring_holds(t.p, t.r) : 0u;
    put32(b, 0, t.p->state);
    put32(b, 8, t.message ? t.p->messages[t.r] + (t.left > 0) : 0u);
    nt_ob_unlock();
    if (t.message) {
        if (t.left > 0) {
            next = (uint32_t)t.left;
        } else if (vibeos_pipe_peek(t.slot, 0, &next, sizeof(next), kcopy, &ps) == (long)sizeof(next)) {
            skip = (uint32_t)sizeof(next);
        }
    }
    put32(b, 4, holds);
    put32(b, 12, next);
    if (holds == 0u && skip == 0u && vibeos_pipe_writers(t.slot) == 0u) {
        st = VIBEOS_STATUS_PIPE_BROKEN;   /* and nothing more to come */
    } else if (nt_copy_out(out, b, VIBEOS_NT_PIPE_PEEK_DATA) != 0) {
        st = VIBEOS_STATUS_ACCESS_VIOLATION;
    }
    room = out_len - VIBEOS_NT_PIPE_PEEK_DATA;
    if (t.message && room > next) {
        room = next;   /* one message, as a read would give */
    }
    while (st == VIBEOS_STATUS_SUCCESS && got < room) {
        uint32_t want = room - got > sizeof(b) ? (uint32_t)sizeof(b) : room - got;
        long n = vibeos_pipe_peek(t.slot, (uint64_t)skip + got, b, want, kcopy, &ps);

        if (n <= 0) {
            break;
        }
        if (nt_copy_out(out + VIBEOS_NT_PIPE_PEEK_DATA + got, b, (uint64_t)n) != 0) {
            st = VIBEOS_STATUS_ACCESS_VIOLATION;
        }
        got += (uint32_t)n;
    }
    *moved = VIBEOS_NT_PIPE_PEEK_DATA + got;
    if (st == VIBEOS_STATUS_SUCCESS && (t.message ? got < next : got < holds)) {
        st = VIBEOS_STATUS_BUFFER_OVERFLOW;   /* there is more than was asked to see */
    }
    turn_give(&t);
    return st;
}

/* FilePipeInformation (how this end reads, whether it waits) and
 * FilePipeLocalInformation (the pipe and its instance) into `b`; the size, or
 * 0 for a handle that is no pipe's end. */
uint32_t nt_pipe_query(const vibeos_file_t *f, uint32_t cls, uint8_t *b) {
    uint32_t i, same = 0;
    nt_pipe_t *p;
    int side;

    if (!nt_pipe_is(f)) {
        return 0;
    }
    nt_ob_lock();
    p = pipe_of(f, &side);
    if (p && cls == VIBEOS_NT_FILE_PIPE) {
        put32(b, 0, p->mode[side]);
        put32(b, 4, p->nowait[side]);
    } else if (p) {
        for (i = 0; i < NT_PIPE_MAX; i++) {
            same += same_name(&g_pipe[i], p->name, p->len) && g_pipe[i].end[SERVER];
        }
        put32(b, 0, p->message);
        put32(b, 4, p->share == 3u ? 2u : p->share == 2u ? 0u : 1u);   /* both ways, inbound, outbound */
        put32(b, 8, p->max);
        put32(b, 12, same);
        put32(b, 16, p->quota[0]);
        put32(b, 20, ring_holds(p, side));
        put32(b, 24, p->quota[1]);
        put32(b, 28, p->ring[!side] >= 0 ? vibeos_pipe_room(p->ring[!side]) : p->quota[!side]);
        put32(b, 32, p->state);
        put32(b, 36, side == SERVER ? 1u : 0u);
    }
    nt_ob_unlock();
    return !p ? 0u : cls == VIBEOS_NT_FILE_PIPE ? 8u : 40u;
}

/* FilePipeInformation, set. */
uint32_t nt_pipe_set(vibeos_file_t *f, uint32_t mode, uint32_t nowait) {
    uint32_t st = VIBEOS_STATUS_SUCCESS;
    nt_pipe_t *p;
    int side;

    if (!nt_pipe_is(f) || mode > 1u || nowait > 1u) {
        return VIBEOS_STATUS_INVALID_PARAMETER;
    }
    nt_ob_lock();
    p = pipe_of(f, &side);
    if (!p) {
        st = VIBEOS_STATUS_PIPE_DISCONNECTED;
    } else if (mode && !p->message) {
        st = VIBEOS_STATUS_INVALID_PARAMETER;   /* there are no messages in it to stop at */
    } else {
        p->mode[side] = mode;
        p->nowait[side] = nowait;
    }
    nt_ob_unlock();
    return st;
}

/* NtFsControlFile(FileHandle, Event, ApcRoutine, ApcContext, IoStatusBlock,
 * FsControlCode, InputBuffer, InputBufferLength, OutputBuffer,
 * OutputBufferLength): the pipes' own. A code of a disk's file system is
 * refused, as by one that does not have it. */
static long nt_fs_control_file(uint64_t file, uint64_t event, uint64_t apc, uint64_t iosb_u, uint32_t code,
                               uint64_t in, uint32_t in_len, uint64_t out, uint32_t out_len) {
    vibeos_nt_iosb_t iosb;
    vibeos_file_t *f;
    uint32_t moved = 0, st = nt_handle_ref(file, 0, 0u, &f, 0);

    if (st != VIBEOS_STATUS_SUCCESS) {
        return NT_STATUS(st);
    }
    if (apc != 0u) {
        st = VIBEOS_STATUS_NOT_IMPLEMENTED;
    } else if (event != 0u) {
        st = nt_io_event(event, 0);
    }
    if (st != VIBEOS_STATUS_SUCCESS) {
        vibeos_file_put(f);
        return NT_STATUS(st);
    }
    if (!nt_pipe_is(f)) {
        st = VIBEOS_STATUS_INVALID_DEVICE_REQUEST;
    } else {
        switch (code) {
            case VIBEOS_FSCTL_PIPE_LISTEN: st = pipe_listen(f); break;
            case VIBEOS_FSCTL_PIPE_DISCONNECT: st = pipe_let_go(f); break;
            case VIBEOS_FSCTL_PIPE_WAIT: st = pipe_wait(in, in_len); break;
            case VIBEOS_FSCTL_PIPE_PEEK: st = pipe_peek(f, out, out_len, &moved); break;
            default: st = VIBEOS_STATUS_INVALID_DEVICE_REQUEST; break;
        }
    }
    vibeos_file_put(f);
    iosb.status = st;
    iosb.information = moved;
    if (nt_copy_out(iosb_u, &iosb, sizeof(iosb)) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    if (event != 0u) {
        (void)nt_io_event(event, 1);
    }
    return NT_STATUS(st);
}

#define NT_PIPE_SERVICES(X) \
    X(VIBEOS_NT_NR_NtCreateNamedPipeFile, NtCreateNamedPipeFile, PIPE2, PTRS(OUT(0, 8), OUT(3, 16)), \
      nt_create_named_pipe(c)) \
    X(VIBEOS_NT_NR_NtFsControlFile, NtFsControlFile, IOCTL, PTRS(OUT(4, 16)), \
      nt_fs_control_file(ARG(0), ARG(1), ARG(2), ARG(4), (uint32_t)ARG(5), ARG(6), (uint32_t)ARG(7), ARG(8), \
                         (uint32_t)ARG(9)))

NT_DEFINE_SERVICES(pipe, NT_PIPE_SERVICES)
