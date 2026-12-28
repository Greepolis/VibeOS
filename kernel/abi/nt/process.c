/* SPDX-License-Identifier: GPL-3.0-or-later */
/* NT personality: the process services (docs/abi/windows.md W1, W6).
 *
 * NtTerminateProcess and NtQueryInformationProcess, for the calling process and
 * since W6 for a process handle; NtCreateUserProcess and NtOpenProcess.
 *
 * A new process is a fork of its creator whose child execs the image, because
 * a fork and an exec are what the kernel underneath knows how to make. The
 * child does not return from the fork into the creator's code: it starts in
 * ntdll's entry with rcx 3 and the block its parent left it in rdx - the path,
 * the arguments, the environment - and ntdll calls NtCreateUserProcess with
 * a pointer to that address as the first argument, which this side
 * recognises and execs. The parent waits for that exec, as vfork's does
 * (WO-017): what it then does to its child - memory, handles, threads,
 * registers - it does to the new image, and an image that cannot run is a
 * refusal rather than a process that ends at once. */

#include "nt_internal.h"

#define NT_STILL_ACTIVE 0x00000103u
#define NT_PROCESS_TERMINATE 0x0001u
#define NT_PROCESS_QUERY_INFORMATION 0x0400u
#define NT_PROCESS_QUERY_LIMITED 0x1000u
#define NT_PROCESS_ALL_ACCESS 0x001FFFFFu
#define NT_SPAWN_MAGIC 0x4E57505356424956ull   /* "VIBVSPWN" */
#define NT_SPAWN_BYTES (160u * 1024u)
#define NT_SPAWN_ARGS 64u
#define NT_SPAWN_ENVS 512u       /* with what is carried: VIBEOS_NT_CARRY's entries */
#define NT_SPAWN_ENTRY_MARK 3u   /* rcx at ntdll's entry: a new process's child */
#define NT_SPAWN_HDR 10u         /* magic, ppid, path, argv, envp, flags, three handles, whose it is */
#define NT_SPAWN_VEC (8u * NT_SPAWN_HDR)
#define NT_SPAWN_INHERIT 1u
#define NT_PROCESS_CREATE_FLAGS_BREAKAWAY 0x0001u
#define NT_PROCESS_CREATE_FLAGS_INHERIT_HANDLES 0x0004u
#define NT_THREAD_CREATE_SUSPENDED 0x0001u

static int nt_is_self(uint64_t h) {
    return h == VIBEOS_NT_CURRENT_PROCESS;
}

/* ---- the process type ------------------------------------------------------------------- */

/* Has it ended? A slot that is not the tenancy the object names has; a zombie
 * has, and leaves its code, the whole 32 bits a Windows parent reads. */
/* Does a thread of the process whose leader holds `slot` still run? A process
 * ends with its last thread, as Windows has it, not with its first: a leader
 * that ended while its threads ran was taken for the process, so waits on it
 * returned and NtTerminateProcess had nothing left to kill (v8 review,
 * M-136). Slot states are read without the scheduler's lock: a thread that
 * ends between the reads is caught by the next look. */
static int process_threads_live(int slot) {
    const uint32_t tgid = ks_id(slot)->tgid;
    uint32_t i;

    for (i = 0; i < ks_slots(); i++) {
        vibeos_task_state_t st = vibeos_task_state(i);

        if ((int)i != slot && ks_id((int)i)->is_user && ks_id((int)i)->tgid == tgid &&
            st != VIBEOS_TASK_FREE && st != VIBEOS_TASK_ZOMBIE) {
            return 1;
        }
    }
    return 0;
}

int nt_process_gone(int slot, uint32_t seq, uint32_t *code) {
    const vibeos_task_state_t s = vibeos_task_state((uint32_t)slot);

    if (ks_seq(slot) != seq || s == VIBEOS_TASK_FREE) {
        *code = 0;   /* gone before anyone looked: reaped elsewhere */
        return 1;
    }
    if (s == VIBEOS_TASK_ZOMBIE && !process_threads_live(slot)) {
        const vibeos_task_t *t = ks_id(slot);

        *code = t->exit_signal ? 1u : (uint32_t)t->exit_code;

        /* The tenancy asked again after everything was read from the slot:
         * a reap and a fork in between made the scan and the code the next
         * tenant's (#272). Then it is gone, as above, with nothing to say. */
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (ks_seq(slot) != seq) {
            *code = 0;
        }
        return 1;
    }
    return 0;
}

static int process_ended(nt_ob_t *o) {
    uint32_t code;

    if (!o->u.pr.ended && nt_process_gone(o->u.pr.slot, o->u.pr.seq, &code)) {
        o->u.pr.exit_code = code;
        o->u.pr.ended = 1;
    }
    return (int)o->u.pr.ended;
}

static int process_signaled(nt_ob_t *o, uint32_t tid) {
    (void)tid;
    return process_ended(o);
}

static uint32_t process_acquire(nt_ob_t *o, uint32_t tid) {
    (void)o;
    (void)tid;
    return 0;
}

static const nt_type_t g_process_type = {
    "Process",
    NT_PROCESS_ALL_ACCESS,
    0x00020410u,   /* GENERIC_READ: READ_CONTROL, VM_READ, QUERY_INFORMATION */
    0x00020BEAu,   /* GENERIC_WRITE                                            */
    0x00121000u,   /* GENERIC_EXECUTE: SYNCHRONIZE, QUERY_LIMITED_INFORMATION */
    process_signaled,
    process_acquire,
    0,
};

/* The last handle: an ended child is reaped, since no Windows parent waits
 * for one the way a Unix parent must - left, it would hold its slot until the
 * parent itself ended. */
static void process_release(vibeos_file_t *f) {
    nt_ob_t *o = nt_ob_of(f);
    uint32_t pid = 0;

    nt_ob_lock();
    if (process_ended(o) && ks_seq(o->u.pr.slot) == o->u.pr.seq) {
        pid = o->u.pr.pid;
    }
    nt_ob_unlock();
    nt_ob_release(f);
    if (pid) {
        vibeos_linux_reap(pid);
    }
}

static const vibeos_file_ops_t g_nt_process_ops = {
    .name = "nt-process",
    .release = process_release,
    .nt_type = &g_process_type,
};

static void process_init(nt_ob_t *o, const void *ctx) {
    int slot = *(const int *)ctx;

    o->u.pr.slot = slot;
    o->u.pr.seq = ks_seq(slot);
    o->u.pr.pid = ks_id(slot)->tgid;
    o->u.pr.exit_code = NT_STILL_ACTIVE;
    o->u.pr.ended = 0;
}

/* A process as it was when it was judged: its slot, which tenancy of the
 * slot and its id. A handle made from this names that process even if it has
 * ended and the slot is somebody else's by the time the handle exists - the
 * object then says it ended, rather than naming the newcomer (issue #189). */
typedef struct {
    int slot;
    uint32_t seq, pid;
} process_seen_t;

static void process_init_seen(nt_ob_t *o, const void *ctx) {
    const process_seen_t *p = (const process_seen_t *)ctx;

    o->u.pr.slot = p->slot;
    o->u.pr.seq = p->seq;
    o->u.pr.pid = p->pid;
    o->u.pr.exit_code = NT_STILL_ACTIVE;
    o->u.pr.ended = 0;
}

typedef struct {
    int self;
    int slot;
    uint32_t seq, pid, ppid, exit_code, ended;
    vibeos_file_t *f;
} process_view_t;

