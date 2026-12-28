/* SPDX-License-Identifier: GPL-3.0-or-later */
/* NT personality: mailslots (WO-054).
 *
 * A mailslot is a name one process reads messages from and any number of
 * others write them to. The messages are in one of the kernel's own pipes
 * (kernel/ipc/pipe.c), each with its length in front, as a pipe of messages
 * has them (pipe.c); what is there is told by the slot's own count and next
 * length, moved when a message is whole, so nobody sees half of one.
 *
 * A write does not wait for room: a mailslot with none refuses it. A read
 * waits as long as the slot's maker said, and takes one message whole or, when
 * the buffer is too small for it, none. It is over when its call returns,
 * overlapped or not (WO-113).
 *
 * The slot goes when its reader's end does; writers left behind keep the
 * table's entry and nothing else, and their writes are refused. */

#include "nt_internal.h"
#include "vibeos/pipe.h"

#define NT_SLOT_MAX 32u
#define NT_SLOT_PER_PROCESS 16u
#define NT_SLOT_PER_USER 24u
#define NT_SLOT_STEP 1024u   /* copied at once, through the kernel's stack */

enum { SERVER = 0, CLIENT = 1 };

typedef struct {
    uint32_t used;
    uint32_t tgid, uid;      /* its maker, for the shares            */
    vibeos_file_t *server;   /* no reference: its release clears it  */
    uint32_t clients;
    int ring;                /* -1 once the server has gone          */
    uint32_t reading, writing;
    uint32_t messages, next; /* whole ones, and the first's length   */
    uint32_t max, quota;
    int64_t wait;            /* a read's, in NT's units              */
    uint32_t len;
    uint16_t name[NT_NAME_MAX];
} nt_slot_t;

/* quota: NT_SLOT_PER_PROCESS slots a process and NT_SLOT_PER_USER a user but
 * root, enforced in slot_claim; given back when every end is closed
 * (slot_release). */
static nt_slot_t g_slot[NT_SLOT_MAX];   /* under the object lock */

extern const vibeos_file_ops_t g_nt_slot_ops;

void nt_slot_reset(void) {
    uint32_t i;

    for (i = 0; i < NT_SLOT_MAX; i++) {
        g_slot[i].used = 0;
    }
}

int nt_slot_is(const vibeos_file_t *f) { return f->ops == &g_nt_slot_ops; }

uint32_t nt_slot_name(const nt_name_t *n) {
    static const char *const at[2] = { "\\??\\MAILSLOT", "\\DEVICE\\MAILSLOT" };

    return nt_device_name(n, at);
}

/* Under the lock: the slot of that name somebody reads, or null. */
static nt_slot_t *slot_named(const uint16_t *chars, uint32_t len) {
    uint32_t i, k;

    for (i = 0; i < NT_SLOT_MAX; i++) {
        nt_slot_t *s = &g_slot[i];

        if (!s->used || !s->server || s->len != len) {
            continue;
        }
        for (k = 0; k < len && nt_device_up(s->name[k]) == nt_device_up(chars[k]); k++) {
        }
        if (k == len) {
            return s;
        }
    }
    return 0;
}

static nt_slot_t *slot_of(const vibeos_file_t *f) {
    return f->pipe >= 0 && f->pipe < (int)NT_SLOT_MAX ? &g_slot[f->pipe] : 0;
}

static int kcopy(void *dst, const void *src, uint64_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;

    while (n-- != 0u) {
        *d++ = *s++;
    }
    return 0;
}

/* ---- reading and writing ------------------------------------------------------------ */

static uint32_t slot_pause(void) {
    int me = ks_current();

    if (me >= 0 && nt_signal_ends_wait(me)) {
        return VIBEOS_STATUS_USER_APC;
    }
    nt_wait_tick();
    return VIBEOS_STATUS_SUCCESS;
}

/* The one message there is, once this caller alone is reading: its ring, held,
 * and its length. */