static uint32_t process_view(uint64_t h, uint32_t need, process_view_t *v) {
    int me = ks_current();
    nt_ob_t *o;
    uint32_t st;

    v->f = 0;
    v->self = nt_is_self(h);
    if (v->self) {
        v->slot = me;
        v->seq = ks_seq(me);
        v->pid = ks_id(me)->tgid;
        v->ppid = nt_maker_of(me);
        v->exit_code = NT_STILL_ACTIVE;
        v->ended = 0;
        return VIBEOS_STATUS_SUCCESS;
    }
    st = nt_handle_ref(h, &g_nt_process_ops, need, &v->f, 0);
    if (st != VIBEOS_STATUS_SUCCESS) {
        return st;
    }
    nt_ob_lock();
    o = nt_ob_of(v->f);
    v->ended = (uint32_t)process_ended(o);
    v->slot = o->u.pr.slot;
    v->seq = o->u.pr.seq;
    v->pid = o->u.pr.pid;
    v->exit_code = o->u.pr.exit_code;
    nt_ob_unlock();
    /* Read while the slot is still the process the object names: a reused
     * one's ppid is its new tenant's (#264). */
    ks_lock(ks_sched_lock(), __func__);
    v->ppid = !v->ended && ks_seq(v->slot) == v->seq ? nt_maker_of(v->slot) : 0u;
    ks_unlock(ks_sched_lock());
    return VIBEOS_STATUS_SUCCESS;
}

static void process_unview(process_view_t *v) {
    if (v->f) {
        vibeos_file_put(v->f);
    }
}

uint32_t nt_process_where(uint64_t h, uint32_t need, int *slot, uint32_t *seq, uint32_t *ended) {
    process_view_t v;
    uint32_t st = process_view(h, need, &v);

    if (st != VIBEOS_STATUS_SUCCESS) {
        return st;
    }
    *slot = v.slot;
    *seq = v.seq;
    *ended = v.ended;
    if (v.self) {
        /* By the first thread, not the one that asks. */
        ks_irq_off();
        ks_lock(ks_sched_lock(), __func__);
        *slot = ks_task_by_pid(ks_id(v.slot)->tgid);
        *slot = *slot < 0 ? v.slot : *slot;
        *seq = ks_seq(*slot);
        ks_unlock(ks_sched_lock());
        ks_irq_on();
    }
    process_unview(&v);
    return st;
}

uint32_t nt_process_ps_get(uint64_t h, uint32_t need, vibeos_procstate_t **out) {
    int slot;
    uint32_t seq;

    return nt_process_ps_slot_get(h, need, out, &slot, &seq);
}

uint32_t nt_process_ps_slot_get(uint64_t h, uint32_t need, vibeos_procstate_t **out, int *slot,
                                uint32_t *seq) {
    process_view_t v;
    vibeos_procstate_t *ps = 0;
    uint32_t st = process_view(h, need, &v);

    *out = 0;
    if (st != VIBEOS_STATUS_SUCCESS) {
        return st;
    }
    /* Under the scheduler's lock the slot cannot change tenant, and a state
     * with references left cannot be freed: one more, unless it has none. */
    ks_irq_off();
    ks_lock(ks_sched_lock(), __func__);
    if (!v.ended && ks_seq(v.slot) == v.seq) {
        ps = nt_process_hold(v.slot);
    }
    ks_unlock(ks_sched_lock());
    ks_irq_on();
    process_unview(&v);
    if (!ps) {
        return VIBEOS_STATUS_PROCESS_IS_TERMINATING;
    }
    /* Asked again at every use: the process may have exec'd a set-user-ID
     * program since the handle was made (M-262). */
    {
        vibeos_cred_t me, them;

        nt_cred(&me);
        ks_lock(&ps->files_lock, __func__);
        them = ps->cred;
        ks_unlock(&ps->files_lock);
        if (vibeos_cred_may_inspect(&me, me.euid, me.egid, &them) < 0) {
            ks_procstate_put(ps);
            return VIBEOS_STATUS_ACCESS_DENIED;
        }
    }
    *out = ps;
    *slot = v.slot;
    *seq = v.seq;
    return VIBEOS_STATUS_SUCCESS;
}

/* SIGKILL for the process whose leader held `slot` at tenancy `seq`, decided
 * and sent under the scheduler's lock (v8 review). The tenancy was read and
 * the signal sent without it, so a slot freed and taken between the two
 * killed whoever had it next (M-135); and it went to the leader's slot alone,
 * so a leader that had ended while its threads ran took it as a zombie and the
 * process went on, reported terminated (M-136). A zombie leader's kill goes to
 * a live thread of the process instead, as Linux's kill does, and a SIGKILL
 * taken by any thread ends them all. */
static void kill_process(int slot, uint32_t seq) {
    int target = -1;

    ks_irq_off();
    ks_lock(ks_sched_lock(), __func__);
    if (ks_seq(slot) == seq) {
        const uint32_t tgid = ks_id(slot)->tgid;
        uint32_t i;

        target = slot;
        if (vibeos_task_state((uint32_t)slot) == VIBEOS_TASK_ZOMBIE) {
            target = -1;
            for (i = 0; i < ks_slots() && target < 0; i++) {
                vibeos_task_state_t st = vibeos_task_state(i);

                if (ks_id((int)i)->is_user && ks_id((int)i)->tgid == tgid && st != VIBEOS_TASK_FREE &&
                    st != VIBEOS_TASK_SETUP && st != VIBEOS_TASK_ZOMBIE) {
                    target = (int)i;
                }
            }
        }
        if (target >= 0) {
            (void)ks_signal_send(target, VIBEOS_SIGKILL, 0);
        }
    }
    ks_unlock(ks_sched_lock());
    ks_irq_on();
}

typedef struct {
    int slot;
    uint32_t seq, status;
} ending_t;

static void ending_told(nt_ob_t *o, void *ctx) {
    const ending_t *e = (const ending_t *)ctx;

    if (o->u.pr.slot == e->slot && o->u.pr.seq == e->seq && !o->u.pr.ended) {
        o->u.pr.exit_code = e->status;
        o->u.pr.ended = 1;
    }
}

void nt_process_end(int slot, uint32_t seq, uint32_t status) {
    ending_t e = { slot, seq, status };

    nt_ob_lock();
    nt_ob_each(&g_nt_process_ops, ending_told, &e);
    nt_ob_unlock();
    nt_job_ended(slot, seq, status);
    kill_process(slot, seq);
}

/* NtTerminateProcess(ProcessHandle, ExitStatus). Oneself: the whole process
 * ends with the status. Another: killed, and its handles report the status
 * asked for, since the kill leaves none of its own. Windows also lets 0 mean
 * "every thread but this one"; that is refused rather than half-honoured. */
static long nt_terminate_process(uint64_t process, uint64_t status) {
    process_view_t v;
    uint32_t st;

    if (nt_is_self(process)) {
        nt_reg_settle(1);
        ks_task_exit_group((uint64_t)(uint32_t)status);
        return NT_STATUS(VIBEOS_STATUS_SUCCESS);   /* not reached */
    }
    st = process_view(process, NT_PROCESS_TERMINATE, &v);
    if (st != VIBEOS_STATUS_SUCCESS) {
        return NT_STATUS(st);
    }
    if (!v.ended) {
        nt_process_end(v.slot, v.seq, (uint32_t)status);
    }
    process_unview(&v);
    return NT_STATUS(VIBEOS_STATUS_SUCCESS);
}

typedef struct {
    uint32_t pid;
    vibeos_file_t *file;
} ended_t;

static void ended_match(nt_ob_t *o, void *ctx) {
    ended_t *e = (ended_t *)ctx;

    if (!e->file && o->u.pr.pid == e->pid && vibeos_file_try_get(o->file)) {
        e->file = o->file;
    }
}

/* A process that has ended and been collected is still there for as long as
 * somebody holds a handle to it, as on Windows: its id opens that object. */
static long open_ended(uint64_t out, uint32_t want, uint32_t pid) {
    ended_t e = { pid, 0 };
    uint32_t access, st;
    uint64_t h = 0;

    nt_ob_lock();
    nt_ob_each(&g_nt_process_ops, ended_match, &e);
    nt_ob_unlock();
    if (!e.file) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_CID);
    }
    st = nt_ob_authorize(e.file, want, nt_map_access(&g_nt_process_ops, want), &access);
    if (st != VIBEOS_STATUS_SUCCESS) {
        vibeos_file_put(e.file);
        return NT_STATUS(st);
    }
    st = nt_handle_install(e.file, access, 0, &h);
    if (st == VIBEOS_STATUS_SUCCESS && nt_copy_out(out, &h, sizeof(h)) != 0) {
        (void)nt_close_handle(h);
        st = VIBEOS_STATUS_ACCESS_VIOLATION;
    }
    return NT_STATUS(st);
}

/* Under the scheduler's lock: the state of the process `slot` is a task of,
 * with a reference, for its credentials to be read once the lock is let go,
 * under the state's own; null for one that has none left. */
vibeos_procstate_t *nt_process_hold(int slot) {
    vibeos_procstate_t *ps = ks_ps(slot);

    if (ps) {
        uint32_t r = __atomic_load_n(&ps->refs, __ATOMIC_ACQUIRE);

        while (r != 0u && !__atomic_compare_exchange_n(&ps->refs, &r, r + 1u, 0, __ATOMIC_ACQ_REL,
                                                       __ATOMIC_ACQUIRE)) {
        }
        if (r == 0u) {
            ps = 0;
        }
    }
    return ps;
}

/* Who may have a handle to it at all (v8 review, H-040). Any mask was granted
 * to anybody, and since W7 a handle reads and writes the process's memory and
 * runs a thread in it: an unprivileged program opened a root daemon and ran
 * code as root. Linux's ptrace rule, with the effective ids; the superuser is
 * never refused. Takes the reference nt_process_hold gave; INVALID_CID for
 * none. */
uint32_t nt_process_judged(vibeos_procstate_t *ps) {
    vibeos_cred_t me, them;

    if (!ps) {
        return VIBEOS_STATUS_INVALID_CID;
    }
    nt_cred(&me);
    ks_lock(&ps->files_lock, __func__);
    them = ps->cred;
    ks_unlock(&ps->files_lock);
    ks_procstate_put(ps);
    if (vibeos_cred_may_inspect(&me, me.euid, me.egid, &them) != 0) {
        return VIBEOS_STATUS_ACCESS_DENIED;
    }
    return VIBEOS_STATUS_SUCCESS;
}

uint32_t nt_process_self(vibeos_file_t **out) {
    process_seen_t seen;
    int existed, me = ks_current();

    seen.slot = me;
    seen.seq = ks_seq(me);
    seen.pid = ks_id(me)->tgid;
    /* The process is its first thread's slot, wherever that is; this thread's
     * when the first has ended. */
    ks_irq_off();
    ks_lock(ks_sched_lock(), __func__);
    me = ks_task_by_pid(seen.pid);
    if (me >= 0) {
        seen.slot = me;
        seen.seq = ks_seq(me);
    }
    ks_unlock(ks_sched_lock());
    ks_irq_on();
    return nt_ob_create(&g_nt_process_ops, 0, 0, out, &existed, process_init_seen, &seen);
}

/* NtOpenProcess(ProcessHandle, DesiredAccess, ObjectAttributes, ClientId): a
 * handle to the process the client id's first word names. */
static long nt_open_process(uint64_t out, uint32_t want, uint64_t cid) {
    process_seen_t seen;
    uint64_t pid = 0;
    vibeos_procstate_t *ps = 0;
    uint32_t st;
    int slot;

    if (cid == 0u || nt_copy_in(&pid, cid, 8u) != 0) {
        return NT_STATUS(cid ? VIBEOS_STATUS_ACCESS_VIOLATION : VIBEOS_STATUS_INVALID_PARAMETER_MIX);
    }
    ks_irq_off();
    ks_lock(ks_sched_lock(), __func__);
    slot = pid ? ks_task_by_pid((uint32_t)pid) : -1;
    if (slot >= 0 && (ks_id(slot)->pid != ks_id(slot)->tgid || !ks_id(slot)->is_user)) {
        slot = -1;   /* a thread's id, or a kernel task's: not a process */
    }
    if (slot >= 0) {
        seen.slot = slot;
        seen.seq = ks_seq(slot);
        seen.pid = ks_id(slot)->tgid;
        ps = nt_process_hold(slot);
    }
    ks_unlock(ks_sched_lock());
    ks_irq_on();
    st = nt_process_judged(ps);
    if (st == VIBEOS_STATUS_INVALID_CID && pid != 0u && pid <= 0xFFFFFFFFu) {
        return open_ended(out, want, (uint32_t)pid);
    }
    if (st != VIBEOS_STATUS_SUCCESS) {
        return NT_STATUS(st);
    }
    return nt_create_common(&g_nt_process_ops, out, want, 0, 0, process_init_seen, &seen);
}

/* ---- creating one ----------------------------------------------------------------------- */

typedef struct {
    uint8_t *b;      /* the block, built here and copied to the caller */
    uint32_t at;
    uint32_t cap;
} spawn_blk_t;

/* `n` UTF-16 units from user memory at `u`, appended as UTF-8 with a NUL: its
 * offset in the block, or -1. */
static long spawn_utf8(spawn_blk_t *k, uint64_t u, uint32_t n) {
    uint32_t start = k->at, i, step;

    /* `step` units a character: two for a surrogate pair, one otherwise. */
    for (i = 0; i < n; i += step) {
        uint16_t c16;
        uint32_t c;

        step = 1u;
        if (nt_copy_in(&c16, u + 2u * i, 2u) != 0) {
            return -1;
        }
        c = c16;
        /* A high surrogate followed by a low one is one character past
         * U+FFFF: each half was encoded on its own, six bytes no reader takes
         * for the character (issue #144). A half without its pair is kept as
         * it was, three bytes: Windows accepts ill-formed UTF-16, and a process
         * should not fail to start over a name. */
        if (c16 >= 0xD800u && c16 <= 0xDBFFu && i + 1u < n) {
            uint16_t lo;

            if (nt_copy_in(&lo, u + 2u * (i + 1u), 2u) != 0) {
                return -1;
            }
            if (lo >= 0xDC00u && lo <= 0xDFFFu) {
                c = 0x10000u + (((uint32_t)c16 - 0xD800u) << 10) + ((uint32_t)lo - 0xDC00u);
                step = 2u;
            }
        }
        if (k->at + 5u >= k->cap) {   /* four bytes at most, and the terminator */
            return -1;
        }
        if (c >= 0x10000u) {
            k->b[k->at++] = (uint8_t)(0xF0u | (c >> 18));
            k->b[k->at++] = (uint8_t)(0x80u | ((c >> 12) & 0x3Fu));
            k->b[k->at++] = (uint8_t)(0x80u | ((c >> 6) & 0x3Fu));
            k->b[k->at++] = (uint8_t)(0x80u | (c & 0x3Fu));
        } else if (c < 0x80u) {
            k->b[k->at++] = (uint8_t)c;
        } else if (c < 0x800u) {
            k->b[k->at++] = (uint8_t)(0xC0u | (c >> 6));
            k->b[k->at++] = (uint8_t)(0x80u | (c & 0x3Fu));
        } else {
            k->b[k->at++] = (uint8_t)(0xE0u | (c >> 12));
            k->b[k->at++] = (uint8_t)(0x80u | ((c >> 6) & 0x3Fu));
            k->b[k->at++] = (uint8_t)(0x80u | (c & 0x3Fu));
        }
    }
    k->b[k->at++] = 0;
    return (long)start;
}
/* spawn_utf8 alone, for the host tests: the bytes it writes for `n` units at
 * `u`, terminator included, or -1. */