static uint32_t read_claim(nt_slot_t *s, uint32_t len, int *ring, uint32_t *size) {
    uint64_t deadline = 0;
    int timed = 0;

    for (;;) {
        uint32_t st = VIBEOS_STATUS_PENDING;

        nt_ob_lock();
        if (!timed) {
            timed = 1;
            deadline = s->wait == -1 ? ~0ull : nt_wait_deadline(s->wait);
        }
        if (!s->reading && s->messages != 0u) {
            *size = s->next;
            st = s->next > len ? VIBEOS_STATUS_BUFFER_TOO_SMALL : VIBEOS_STATUS_SUCCESS;
        }
        if (st == VIBEOS_STATUS_SUCCESS) {
            s->reading = 1u;
            *ring = s->ring;
            vibeos_pipe_add_end(*ring, 0);
        }
        nt_ob_unlock();
        if (st != VIBEOS_STATUS_PENDING) {
            return st;
        }
        if (ks_ticks() >= deadline) {
            return VIBEOS_STATUS_IO_TIMEOUT;
        }
        if ((st = slot_pause()) != VIBEOS_STATUS_SUCCESS) {
            return st;
        }
    }
}

static uint32_t slot_read(nt_slot_t *s, uint64_t buf, uint32_t len, uint32_t *moved) {
    vibeos_pipe_status_t ps;
    uint32_t size = 0, head, at = 0, st;
    uint8_t b[NT_SLOT_STEP];
    int ring = -1;

    st = read_claim(s, len, &ring, &size);
    if (st != VIBEOS_STATUS_SUCCESS) {
        return st;
    }
    (void)vibeos_pipe_read(ring, &head, sizeof(head), kcopy, &ps);
    while (at < size) {
        uint32_t want = size - at > sizeof(b) ? (uint32_t)sizeof(b) : size - at;
        long n = vibeos_pipe_read(ring, b, want, kcopy, &ps);

        if (n <= 0) {
            break;   /* a whole message is there: it cannot be */
        }
        /* One the caller's memory went away under is taken all the same, or
         * the next would begin in the middle of it. */
        if (st == VIBEOS_STATUS_SUCCESS && nt_copy_out(buf + at, b, (uint64_t)n) != 0) {
            st = VIBEOS_STATUS_ACCESS_VIOLATION;
        }
        at += (uint32_t)n;
    }
    nt_ob_lock();
    s->reading = 0;
    s->messages--;
    if (s->messages != 0u) {
        (void)vibeos_pipe_peek(ring, 0, &s->next, sizeof(s->next), kcopy, &ps);
    }
    nt_ob_unlock();
    vibeos_pipe_release_end(ring, 0);
    ks_wake_waiters();
    *moved = st == VIBEOS_STATUS_SUCCESS ? at : 0u;
    return st;
}

static uint32_t slot_write(nt_slot_t *s, uint64_t buf, uint32_t len, uint32_t *moved) {
    vibeos_pipe_status_t ps;
    uint32_t at = 0, st;
    uint8_t b[NT_SLOT_STEP];
    int ring = -1;

    do {
        st = VIBEOS_STATUS_SUCCESS;
        nt_ob_lock();
        if (s->ring < 0) {
            st = VIBEOS_STATUS_FILE_CLOSED;
        } else if (s->max != 0u && len > s->max) {
            st = VIBEOS_STATUS_INVALID_PARAMETER;
        } else if (s->writing) {
            st = VIBEOS_STATUS_PENDING;
        } else if ((uint64_t)vibeos_pipe_room(s->ring) < (uint64_t)len + sizeof(len)) {
            st = VIBEOS_STATUS_INSUFFICIENT_RESOURCES;
        } else {
            s->writing = 1u;
            ring = s->ring;
            vibeos_pipe_add_end(ring, 1);
        }
        nt_ob_unlock();
        if (st == VIBEOS_STATUS_PENDING && (st = slot_pause()) == VIBEOS_STATUS_SUCCESS) {
            st = VIBEOS_STATUS_PENDING;
        }
    } while (st == VIBEOS_STATUS_PENDING);
    if (st != VIBEOS_STATUS_SUCCESS) {
        return st;
    }
    /* Only this writer adds to the ring, so the room it saw stays. */
    (void)vibeos_pipe_write(ring, &len, sizeof(len), kcopy, &ps);
    while (at < len) {
        uint32_t i, want = len - at > sizeof(b) ? (uint32_t)sizeof(b) : len - at;

        /* A message begun has the length in front of it whatever happens to
         * the caller's memory: the rest of one that went away is zeros. */
        if (st == VIBEOS_STATUS_SUCCESS && nt_copy_in(b, buf + at, want) != 0) {
            st = VIBEOS_STATUS_ACCESS_VIOLATION;
        }
        for (i = 0; st != VIBEOS_STATUS_SUCCESS && i < want; i++) {
            b[i] = 0;
        }
        for (i = 0; i < want;) {
            long n = vibeos_pipe_write(ring, b + i, want - i, kcopy, &ps);

            if (n <= 0) {
                break;   /* its reader has gone, and the message with it */
            }
            i += (uint32_t)n;
        }
        at += want;
    }
    nt_ob_lock();
    s->writing = 0;
    if (s->ring >= 0) {
        s->next = s->messages == 0u ? len : s->next;
        s->messages++;
    }
    nt_ob_unlock();
    vibeos_pipe_release_end(ring, 1);
    ks_wake_waiters();
    *moved = st == VIBEOS_STATUS_SUCCESS ? len : 0u;
    return st;
}