long vibeos_nt_spawn_utf8(uint64_t u, uint32_t n, uint8_t *out, uint32_t cap) {
    spawn_blk_t k;
    long o;

    k.b = out;
    k.at = 0;
    k.cap = cap;
    o = spawn_utf8(&k, u, n);
    return o < 0 ? -1 : (long)k.at;
}


/* A UNICODE_STRING of the parameters, its buffer made absolute if they are not
 * normalised. 0, or -1. */
static int spawn_ustr(uint64_t params, uint32_t field, int normalised, uint64_t *buf, uint32_t *chars) {
    uint16_t len = 0;
    uint64_t b = 0;

    if (nt_copy_in(&len, params + field, 2u) != 0 || nt_copy_in(&b, params + field + 8u, 8u) != 0) {
        return -1;
    }
    *buf = (b && !normalised) ? params + b : b;
    *chars = len / 2u;
    return 0;
}

/* The command line in `b` split as a Windows program's C runtime splits it, in
 * place, from `from`; the offsets of the arguments in args[], their count
 * returned. The program's name ends at a blank, or at the quote that closes
 * it, and a backslash in it is only that. In an argument, quotes keep blanks
 * together, two of them inside quotes are one, and backslashes mean something
 * only before a quote: each two are one, and one left over makes the quote a
 * character. */
uint32_t vibeos_nt_spawn_split(uint8_t *b, uint32_t from, uint32_t *args, uint32_t max) {
    uint32_t n = 0, r = from, w;

    for (;;) {
        int quoted = 0;

        while (n > 0u && (b[r] == ' ' || b[r] == '\t')) {
            r++;
        }
        if (!b[r] || n == max) {
            return n;
        }
        args[n] = w = r;
        while (b[r] && (quoted || (b[r] != ' ' && b[r] != '\t'))) {
            uint32_t slashes = 0;

            while (n > 0u && b[r + slashes] == '\\') {
                slashes++;
            }
            if (slashes > 0u) {
                const int before = b[r + slashes] == '"';
                uint32_t keep = before ? slashes / 2u : slashes;

                r += slashes;
                while (keep-- > 0u) {
                    b[w++] = '\\';
                }
                if (before && (slashes & 1u)) {
                    b[w++] = '"';
                    r++;
                }
            } else if (b[r] == '"') {
                if (n > 0u && quoted && b[r + 1u] == '"') {
                    b[w++] = '"';
                    r++;
                } else {
                    quoted = !quoted;
                }
                r++;
            } else {
                b[w++] = b[r++];
            }
        }
        n++;
        if (b[r]) {
            r++;
        }
        b[w] = 0;
    }
}

/* The child's half: the block its parent left at *ProcessHandle, if this is a
 * child of the call - its parent's pid at the block's second word - and the
 * exec. 1 if it was (and the exec failed), 0 if this call is a parent's. */
/* The child's table before its exec: the standard handles the parent named
 * moved onto descriptors 0, 1 and 2, where the exec's PEB says they are; and,
 * unless the parent asked for its handles to be inherited, every other
 * descriptor marked to close at the exec. A handle made with OBJ_INHERIT is
 * kept only when the parent asked: Windows needs both. */
static void spawn_table(const uint64_t *hdr) {
    vibeos_procstate_t *ps = ks_ps(ks_current());
    vibeos_file_t *put[3] = { 0, 0, 0 };
    uint32_t i;
    int top;

    if (!ps) {
        return;
    }
    ks_lock(&ps->files_lock, __func__);
    for (i = 0; i < 3u; i++) {
        uint64_t h = hdr[6u + i];
        vibeos_file_t *f;

        if (h == 0u || (h & 3u) != 0u || h / 4u - 1u == i) {
            continue;   /* none, or already where it belongs */
        }
        f = vibeos_fdtable_get(&ps->files, h / 4u - 1u);
        if (f) {
            vibeos_file_get(f);
            if (vibeos_fdtable_install_at(&ps->files, i, f, 0u, &put[i]) != 0) {
                vibeos_file_put(f);
            }
        }
    }
    top = vibeos_fdtable_highest(&ps->files);
    for (i = 0; (int)i <= top; i++) {
        if (i < 3u) {
            (void)vibeos_fdtable_set_flags(&ps->files, i, 0u);   /* the standard handles cross */
        } else if (!(hdr[5] & NT_SPAWN_INHERIT) && vibeos_fdtable_get(&ps->files, i)) {
            (void)vibeos_fdtable_set_flags(&ps->files, i, VIBEOS_FD_CLOEXEC);
        }
    }
    ks_unlock(&ps->files_lock);
    for (i = 0; i < 3u; i++) {
        if (put[i]) {
            vibeos_file_put(put[i]);   /* outside the lock: a release does I/O */
        }
    }
}

/* The child is its own image: it stops itself, as NtSuspendThread would stop
 * it on this way out of the kernel, and tells its creator, who lets it go when
 * it was not to be suspended. In one critical section, so that a creator that
 * sees the mark gone finds the count there to take. */
static void spawn_done(int me) {
    vibeos_siginfo_t why = { 0 };

    why.from = VIBEOS_SIG_FROM_SUSPEND;
    ks_lock(ks_sched_lock(), __func__);
    ks_id(me)->nt_suspend = 1u;
    (void)ks_signal_send(me, VIBEOS_SIGSTOP, &why);
    __atomic_store_n(&ks_id(me)->nt_spawning, 0u, __ATOMIC_RELEASE);
    ks_unlock(ks_sched_lock());
}

/* The creator waits for that. A status: the child's own when its image could
 * not run. A stop asked of the creator meanwhile is taken on its way out; only
 * its own end ends the wait. */
static uint32_t spawn_wait(int slot, uint32_t seq) {
    const uint64_t dying = 1ull << VIBEOS_SIGKILL;
    uint32_t code;

    while (ks_seq(slot) == seq && __atomic_load_n(&ks_id(slot)->nt_spawning, __ATOMIC_ACQUIRE)) {
        if (nt_process_gone(slot, seq, &code)) {
            return code >= 0xC0000000u ? code : VIBEOS_STATUS_PROCESS_IS_TERMINATING;
        }
        if (__atomic_load_n(&ks_id(ks_current())->sig_pending, __ATOMIC_ACQUIRE) & dying) {
            return VIBEOS_STATUS_THREAD_IS_TERMINATING;
        }
        ks_wait_tick();
    }
    return ks_seq(slot) == seq ? VIBEOS_STATUS_SUCCESS : VIBEOS_STATUS_PROCESS_IS_TERMINATING;
}

static int spawn_child(ks_regs_t *frame, uint64_t handle_u, long *result) {
    uint64_t base = 0, hdr[NT_SPAWN_HDR];
    int me = ks_current();

    if (nt_copy_in(&base, handle_u, 8u) != 0 || base == 0u || (base & 0xFFFu) != 0u ||
        nt_copy_in(hdr, base, sizeof(hdr)) != 0 || hdr[0] != NT_SPAWN_MAGIC ||
        hdr[1] != (uint64_t)ks_id(me)->nt_creator || hdr[1] == (uint64_t)ks_id(me)->tgid) {
        return 0;
    }
    hdr[0] = 0;   /* used: a later call of this process's own is a parent's */
    (void)nt_copy_out(base, hdr, 8u);
    {
        /* What is carried is for this process, whose id only it knows. */
        char pid[8];
        uint32_t i;

        for (i = 0; i < 8u; i++) {
            pid[i] = "0123456789abcdef"[(ks_id(me)->tgid >> (28u - 4u * i)) & 15u];
        }
        (void)nt_copy_out(hdr[9], pid, sizeof(pid));
    }
    spawn_table(hdr);
    *result = vibeos_linux_execve(frame, hdr[2], hdr[3], hdr[4]);
    /* A child whose image cannot run ends with the status its creator is then
     * refused with. Run, the frame is the new image's and the call returns
     * into it. */
    if (*result < 0) {
        ks_task_exit_group(nt_status_of_errno(*result));
    }
    spawn_done(me);
    return 1;
}

/* An entry of the environment that is the kernel's own (VIBEOS_NT_CARRY), up to
 * its '=': its offset, with the block left where the value goes. */
static uint32_t spawn_carry(spawn_blk_t *k, char kind) {
    static const char mark[] = VIBEOS_NT_CARRY;
    const uint32_t from = k->at;
    uint32_t i;

    for (i = 0; mark[i]; i++) {
        k->b[k->at++] = (uint8_t)mark[i];
    }
    k->b[k->at++] = (uint8_t)kind;
    k->b[k->at++] = '=';
    return from;
}

/* What the creator says of the process beside its image, arguments and
 * environment: the entries for the head of its environment, their offsets in
 * vec, their count in *n. The first is for whom, its digits the child's to
 * write, and where those are in *pid_at. A string that does not fit is left
 * out, and the child has what one that was given none has. */
static uint32_t spawn_carried(spawn_blk_t *k, uint64_t params, int normalised, uint64_t *vec, uint32_t *n,
                              uint32_t *pid_at) {
    static const struct {
        char kind;
        uint16_t field;
    } strings[] = { { VIBEOS_NT_CARRY_LINE, VIBEOS_RUPP_COMMAND_LINE },
                    { VIBEOS_NT_CARRY_DIR, VIBEOS_RUPP_CURDIR_PATH },
                    { VIBEOS_NT_CARRY_TITLE, VIBEOS_RUPP_WINDOW_TITLE },
                    { VIBEOS_NT_CARRY_DESKTOP, VIBEOS_RUPP_DESKTOP_INFO },
                    { VIBEOS_NT_CARRY_SHELL, VIBEOS_RUPP_SHELL_INFO } };
    uint32_t window[VIBEOS_RUPP_WINDOW_WORDS], i, chars;
    uint64_t buf;

    if (nt_copy_in(window, params + VIBEOS_RUPP_WINDOW, sizeof(window)) != 0) {
        return VIBEOS_STATUS_ACCESS_VIOLATION;
    }
    if (k->cap - k->at < 256u) {
        return VIBEOS_STATUS_INVALID_PARAMETER;
    }
    vec[(*n)++] = spawn_carry(k, VIBEOS_NT_CARRY_FOR);
    *pid_at = k->at;
    for (i = 0; i < 8u; i++) {
        k->b[k->at++] = '0';
    }
    k->b[k->at++] = 0;
    vec[(*n)++] = spawn_carry(k, VIBEOS_NT_CARRY_WINDOW);
    for (i = 0; i < 8u * VIBEOS_RUPP_WINDOW_WORDS; i++) {
        k->b[k->at++] = (uint8_t)"0123456789abcdef"[(window[i / 8u] >> (28u - 4u * (i % 8u))) & 15u];
    }
    k->b[k->at++] = 0;
    for (i = 0; i < sizeof(strings) / sizeof(strings[0]); i++) {
        uint32_t from;

        if (spawn_ustr(params, strings[i].field, normalised, &buf, &chars) != 0) {
            return VIBEOS_STATUS_ACCESS_VIOLATION;
        }
        if (buf == 0u || chars == 0u || k->cap - k->at < 3u * chars + 64u) {
            continue;
        }
        from = spawn_carry(k, strings[i].kind);
        if (spawn_utf8(k, buf, chars) < 0) {
            return VIBEOS_STATUS_ACCESS_VIOLATION;
        }
        vec[(*n)++] = from;
    }
    return VIBEOS_STATUS_SUCCESS;
}

/* What the attribute list and the create information ask for (WO-016). */
typedef struct {
    uint64_t name, name_bytes;     /* the image, instead of the parameters' */
    uint64_t cid, cid_bytes, cid_ret;
} spawn_extra_t;

#define NT_THREAD_HIDE_FROM_DEBUGGER 0x0004u
#define NT_PS_ATTRIBUTES_MAX 32u    /* Windows has as many kinds */

/* Read both. What would change whose child it is, whose rights it has or which
 * handles it gets, and is not done here, is refused rather than passed over:
 * a caller that names the handles to inherit must not have them all cross. */
static uint32_t spawn_extra(uint32_t pflags, uint32_t tflags, uint64_t info, uint64_t list, spawn_extra_t *x) {
    vibeos_nt_ps_attribute_t a;
    uint64_t bytes = 0, i, n;

    x->name = x->name_bytes = x->cid = x->cid_bytes = x->cid_ret = 0;
    if ((tflags & NT_THREAD_HIDE_FROM_DEBUGGER) != 0u) {
        return VIBEOS_STATUS_INVALID_PARAMETER;   /* for NtCreateThreadEx only */
    }
    if (info != 0u) {
        if (nt_copy_in(&bytes, info, 8u) != 0) {
            return VIBEOS_STATUS_ACCESS_VIOLATION;
        }
        if (bytes != sizeof(vibeos_nt_ps_create_info_t)) {
            return VIBEOS_STATUS_INVALID_PARAMETER;
        }
    }
    if (list == 0u) {
        return VIBEOS_STATUS_SUCCESS;
    }
    if (nt_copy_in(&bytes, list, 8u) != 0) {
        return VIBEOS_STATUS_ACCESS_VIOLATION;
    }
    n = bytes >= 8u ? (bytes - 8u) / sizeof(a) : 0u;
    if (bytes < 8u || (bytes - 8u) % sizeof(a) != 0u || n > NT_PS_ATTRIBUTES_MAX) {
        return VIBEOS_STATUS_INVALID_PARAMETER;
    }
    for (i = 0; i < n; i++) {
        if (nt_copy_in(&a, list + 8u + i * sizeof(a), sizeof(a)) != 0) {
            return VIBEOS_STATUS_ACCESS_VIOLATION;
        }
        switch ((uint32_t)a.attribute & VIBEOS_PS_ATTRIBUTE_NUMBER) {
            case VIBEOS_PS_ATTR_IMAGE_NAME:
                if (a.size == 0u || (a.size & 1u) != 0u || a.size > 2u * NT_PATH_CHARS) {
                    return VIBEOS_STATUS_INVALID_PARAMETER;
                }
                x->name = a.value;
                x->name_bytes = a.size;
                break;
            case VIBEOS_PS_ATTR_CLIENT_ID:
                x->cid = a.value;
                x->cid_bytes = a.size < 16u ? a.size : 16u;
                x->cid_ret = a.return_length;
                break;
            case VIBEOS_PS_ATTR_HANDLE_LIST:
                if ((pflags & NT_PROCESS_CREATE_FLAGS_INHERIT_HANDLES) != 0u) {
                    return VIBEOS_STATUS_NOT_SUPPORTED;
                }
                break;
            case VIBEOS_PS_ATTR_PARENT:
            case VIBEOS_PS_ATTR_DEBUG_PORT:
            case VIBEOS_PS_ATTR_TOKEN:
            case VIBEOS_PS_ATTR_JOB_LIST:
                return VIBEOS_STATUS_NOT_SUPPORTED;
            default:
                break;   /* a hint, or an answer we have not: its length stays as it was */
        }
    }
    return VIBEOS_STATUS_SUCCESS;
}