uint32_t nt_slot_rw(vibeos_file_t *f, int write, uint64_t buf, uint32_t len, uint32_t *moved) {
    nt_slot_t *s = slot_of(f);

    *moved = 0;
    if (!s || write != (f->pipe_write == CLIENT)) {
        return VIBEOS_STATUS_INVALID_PARAMETER;   /* it goes one way */
    }
    if (len != 0u && !nt_user_ok(buf, len, !write)) {
        return VIBEOS_STATUS_ACCESS_VIOLATION;
    }
    return write ? slot_write(s, buf, len, moved) : slot_read(s, buf, len, moved);
}

/* ---- an end as a file ---------------------------------------------------------------- */

static long slot_errno(uint32_t st, uint32_t moved) {
    return st == VIBEOS_STATUS_SUCCESS ? (long)moved
         : st == VIBEOS_STATUS_IO_TIMEOUT || st == VIBEOS_STATUS_INSUFFICIENT_RESOURCES ? -VIBEOS_EAGAIN
         : st == VIBEOS_STATUS_ACCESS_VIOLATION ? -VIBEOS_EFAULT
         : st == VIBEOS_STATUS_FILE_CLOSED ? -VIBEOS_EPIPE
         : st == VIBEOS_STATUS_USER_APC ? -VIBEOS_RESTART_CALL : -VIBEOS_EINVAL;
}

static long slot_file_read(vibeos_file_t *f, uint64_t buf, uint64_t len) {
    uint32_t moved, st = nt_slot_rw(f, 0, buf, len > 0x7FFFFFFFu ? 0x7FFFFFFFu : (uint32_t)len, &moved);

    return slot_errno(st, moved);
}

static long slot_file_write(vibeos_file_t *f, uint64_t buf, uint64_t len) {
    uint32_t moved, st = nt_slot_rw(f, 1, buf, len > 0x7FFFFFFFu ? 0x7FFFFFFFu : (uint32_t)len, &moved);

    return slot_errno(st, moved);
}

static int slot_stat(vibeos_file_t *f, vibeos_file_stat_t *out) {
    out->mode = VIBEOS_S_IFIFO | 0600u;
    out->size = 0;
    out->ino = 0x30000u + (uint64_t)(uint32_t)f->pipe;
    return 0;
}

static uint32_t slot_ready(vibeos_file_t *f) {
    const nt_slot_t *s = slot_of(f);
    uint32_t r = 0;

    nt_ob_lock();
    if (s && f->pipe_write == SERVER) {
        r = s->messages != 0u ? VIBEOS_READY_IN : 0u;
    } else if (s) {
        r = s->ring < 0 ? VIBEOS_READY_HUP : VIBEOS_READY_OUT;
    }
    nt_ob_unlock();
    return r;
}