/* The answers, once there is a child. It exists whatever becomes of them. */
static void spawn_extra_done(const spawn_extra_t *x, int slot, uint64_t info) {
    vibeos_nt_ps_create_info_t ci = { sizeof(ci), VIBEOS_PS_CREATE_SUCCESS, 0, { 0 } };
    uint64_t cid[2];

    cid[0] = ks_id(slot)->tgid;
    cid[1] = ks_id(slot)->pid;
    if (x->cid != 0u && nt_copy_out(x->cid, cid, x->cid_bytes) == 0 && x->cid_ret != 0u) {
        (void)nt_copy_out(x->cid_ret, &x->cid_bytes, 8u);
    }
    if (info != 0u) {
        (void)nt_copy_out(info, &ci, sizeof(ci));
    }
}

/* NtCreateUserProcess(ProcessHandle, ThreadHandle, ProcessDesiredAccess,
 * ThreadDesiredAccess, ProcessObjectAttributes, ThreadObjectAttributes,
 * ProcessFlags, ThreadFlags, ProcessParameters, CreateInfo, AttributeList).
 * The image named by the parameters' ImagePathName, its arguments from their
 * CommandLine and its environment from theirs, its standard handles from
 * theirs; the creator's other handles cross only with
 * PROCESS_CREATE_FLAGS_INHERIT_HANDLES, and then those made inheritable. An
 * image that is not there is refused here, before anything is made. A
 * suspended first thread is stopped as NtSuspendThread stops one, at the first
 * instruction of its image, and NtResumeThread lets it go. */