static void slot_release(vibeos_file_t *f) {
    nt_slot_t *s = slot_of(f);
    int ring = -1;

    if (!s) {
        return;   /* one that was never given a slot */
    }
    nt_ob_lock();
    if (f->pipe_write == SERVER) {
        ring = s->ring;
        s->ring = -1;
        s->server = 0;
        s->messages = 0;
    } else {
        s->clients--;
    }
    s->used = s->server != 0 || s->clients != 0u;
    nt_ob_unlock();
    if (ring >= 0) {   /* outside the lock: its last end frees its pages */
        vibeos_pipe_release_end(ring, 0);
        vibeos_pipe_release_end(ring, 1);
    }
    ks_wake_waiters();
}

const vibeos_file_ops_t g_nt_slot_ops = {
    .name = "nt-mailslot",
    .read = slot_file_read,
    .write = slot_file_write,
    .stat = slot_stat,
    .release = slot_release,
    .ready = slot_ready,
};

/* ---- making and opening -------------------------------------------------------------- */

/* The slot `want` describes, for `f`. Its ring is `f`'s from then on. */
static uint32_t slot_claim(vibeos_file_t *f, const nt_slot_t *want) {
    uint32_t i, mine = 0, users = 0, st = VIBEOS_STATUS_SUCCESS;
    nt_slot_t *s = 0;

    nt_ob_lock();
    for (i = 0; i < NT_SLOT_MAX; i++) {
        if (!g_slot[i].used) {
            s = s ? s : &g_slot[i];
            continue;
        }
        mine += g_slot[i].tgid == want->tgid;
        users += g_slot[i].uid == want->uid;
    }
    if (slot_named(want->name, want->len)) {
        st = VIBEOS_STATUS_OBJECT_NAME_COLLISION;
    } else if (!s || mine >= NT_SLOT_PER_PROCESS || (want->uid != 0u && users >= NT_SLOT_PER_USER)) {
        st = VIBEOS_STATUS_INSUFFICIENT_RESOURCES;
    } else {
        (void)kcopy(s, want, sizeof(*want));
        s->server = f;
        s->used = 1u;
        f->pipe = (int)(s - g_slot);
        f->pipe_write = SERVER;
    }
    nt_ob_unlock();
    return st;
}

/* NtCreateMailslotFile(FileHandle, DesiredAccess, ObjectAttributes,
 * IoStatusBlock, CreateOptions, MailslotQuota, MaximumMessageSize,
 * ReadTimeout): the end that reads. */