static long nt_create_user_process(ks_regs_t *frame, uint64_t ph, uint64_t th, uint32_t paccess,
                                   uint32_t taccess, uint32_t pflags, uint32_t tflags, uint64_t params,
                                   uint64_t info, uint64_t list) {
    static uint8_t g_blk[NT_SPAWN_BYTES];   /* under g_spawn_lock */
    static uint64_t vec[NT_SPAWN_ARGS + NT_SPAWN_ENVS + 2u];
    static vibeos_lock_t g_spawn_lock;
    spawn_blk_t k;
    spawn_extra_t extra;
    nt_name_t name;
    char path[VIBEOS_PATH_MAX];
    uint64_t buf, base = 0, hdr[NT_SPAWN_HDR], env = 0, h = 0;
    uint32_t chars, flags = 0, args[NT_SPAWN_ARGS], envs = 0, nargs, i, st, pid_at = 0, seq;
    long cmd, r, pid;
    int normalised, slot = -1, child, job;
    const vibeos_image_t *self = ks_image(ks_current());

    if (spawn_child(frame, ph, &r)) {
        return r;   /* the exec result: the new image is entered */
    }
    if (params == 0u || !self || !self->entry) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER);
    }
    st = spawn_extra(pflags, tflags, info, list, &extra);
    if (st != VIBEOS_STATUS_SUCCESS) {
        return NT_STATUS(st);
    }
    if (nt_copy_in(&flags, params + VIBEOS_RUPP_FLAGS, 4u) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    normalised = (flags & VIBEOS_RUPP_FLAG_NORMALIZED) != 0u;
    /* The image: an NT path, or a DOS one, which RtlCreateProcessParametersEx
     * is given by most callers and passes on as it was given. */
    if (extra.name != 0u) {
        buf = extra.name;
        chars = (uint32_t)(extra.name_bytes / 2u);
    } else if (spawn_ustr(params, VIBEOS_RUPP_IMAGE_PATH, normalised, &buf, &chars) != 0 || chars == 0u) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER);
    }
    name.len = 0;
    name.insensitive = 1;
    {
        uint16_t c0 = 0;

        if (nt_copy_in(&c0, buf, 2u) != 0) {
            return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
        }
        if (c0 != '\\') {
            static const char p[] = "\\??\\";
            for (i = 0; i < 4u; i++) {
                name.chars[name.len++] = (uint16_t)(uint8_t)p[i];
            }
        }
    }
    if (chars > NT_PATH_CHARS - name.len) {
        return NT_STATUS(VIBEOS_STATUS_OBJECT_NAME_INVALID);
    }
    if (nt_copy_in(&name.chars[name.len], buf, 2u * chars) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    name.len += chars;
    st = nt_vfs_path(&name, path, sizeof(path));
    if (st != VIBEOS_STATUS_SUCCESS) {
        return NT_STATUS(st);
    }
    st = nt_image_present(path);
    if (st != VIBEOS_STATUS_SUCCESS) {
        return NT_STATUS(st);
    }
    /* Each read of the parameters is a refusal when it faults (#229): a
     * process started with no environment or no standard handles because a
     * sibling unmapped the block is not what the caller asked for. */
    if (nt_copy_in(&env, params + VIBEOS_RUPP_ENVIRONMENT, 8u) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    for (i = 0; i < 3u; i++) {
        hdr[6u + i] = 0;
        if (nt_copy_in(&hdr[6u + i], params + VIBEOS_RUPP_STD_INPUT + 8u * i, 8u) != 0) {
            return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
        }
    }
    hdr[5] = (pflags & NT_PROCESS_CREATE_FLAGS_INHERIT_HANDLES) ? NT_SPAWN_INHERIT : 0u;

    ks_lock_preemptible(&g_spawn_lock);
    k.b = g_blk;
    k.cap = sizeof(g_blk);
    k.at = NT_SPAWN_VEC + 8u * (NT_SPAWN_ARGS + NT_SPAWN_ENVS + 2u);   /* header and vectors first */
    for (i = 0; path[i] && k.at + 1u < k.cap; i++) {
        k.b[k.at++] = (uint8_t)path[i];
    }
    k.b[k.at++] = 0;
    hdr[2] = k.at - i - 1u;
    cmd = -1;
    if (spawn_ustr(params, VIBEOS_RUPP_COMMAND_LINE, normalised, &buf, &chars) != 0) {
        ks_unlock_preemptible(&g_spawn_lock);
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    if (buf != 0u && chars != 0u) {
        uint32_t at0 = k.at;

        cmd = spawn_utf8(&k, buf, chars);
        /* -1 is a fault or a line longer than the block; the image path as
         * argv[0] answered both, and a fault is the caller's error (#229). */
        if (cmd < 0 && at0 + 3u * chars + 1u <= k.cap) {
            ks_unlock_preemptible(&g_spawn_lock);
            return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
        }
    }
    nargs = cmd >= 0 ? vibeos_nt_spawn_split(k.b, (uint32_t)cmd, args, NT_SPAWN_ARGS) : 0u;
    if (nargs == 0u) {
        args[0] = (uint32_t)hdr[2];   /* no command line: the image's path is argv[0] */
        nargs = 1;
    }
    st = spawn_carried(&k, params, normalised, &vec[NT_SPAWN_ARGS + 1u], &envs, &pid_at);
    if (st != VIBEOS_STATUS_SUCCESS) {
        ks_unlock_preemptible(&g_spawn_lock);
        return NT_STATUS(st);
    }
    /* The environment: NAME=value strings, each ended by a NUL, the block by
     * an empty one. */
    if (env) {
        uint64_t at = env;

        while (envs < NT_SPAWN_ENVS) {
            uint32_t n = 0;
            uint16_t c = 1;
            long o;

            int fault = 0;

            while (n < 4096u && c) {
                if (nt_copy_in(&c, at + 2u * n, 2u) != 0) {
                    fault = 1;
                    break;
                }
                if (c) {
                    n++;
                }
            }
            if (fault) {
                /* Not the end of the block: an access violation (#229). */
                ks_unlock_preemptible(&g_spawn_lock);
                return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
            }
            if (n == 0u || c != 0u || (o = spawn_utf8(&k, at, n)) < 0) {
                break;
            }
            vec[NT_SPAWN_ARGS + 1u + envs++] = (uint64_t)o;
            at += 2u * (n + 1u);
        }
    }
    st = nt_alloc_rw(NT_SPAWN_BYTES, &base);
    if (st != VIBEOS_STATUS_SUCCESS) {
        ks_unlock_preemptible(&g_spawn_lock);
        return NT_STATUS(st);
    }
    hdr[0] = NT_SPAWN_MAGIC;
    hdr[1] = ks_id(ks_current())->tgid;
    hdr[2] += base;
    hdr[3] = base + NT_SPAWN_VEC;                              /* argv */
    hdr[4] = base + NT_SPAWN_VEC + 8u * (NT_SPAWN_ARGS + 1u);  /* envp */
    hdr[9] = base + pid_at;
    for (i = 0; i < NT_SPAWN_ARGS + 1u; i++) {
        vec[i] = i < nargs ? base + args[i] : 0u;
    }
    for (i = 0; i < envs; i++) {
        vec[NT_SPAWN_ARGS + 1u + i] += base;
    }
    vec[NT_SPAWN_ARGS + 1u + envs] = 0;
    for (i = 0; i < NT_SPAWN_HDR; i++) {
        *(uint64_t *)(void *)&k.b[8u * i] = hdr[i];
    }
    for (i = 0; i < NT_SPAWN_ARGS + NT_SPAWN_ENVS + 2u; i++) {
        *(uint64_t *)(void *)&k.b[NT_SPAWN_VEC + 8u * i] = (i <= NT_SPAWN_ARGS + envs + 1u) ? vec[i] : 0u;
    }
    if (nt_copy_out(base, k.b, k.at) != 0) {
        ks_unlock_preemptible(&g_spawn_lock);
        nt_free_alloc(base, NT_SPAWN_BYTES);
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    ks_unlock_preemptible(&g_spawn_lock);
    /* The child starts in ntdll, on a stack below the parent's own - its copy
     * of it, which nothing else in the child will use again. */
    st = nt_job_child_admit((pflags & NT_PROCESS_CREATE_FLAGS_BREAKAWAY) != 0u, &job);
    if (st != VIBEOS_STATUS_SUCCESS) {
        nt_free_alloc(base, NT_SPAWN_BYTES);
        return NT_STATUS(st);
    }
    pid = vibeos_linux_fork_win64(frame, self->entry, ((ks_regs_sp(frame) - 4096u) & ~0xFull) - 8u,
                                  NT_SPAWN_ENTRY_MARK, base, 0);
    if (pid < 0) {
        nt_job_child_join(job, -1, 0);
        nt_free_alloc(base, NT_SPAWN_BYTES);
        (void)nt_copy_out(ph, &h, 8u);
        return NT_STATUS(nt_status_of_errno(pid));
    }
    ks_irq_off();
    ks_lock(ks_sched_lock(), __func__);
    slot = ks_task_by_pid((uint32_t)pid);
    seq = slot >= 0 ? ks_seq(slot) : 0u;
    ks_unlock(ks_sched_lock());
    ks_irq_on();
    st = slot >= 0 ? spawn_wait(slot, seq) : VIBEOS_STATUS_PROCESS_IS_TERMINATING;
    nt_free_alloc(base, NT_SPAWN_BYTES);
    (void)nt_copy_out(ph, &h, 8u);
    /* In its job before it runs an instruction: it could have started others. */
    nt_job_child_join(job, st == VIBEOS_STATUS_SUCCESS ? slot : -1, seq);
    if (st != VIBEOS_STATUS_SUCCESS) {
        if (slot >= 0 && st == VIBEOS_STATUS_THREAD_IS_TERMINATING) {
            nt_process_end(slot, seq, st);   /* nobody will let it go */
        }
        vibeos_linux_reap((uint32_t)pid);
        return NT_STATUS(st);
    }
    if ((tflags & NT_THREAD_CREATE_SUSPENDED) == 0u) {
        nt_thread_let_go(slot, seq);
    }
    child = slot;
    r = nt_create_common(&g_nt_process_ops, ph, paccess ? paccess : NT_PROCESS_ALL_ACCESS, 0, 0,
                         process_init, &slot);
    /* A child nobody has a handle to is one nobody asked for: the caller is
     * told there is none, and it ran on all the same (M-293). */
    if (r != NT_STATUS(VIBEOS_STATUS_SUCCESS)) {
        nt_process_end(child, seq, (uint32_t)r);
        return r;
    }
    if (th) {
        st = nt_thread_handle_for(slot, taccess ? taccess : NT_PROCESS_ALL_ACCESS, th);
        if (st != VIBEOS_STATUS_SUCCESS) {
            nt_process_end(child, seq, st);
            if (nt_copy_in(&h, ph, 8u) == 0) {
                (void)nt_close_handle(h);
            }
            h = 0;
            (void)nt_copy_out(ph, &h, 8u);
            return NT_STATUS(st);
        }
    }
    spawn_extra_done(&extra, slot, info);
    return NT_STATUS(VIBEOS_STATUS_SUCCESS);
}

/* NtQueryInformationProcess(Process, Class, Buffer, Length, ReturnLength).
 * ProcessBasicInformation only, in W1; any other class is
 * STATUS_INVALID_INFO_CLASS, which a program asking about a class it does not
 * need takes in its stride. A length that is not the structure's is
 * STATUS_INFO_LENGTH_MISMATCH, with nothing written - Windows' rule for this
 * class. */
/* What each class but the basic one answers with, 0 for one not answered. The
 * two names are as long as they are. */
#define NT_PI_TIMES        4u
#define NT_PI_DEBUG_PORT   7u
#define NT_PI_PRIORITY     18u
#define NT_PI_HANDLE_COUNT 20u
#define NT_PI_SESSION      24u
#define NT_PI_WOW64        26u
#define NT_PI_IMAGE        27u
#define NT_PI_IMAGE_WIN32  43u

static uint32_t process_class_size(uint32_t cls) {
    switch (cls) {
        case NT_PI_TIMES: return 32u;
        case NT_PI_DEBUG_PORT:
        case NT_PI_WOW64: return 8u;
        case NT_PI_PRIORITY: return 2u;
        case NT_PI_HANDLE_COUNT:
        case NT_PI_SESSION: return 4u;
        case NT_PI_IMAGE:
        case NT_PI_IMAGE_WIN32: return 16u;
        default: return 0u;
    }
}

static void pi_put(uint8_t *b, uint32_t at, uint64_t v, uint32_t n) {
    uint32_t i;

    for (i = 0; i < n; i++) {
        b[at + i] = (uint8_t)(v >> (8u * i));
    }
}

/* How many handles a process has open. One that has ended has none. */
static uint32_t process_handles(uint64_t process) {
    vibeos_procstate_t *ps = 0;
    uint32_t n = 0;
    int fd;

    if (nt_process_ps_get(process, 0, &ps) != VIBEOS_STATUS_SUCCESS) {
        return 0;
    }
    ks_lock(&ps->files_lock, __func__);
    for (fd = vibeos_fdtable_highest(&ps->files); fd >= 0; fd--) {
        n += vibeos_fdtable_get(&ps->files, (uint64_t)fd) != 0;
    }
    ks_unlock(&ps->files_lock);
    ks_procstate_put(ps);
    return n;
}

/* The classes past the basic one (WO-015). There is one session, no 32-bit
 * process and no debugger. */
static long nt_query_process_more(uint64_t process, uint32_t cls, uint64_t buf, uint32_t len, uint64_t ret_len) {
    uint8_t b[16u + 2u * (VIBEOS_PATH_MAX + 24u) + 2u];
    uint32_t need = process_class_size(cls), i, st, n;
    int name = cls == NT_PI_IMAGE || cls == NT_PI_IMAGE_WIN32, live;
    process_view_t v;

    if (need == 0u) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_INFO_CLASS);
    }
    if (name ? len < need : len != need) {
        return NT_STATUS(VIBEOS_STATUS_INFO_LENGTH_MISMATCH);
    }
    st = process_view(process, NT_PROCESS_QUERY_LIMITED, &v);
    if (st == VIBEOS_STATUS_ACCESS_DENIED || (st == VIBEOS_STATUS_SUCCESS && cls == NT_PI_DEBUG_PORT)) {
        if (st == VIBEOS_STATUS_SUCCESS) {
            process_unview(&v);
        }
        st = process_view(process, NT_PROCESS_QUERY_INFORMATION, &v);
    }
    if (st != VIBEOS_STATUS_SUCCESS) {
        return NT_STATUS(st);
    }
    for (i = 0; i < sizeof(b); i++) {
        b[i] = 0;
    }
    if (cls == NT_PI_TIMES) {
        uint64_t created, all, user = 0;

        /* Of the slot while it is still that process; one that is gone has
         * no times left to tell. */
        ks_lock(ks_sched_lock(), __func__);
        live = ks_seq(v.slot) == v.seq;
        created = live ? ks_id(v.slot)->start_tick : 0u;
        all = live ? vibeos_linux_cpu(v.slot, 1, &user) : 0u;
        ks_unlock(ks_sched_lock());
        pi_put(b, 0, live ? nt_ticks_to_filetime(created) : 0u, 8u);
        pi_put(b, 16, nt_ticks_to_100ns(all - user), 8u);
        pi_put(b, 24, nt_ticks_to_100ns(user), 8u);
    } else if (cls == NT_PI_PRIORITY) {
        b[1] = 2u;   /* PROCESS_PRIOCLASS_NORMAL */
    } else if (cls == NT_PI_HANDLE_COUNT) {
        pi_put(b, 0, v.ended ? 0u : process_handles(process), 4u);
    } else if (name) {
        char exe[VIBEOS_PATH_MAX];

        ks_lock(ks_sched_lock(), __func__);
        live = !v.ended && ks_seq(v.slot) == v.seq;
        for (i = 0; live && i + 1u < sizeof(exe) && ks_image(v.slot)->exe_path[i]; i++) {
            exe[i] = ks_image(v.slot)->exe_path[i];
        }
        exe[i < sizeof(exe) ? i : 0u] = 0;
        ks_unlock(ks_sched_lock());
        if (!live) {
            exe[0] = 0;
        }
        n = nt_image_name(exe, cls == NT_PI_IMAGE_WIN32, b + 16, (uint32_t)sizeof(b) - 18u);
        need = 16u + n + 2u;
        pi_put(b, 0, n, 2u);
        pi_put(b, 2, n + 2u, 2u);
        pi_put(b, 8, buf + 16u, 8u);
    }
    process_unview(&v);
    if (ret_len != 0u && nt_copy_out(ret_len, &need, sizeof(need)) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    if (len < need) {
        return NT_STATUS(VIBEOS_STATUS_INFO_LENGTH_MISMATCH);
    }
    return NT_STATUS(nt_copy_out(buf, b, need) != 0 ? VIBEOS_STATUS_ACCESS_VIOLATION : VIBEOS_STATUS_SUCCESS);
}

static long nt_query_information_process(uint64_t process, uint64_t cls, uint64_t buf,
                                         uint64_t len, uint64_t ret_len) {
    vibeos_nt_process_basic_t pbi;
    uint32_t got = (uint32_t)sizeof(pbi);
    process_view_t v;
    uint32_t i, st;

    if ((uint32_t)cls != VIBEOS_NT_PROCESS_BASIC_INFORMATION) {
        return nt_query_process_more(process, (uint32_t)cls, buf, (uint32_t)len, ret_len);
    }
    if ((uint32_t)len != sizeof(pbi)) {
        return NT_STATUS(VIBEOS_STATUS_INFO_LENGTH_MISMATCH);
    }
    /* PROCESS_QUERY_LIMITED_INFORMATION is enough for this class, and
     * QUERY_INFORMATION implies it (kernel32:process's test_process_info). */
    st = process_view(process, NT_PROCESS_QUERY_LIMITED, &v);
    if (st == VIBEOS_STATUS_ACCESS_DENIED) {
        st = process_view(process, NT_PROCESS_QUERY_INFORMATION, &v);
    }
    if (st != VIBEOS_STATUS_SUCCESS) {
        return NT_STATUS(st);
    }
    for (i = 0; i < sizeof(pbi); i++) {
        ((uint8_t *)&pbi)[i] = 0;
    }
    pbi.exit_status = v.exit_code;   /* STATUS_PENDING while it runs */
    /* Another process's PEB is at the address every process's is. */
    pbi.peb = ks_image(ks_current())->start_arg;
    pbi.affinity_mask = ks_cpus_online_mask();
    pbi.base_priority = 8u;     /* NORMAL_PRIORITY_CLASS's base */
    pbi.unique_process_id = v.pid;
    pbi.inherited_from_pid = v.ppid;
    process_unview(&v);
    /* The buffer was judged by the row; the copy is fault-safe for the sibling
     * that unmaps it in between. */
    if (nt_copy_out(buf, &pbi, sizeof(pbi)) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    if (ret_len != 0u &&
        nt_copy_out(ret_len, &got, sizeof(got)) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    return NT_STATUS(VIBEOS_STATUS_SUCCESS);
}

#define NT_PROCESS_SERVICES(X) \
    X(VIBEOS_NT_NR_NtTerminateProcess, NtTerminateProcess, EXIT_GROUP, NOPTR, \
      nt_terminate_process(ARG(0), NT_ARG32(1))) \
    X(VIBEOS_NT_NR_NtQueryInformationProcess, NtQueryInformationProcess, IDENTITY_GET, \
      PTRS(NT_OUT_BUF(2, 3), OUT_OPT(4, 4)), \
      nt_query_information_process(ARG(0), NT_ARG32(1), ARG(2), NT_ARG32(3), ARG(4))) \
    X(VIBEOS_NT_NR_NtOpenProcess, NtOpenProcess, IDENTITY_GET, PTRS(OUT(0, 8)), \
      nt_open_process(ARG(0), NT_ARG32(1), ARG(3))) \
    X(VIBEOS_NT_NR_NtCreateUserProcess, NtCreateUserProcess, EXEC, PTRS(OUT(0, 8)), \
      nt_create_user_process(FRAME, ARG(0), ARG(1), NT_ARG32(2), NT_ARG32(3), NT_ARG32(6), NT_ARG32(7), \
                             ARG(8), ARG(9), ARG(10)))

NT_DEFINE_SERVICES(process, NT_PROCESS_SERVICES)