static long nt_create_mailslot(uint64_t out, uint32_t access, uint64_t oa, uint64_t iosb_u, uint32_t options,
                               uint32_t quota, uint32_t max, uint64_t wait_u) {
    nt_slot_t want = { 0 };
    nt_name_t name;
    vibeos_cred_t who;
    vibeos_file_t *f;
    uint32_t attributes = 0, st, at, i;
    int me = ks_current();

    want.wait = -1;   /* for ever */
    if (wait_u != 0u && nt_copy_in(&want.wait, wait_u, sizeof(want.wait)) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    st = nt_read_attributes(oa, &name, &attributes);
    if (st != VIBEOS_STATUS_SUCCESS) {
        return NT_STATUS(st);
    }
    at = nt_slot_name(&name);
    if (at == 0u || at == name.len || name.len - at > NT_NAME_MAX) {
        return NT_STATUS(VIBEOS_STATUS_OBJECT_NAME_INVALID);
    }
    for (i = at; i < name.len; i++) {
        want.name[want.len++] = name.chars[i];
    }
    nt_cred(&who);
    want.tgid = me >= 0 ? ks_id(me)->tgid : 0u;
    want.uid = who.euid;
    want.max = max;
    want.quota = quota;
    f = vibeos_file_alloc(&g_nt_slot_ops, VIBEOS_O_RDWR);
    if (!f) {
        return NT_STATUS(VIBEOS_STATUS_INSUFFICIENT_RESOURCES);
    }
    f->pipe = -1;
    f->nt_async = (options & NT_FILE_SYNCHRONOUS) == 0u;
    want.ring = vibeos_pipe_create_as(want.tgid, who.uid);
    st = want.ring < 0 ? VIBEOS_STATUS_INSUFFICIENT_RESOURCES : slot_claim(f, &want);
    if (st != VIBEOS_STATUS_SUCCESS) {
        if (want.ring >= 0) {
            vibeos_pipe_abandon(want.ring);
        }
        vibeos_file_put(f);
        return NT_STATUS(st);
    }
    return nt_device_handle(f, nt_map_access_with(nt_file_nt_type(), access), attributes, out, iosb_u, 2u);
}

/* An end that writes, to the slot at `at` in `name`. */
long nt_slot_open(const nt_name_t *name, uint32_t at, uint32_t access, uint32_t attributes,
                  uint32_t disposition, uint32_t options, uint64_t out, uint64_t iosb_u) {
    uint32_t st = VIBEOS_STATUS_OBJECT_NAME_NOT_FOUND;
    vibeos_cred_t who;
    vibeos_file_t *f;
    nt_slot_t *s;

    if (disposition != 1u && disposition != 3u) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER);   /* it opens; it makes nothing */
    }
    nt_cred(&who);
    f = vibeos_file_alloc(&g_nt_slot_ops, VIBEOS_O_RDWR);
    if (!f) {
        return NT_STATUS(VIBEOS_STATUS_INSUFFICIENT_RESOURCES);
    }
    f->pipe = -1;
    f->nt_async = (options & NT_FILE_SYNCHRONOUS) == 0u;
    nt_ob_lock();
    s = slot_named(&name->chars[at], name->len - at);
    if (s && who.euid != 0u && s->uid != who.euid) {
        st = VIBEOS_STATUS_ACCESS_DENIED;   /* its own user's and root's, as a pipe */
    } else if (s) {
        s->clients++;
        f->pipe = (int)(s - g_slot);
        f->pipe_write = CLIENT;
        st = VIBEOS_STATUS_SUCCESS;
    }
    nt_ob_unlock();
    if (st != VIBEOS_STATUS_SUCCESS) {
        vibeos_file_put(f);
        return NT_STATUS(st);
    }
    return nt_device_handle(f, access, attributes, out, iosb_u, 1u);
}

/* ---- FileMailslotQueryInformation and FileMailslotSetInformation ----------------------- */

uint32_t nt_slot_query(const vibeos_file_t *f, vibeos_nt_mailslot_info_t *out) {
    const nt_slot_t *s = slot_of(f);

    if (!nt_slot_is(f) || !s || f->pipe_write != SERVER) {
        return VIBEOS_STATUS_INVALID_PARAMETER;
    }
    nt_ob_lock();
    out->max = s->max;
    out->quota = s->quota;
    out->messages = s->messages;
    out->next = s->messages != 0u ? s->next : VIBEOS_NT_MAILSLOT_NO_MESSAGE;
    out->wait = s->wait;
    nt_ob_unlock();
    return VIBEOS_STATUS_SUCCESS;
}

uint32_t nt_slot_set(const vibeos_file_t *f, int64_t wait) {
    nt_slot_t *s = slot_of(f);

    if (!nt_slot_is(f) || !s || f->pipe_write != SERVER) {
        return VIBEOS_STATUS_INVALID_PARAMETER;
    }
    nt_ob_lock();
    s->wait = wait;
    nt_ob_unlock();
    return VIBEOS_STATUS_SUCCESS;
}

#define NT_MAILSLOT_SERVICES(X) \
    X(VIBEOS_NT_NR_NtCreateMailslotFile, NtCreateMailslotFile, PIPE2, PTRS(OUT(0, 8), OUT(3, 16)), \
      nt_create_mailslot(ARG(0), (uint32_t)ARG(1), ARG(2), ARG(3), (uint32_t)ARG(4), (uint32_t)ARG(5), \
                         (uint32_t)ARG(6), ARG(7)))

NT_DEFINE_SERVICES(mailslot, NT_MAILSLOT_SERVICES)
