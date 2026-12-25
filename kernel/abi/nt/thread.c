/* SPDX-License-Identifier: GPL-3.0-or-later */
/* NT personality: threads (docs/abi/windows.md W5).
 *
 * An NT thread is a task in its process, made through the same door a Linux
 * thread is - a slot, a kernel stack, the process state shared - with what
 * Windows gives a thread on top: a TEB and a stack of its own in the process's
 * memory, made by the kernel, and a start in ntdll. The first thread starts at
 * ntdll's entry with the PEB in rcx; a later one at the same entry with rcx
 * zero and the routine and its parameter in rdx and r8, so the kernel needs
 * to know no export of ntdll.
 *
 * A thread's handle is an object of its own: waited on, signalled when the
 * thread ends, and asked for an exit code after the slot has gone to somebody
 * else. So it keeps the code itself and names the thread by slot and tenancy,
 * never by the slot alone. */

#include "nt_internal.h"
#include "vibeos/linux_exports.h"

#define NT_THREAD_ALL_ACCESS        0x001FFFFFu
#define NT_THREAD_TERMINATE         0x0001u
#define NT_THREAD_CREATE_SUSPENDED  0x0001u   /* NtCreateThreadEx's flag   */
#define NT_PROCESS_CREATE_THREAD    0x0002u   /* a thread made in it       */
#define NT_THREAD_STACK_COMMIT      0x2000u           /* the least a thread starts with */
#define NT_THREAD_STACK_DEFAULT     (1024u * 1024u)   /* Windows' default reserve */
#define NT_THREAD_STACK_MAX         0x100000000ull
#define NT_STILL_ACTIVE             0x00000103u       /* STATUS_PENDING         */
#define NT_THREAD_HIDE_FROM_DEBUGGER 0x0004u
#define NT_THREAD_SKIP_ATTACH       0x0002u   /* accepted and taken as asked: */
#define NT_THREAD_LOADER_WORKER     0x0010u   /* no DLL is told of a thread   */
#define NT_THREAD_SKIP_LOADER_INIT  0x0020u   /* here yet, nor is there a     */
#define NT_THREAD_BYPASS_SECURITY   0x0040u   /* loader to keep it from       */
#define NT_THREAD_QUERY_INFORMATION 0x0040u
#define NT_THREAD_QUERY_LIMITED     0x0800u
#define NT_THREAD_SET_INFORMATION   0x0020u
#define NT_THREAD_SET_LIMITED       0x0400u
#define NT_THREAD_SUSPEND_RESUME    0x0002u
#define NT_THREAD_GET_CONTEXT       0x0008u
#define NT_THREAD_SET_CONTEXT       0x0010u
#define NT_THREAD_ALERT             0x0004u
#define NT_MAXIMUM_SUSPEND_COUNT    127u

/* ---- the thread type ----------------------------------------------------------------- */

/* Has the thread ended? Its own record says so when it ended through
 * NtTerminateThread; a slot that is not the tenancy the object names, or is
 * dying, says so for a thread that ended any other way - its process killed. */
static int thread_ended(const nt_ob_t *o) {
    vibeos_task_state_t s;

    if (o->u.th.ended) {
        return 1;
    }
    if (o->u.th.slot < 0) {
        return 0;   /* made, not yet started */
    }
    s = vibeos_task_state((uint32_t)o->u.th.slot);
    return ks_seq(o->u.th.slot) != o->u.th.seq || s == VIBEOS_TASK_ZOMBIE || s == VIBEOS_TASK_FREE;
}

static int thread_signaled(nt_ob_t *o, uint32_t tid) {
    (void)tid;
    return thread_ended(o);
}

static uint32_t thread_acquire(nt_ob_t *o, uint32_t tid) {
    (void)o;
    (void)tid;
    return 0;   /* an ended thread stays signalled for every waiter */
}

static const nt_type_t g_thread_type = {
    "Thread",
    NT_THREAD_ALL_ACCESS,
    0x00020048u,   /* GENERIC_READ: READ_CONTROL, GET_CONTEXT, QUERY_INFORMATION  */
    0x00020037u,   /* GENERIC_WRITE: READ_CONTROL, TERMINATE, SUSPEND_RESUME,
                    * SET_INFORMATION, SET_CONTEXT                                  */
    0x00120000u,   /* GENERIC_EXECUTE: READ_CONTROL, SYNCHRONIZE                   */
    thread_signaled,
    thread_acquire,
    0,
};

const vibeos_file_ops_t g_nt_thread_ops = {
    .name = "nt-thread",
    .release = nt_ob_release,
    .nt_type = &g_thread_type,
};

static void thread_init(nt_ob_t *o, const void *ctx) {
    (void)ctx;
    o->u.th.slot = -1;
    o->u.th.seq = 0;
    o->u.th.tid = 0;
    o->u.th.pid = 0;
    o->u.th.teb = 0;
    o->u.th.exit_code = NT_STILL_ACTIVE;
    o->u.th.ended = 0;
}

typedef struct {
    int slot;
    uint32_t seq;
    uint32_t code;
} thread_exit_t;

static void thread_mark(nt_ob_t *o, void *ctx) {
    const thread_exit_t *e = (const thread_exit_t *)ctx;

    if (o->u.th.slot == e->slot && o->u.th.seq == e->seq && !o->u.th.ended) {
        o->u.th.exit_code = e->code;
        o->u.th.ended = 1;
    }
}

typedef struct {
    int slot;
} thread_of_slot_t;

static void thread_init_slot(nt_ob_t *o, const void *ctx) {
    int slot = ((const thread_of_slot_t *)ctx)->slot;

    thread_init(o, 0);
    o->u.th.slot = slot;
    o->u.th.seq = ks_seq(slot);
    o->u.th.tid = ks_id(slot)->pid;
    o->u.th.pid = ks_id(slot)->tgid;
}

uint32_t nt_thread_self(vibeos_file_t **out) {
    thread_of_slot_t c;
    int existed;

    c.slot = ks_current();
    return nt_ob_create(&g_nt_thread_ops, 0, 0, out, &existed, thread_init_slot, &c);
}

uint32_t nt_thread_handle_for(int slot, uint32_t want, uint64_t out) {
    thread_of_slot_t c;

    c.slot = slot;
    return (uint32_t)nt_create_common(&g_nt_thread_ops, out, want, 0, 0, thread_init_slot, &c);
}

/* Every thread object naming the calling thread is told how it ended. */
static void thread_record_exit(uint32_t code) {
    thread_exit_t e;

    e.slot = ks_current();
    e.seq = ks_seq(e.slot);
    e.code = code;
    nt_ob_lock();
    nt_ob_each(&g_nt_thread_ops, thread_mark, &e);
    nt_ob_unlock();
}

/* The live threads of the process `me` belongs to, itself included: a thread
 * that has ended - a zombie leader too - does not count. */
static uint32_t threads_in_process(int me) {
    uint32_t i, n = 0, tgid = ks_id(me)->tgid;

    for (i = 0; i < ks_slots(); i++) {
        vibeos_task_state_t s = vibeos_task_state(i);

        if (s != VIBEOS_TASK_FREE && s != VIBEOS_TASK_ZOMBIE && s != VIBEOS_TASK_SETUP &&
            ks_id((int)i)->is_user && ks_id((int)i)->tgid == tgid) {
            n++;
        }
    }
    return n;
}

/* ---- creating one ---------------------------------------------------------------------- */

/* The TEB the new thread finds through %gs: the fields the first thread's
 * carries (vibeos_nt_build_blocks), its own stack and ids. A status. */
static uint32_t thread_teb(nt_mm_t *m, uint64_t teb, uint64_t peb, uint64_t stack_lo,
                           uint64_t stack_hi, uint32_t pid, uint32_t tid) {
    struct {
        uint64_t at;
        uint64_t v;
    } f[] = {
        { VIBEOS_TEB_STACK_BASE, stack_hi },
        { VIBEOS_TEB_STACK_LIMIT, stack_lo },
        { VIBEOS_TEB_SELF, teb },
        { VIBEOS_TEB_CLIENT_PROCESS, pid },
        { VIBEOS_TEB_CLIENT_THREAD, tid },
        { VIBEOS_TEB_PEB, peb },
        { VIBEOS_TEB_DEALLOCATION_STACK, stack_lo },
    };
    uint32_t i;

    for (i = 0; i < sizeof(f) / sizeof(f[0]); i++) {
        if (nt_mm_write(m, teb + f[i].at, &f[i].v, 8u) != VIBEOS_STATUS_SUCCESS) {
            return VIBEOS_STATUS_NO_MEMORY;
        }
    }
    return VIBEOS_STATUS_SUCCESS;
}

/* Give back a slot that never ran: the stack and process reference too, if it
 * got that far. As Linux's clone unwinds (#141). */
static void thread_unwind(int idx, int with_ps) {
    vibeos_procstate_t *ps = ks_ps(idx);

    if (with_ps && ps) {
        (void)__atomic_sub_fetch(&ps->files_users, 1u, __ATOMIC_ACQ_REL);
        ks_procstate_put(ps);
        ks_set_ps(idx, 0);
    }
    ks_free_kstack(idx);
    (void)ks_set_state(idx, VIBEOS_TASK_FREE, __func__);
}

/* The thread proper: a task in the process `m` holds - the caller's, or
 * another (W7 step 2) - started at that process's ntdll entry with (0, start,
 * param), on `stack_top`, with `teb` as its %gs. It joins the process through
 * a task of it, whose tenancy is asked again as the registers are taken
 * (ks_thread_regs_of): a process that ended meanwhile gets no thread. Its slot
 * and tenancy in *slot and *seq, its id in *tid. A status. */
static uint32_t thread_spawn_body(nt_mm_t *m, ks_regs_t *frame, uint64_t start, uint64_t param,
                             uint64_t stack_top, uint64_t teb, int suspended, int *slot,
                             uint32_t *seq, uint32_t *tid) {
    int me = ks_current(), idx;
    vibeos_procstate_t *ps = m->ps;
    vibeos_task_t *child, *parent = ks_id(m->slot);
    const vibeos_image_t *img = ks_image(m->slot);
    uint64_t entry = img ? img->entry : 0u;   /* ntdll's: where every thread starts */
    const uint64_t peb = img ? img->start_arg : 0u;

    if (!ps || entry == 0u) {
        return VIBEOS_STATUS_INVALID_PARAMETER;
    }
    /* RLIMIT_NPROC is asked by the caller, thread_spawn below, which holds
     * a place for the whole creation (issue #188). */
    idx = ks_task_alloc_for_user("NtCreateThreadEx");
    if (idx < 0) {
        return VIBEOS_STATUS_INSUFFICIENT_RESOURCES;
    }
    if (ks_alloc_kstack(idx) != 0) {
        (void)ks_set_state(idx, VIBEOS_TASK_FREE, __func__);
        return VIBEOS_STATUS_NO_MEMORY;
    }
    ks_set_ps(idx, ps);
    (void)__atomic_add_fetch(&ps->refs, 1u, __ATOMIC_ACQ_REL);
    (void)__atomic_add_fetch(&ps->files_users, 1u, __ATOMIC_ACQ_REL);
    if (ks_thread_regs_of(idx, m->slot, m->seq, frame, stack_top) != 0) {
        thread_unwind(idx, 1);
        return VIBEOS_STATUS_PROCESS_IS_TERMINATING;
    }
    if (ks_task_start_win64(idx, entry, stack_top, 0u, start, param) != 0 || ks_gs_set(idx, teb) != 0) {
        thread_unwind(idx, 1);
        return VIBEOS_STATUS_INVALID_PARAMETER;
    }
    child = ks_id(idx);
    linux_cpu_begin(idx);
    child->pid = ks_next_pid();
    /* The process's ids from the task they were taken through, while that
     * task is still the one asked for: ks_thread_regs_of checked its tenancy
     * and let the lock go, and an exit and a reuse after it would give the
     * new thread this process's memory under another process's ids (#190). */
    ks_lock(ks_sched_lock(), __func__);
    if (ks_seq(m->slot) != m->seq) {
        ks_unlock(ks_sched_lock());
        thread_unwind(idx, 1);
        return VIBEOS_STATUS_PROCESS_IS_TERMINATING;
    }
    child->tgid = parent->tgid;
    child->ppid = parent->ppid;
    child->nt_creator = parent->nt_creator;
    child->pgid = parent->pgid;
    child->sid = parent->sid;
    /* The creator's mask, when it is a thread of the same process; a thread
     * made from outside starts with nothing blocked, as Windows has no mask.
     * Read here, under the lock that checked the creator is still m->seq:
     * after it the slot may be somebody else's (#271). */
    child->sig_blocked = m->slot == me ? parent->sig_blocked : 0u;
    ks_unlock(ks_sched_lock());
    child->is_thread = 1;
    child->is_user = 1;
    child->signal_stopped = 0;
    child->stop_sig = 0;
    child->stop_report = 0;
    child->exit_code = 0;
    child->exit_signal = 0;
    child->clear_child_tid = 0;
    child->robust_head = 0;
    child->sig_pending = 0;
    child->sig_saved_valid = 0;
    child->sas_sp = 0;
    child->sas_size = 0;
    child->sas_flags = 0;
    child->start_tick = ks_ticks();
    child->nt_suspend = suspended ? 1u : 0u;   /* SETUP until a resume takes it to zero */
    if (thread_teb(m, teb, peb, 0u, 0u, parent->tgid, child->pid) !=
        VIBEOS_STATUS_SUCCESS) {
        thread_unwind(idx, 1);
        return VIBEOS_STATUS_NO_MEMORY;
    }
    *slot = idx;
    *seq = ks_seq(idx);
    *tid = child->pid;
    child->held = suspended ? 1u : 0u;   /* whole now: an exit_group may start it to end it */
    return VIBEOS_STATUS_SUCCESS;
}

/* RLIMIT_NPROC, as Linux's clone asks it: an NT thread is a task of the
 * user's like any other (v8 review, M-134), and the place is held from the
 * check until the thread is counted or gone (issue #188). */
static uint32_t thread_spawn(nt_mm_t *m, ks_regs_t *frame, uint64_t start, uint64_t param,
                             uint64_t stack_top, uint64_t teb, int suspended, int *slot,
                             uint32_t *seq, uint32_t *tid) {
    uint32_t ticket, st;

    if (vibeos_linux_nproc_take(&ticket) != 0) {
        return VIBEOS_STATUS_INSUFFICIENT_RESOURCES;
    }
    st = thread_spawn_body(m, frame, start, param, stack_top, teb, suspended, slot, seq, tid);
    vibeos_linux_nproc_give(ticket);
    return st;
}

/* The work both create services share, once their arguments are read. The
 * handle is made first, so a thread is never running without one to report
 * it; its memory next; the task last, and only then made runnable. */
static uint32_t thread_terminate_other(uint64_t h, uint32_t status);
static uint32_t thread_terminate_obj(vibeos_file_t *f, uint32_t status);
static long thread_create(ks_regs_t *frame, uint64_t out, uint32_t want, uint64_t oa, uint64_t process,
                          uint64_t start, uint64_t param, int suspended, int hidden, uint64_t zero_bits,
                          uint64_t commit, uint64_t reserve, uint64_t client_u) {
    vibeos_file_t *f = 0;
    nt_ob_t *o;
    uint64_t h = 0, teb = 0, stack = 0, top;
    uint32_t st, seq = 0, tid = 0;
    nt_mm_t m = NT_MM_NONE;
    uint32_t pid;
    int idx = -1, orphan = 0;
    long r;

    /* The routine is the target's to have mapped; only the caller's own
     * address is judged here. Another process's is the thread's to fault on:
     * Windows makes a thread at 0xdeadbeef there (kernel32:process's
     * test_TerminateProcess), and ntdll's entry is what the task starts at. */
    if (start == 0u || (process == VIBEOS_NT_CURRENT_PROCESS && !nt_user_ok(start, 1u, 0))) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    st = nt_mm_get(process, NT_PROCESS_CREATE_THREAD, &m);
    if (st != VIBEOS_STATUS_SUCCESS) {
        return NT_STATUS(st);
    }
    pid = ks_id(m.slot)->tgid;
    r = nt_create_common_obj(&g_nt_thread_ops, out, want, oa, 0, thread_init, 0, &f, &h);
    if (r != NT_STATUS(VIBEOS_STATUS_SUCCESS)) {
        nt_mm_put(&m);
        return r;
    }
    if (f->ops != &g_nt_thread_ops) {
        vibeos_file_put(f);
        nt_mm_put(&m);
        return NT_STATUS(VIBEOS_STATUS_OBJECT_TYPE_MISMATCH);
    }
    if (commit > NT_THREAD_STACK_MAX || reserve > NT_THREAD_STACK_MAX) {
        st = VIBEOS_STATUS_NO_MEMORY;   /* and no sum below can wrap */
        commit = reserve = 0;
    }
    commit = (commit + 0xFFFu) & ~0xFFFull;
    commit = commit < NT_THREAD_STACK_COMMIT ? NT_THREAD_STACK_COMMIT : commit;
    reserve = reserve ? (reserve + 0xFFFFu) & ~0xFFFFull : NT_THREAD_STACK_DEFAULT;
    if (commit >= reserve) {   /* no room for a guard: whole megabytes, as Windows rounds it */
        reserve = (commit + 0xFFFFFu) & ~0xFFFFFull;
    }
    if (st == VIBEOS_STATUS_SUCCESS) {
        st = nt_mm_alloc_rw(&m, VIBEOS_TEB_PAGES * 4096u, &teb);
    }
    if (st == VIBEOS_STATUS_SUCCESS) {
        st = nt_mm_alloc_stack(&m, zero_bits, reserve, commit, &stack);
    }
    top = stack + reserve - 0x28u;   /* a call's frame: aligned to 16 once the return is pushed */
    if (st == VIBEOS_STATUS_SUCCESS) {
        st = thread_spawn(&m, frame, start, param, top, teb, suspended, &idx, &seq, &tid);
    }
    if (st == VIBEOS_STATUS_SUCCESS) {
        /* The stack's own range, now that it is known. */
        uint64_t lo = stack, hi = stack + reserve, limit = hi - commit;

        uint32_t ws = nt_mm_write(&m, teb + VIBEOS_TEB_STACK_BASE, &hi, 8u);

        if (ws == VIBEOS_STATUS_SUCCESS) {
            ws = nt_mm_write(&m, teb + VIBEOS_TEB_STACK_LIMIT, &limit, 8u);
        }
        if (ws == VIBEOS_STATUS_SUCCESS) {
            ws = nt_mm_write(&m, teb + VIBEOS_TEB_DEALLOCATION_STACK, &lo, 8u);
        }
        /* A TEB that does not say where its stack is must not run (#270):
         * the thread exists and is ended below, as a failed client-id copy
         * ends it, and the caller is told. */
        if (ws != VIBEOS_STATUS_SUCCESS) {
            st = ws;
            suspended = 1;
            orphan = 1;
        }
        nt_ob_lock();
        o = nt_ob_of(f);
        o->u.th.slot = idx;
        o->u.th.seq = seq;
        o->u.th.tid = tid;
        o->u.th.pid = pid;
        o->u.th.teb = teb;
        o->u.th.start = start;
        o->u.th.hidden = hidden;
        nt_ob_unlock();
        if (client_u != 0u) {
            uint64_t cid[2];

            cid[0] = pid;
            cid[1] = tid;
            if (!orphan && nt_copy_out(client_u, cid, sizeof(cid)) != 0) {
                /* The thread exists and must not run as though the call
                 * succeeded (#231): it stays unstarted and is ended below,
                 * as NtTerminateThread ends another, and the caller told. */
                st = VIBEOS_STATUS_ACCESS_VIOLATION;
                suspended = 1;
                orphan = 1;
            }
        }
        if (!suspended) {
            /* Under the scheduler's lock, against an exit already sweeping
             * the process (issue #190): as clone_thread publishes. */
            ks_lock(ks_sched_lock(), __func__);
            if (__atomic_load_n(&ks_ps(idx)->exit_group, __ATOMIC_ACQUIRE) != 0u) {
                (void)ks_signal_raise(idx, VIBEOS_SIGKILL);
            }
            (void)ks_set_state(idx, VIBEOS_TASK_READY, __func__);
            ks_mark_ready(idx, "NtCreateThreadEx");
            ks_unlock(ks_sched_lock());
        }
    } else {
        if (stack) {
            nt_mm_free(&m, stack, reserve);
        }
        if (teb) {
            nt_mm_free(&m, teb, VIBEOS_TEB_PAGES * 4096u);
        }
    }
    nt_mm_put(&m);
    if (orphan) {
        (void)thread_terminate_obj(f, VIBEOS_STATUS_ACCESS_VIOLATION);   /* this one (M-175) */
    }
    if (st != VIBEOS_STATUS_SUCCESS) {
        /* Its own handle, if the number still names it: a sibling may have
         * closed it and been given the number for something else (M-175). */
        nt_handle_uninstall_in(ks_ps(ks_current()), h, f);
    }
    vibeos_file_put(f);
    if (st != VIBEOS_STATUS_SUCCESS) {
        return NT_STATUS(st);
    }
    return NT_STATUS(VIBEOS_STATUS_SUCCESS);
}

/* NtCreateThreadEx(ThreadHandle, DesiredAccess, ObjectAttributes, ProcessHandle,
 * StartRoutine, Argument, CreateFlags, ZeroBits, StackSize, MaximumStackSize,
 * AttributeList). The stack is MaximumStackSize of address space, a megabyte if
 * that is zero, with StackSize committed at its top and a guard page below that
 * moves down as the stack grows (WO-120); the attribute list - client id, TEB address -
 * is read for the client id only. */
static long nt_create_thread_ex(ks_regs_t *frame, uint64_t out, uint64_t want, uint64_t oa,
                                uint64_t process, uint64_t start, uint64_t param, uint64_t flags,
                                uint64_t zero_bits, uint64_t stack_size, uint64_t max_stack) {
    if ((flags & ~(uint64_t)(NT_THREAD_CREATE_SUSPENDED | NT_THREAD_HIDE_FROM_DEBUGGER |
                             NT_THREAD_SKIP_ATTACH | NT_THREAD_LOADER_WORKER |
                             NT_THREAD_SKIP_LOADER_INIT | NT_THREAD_BYPASS_SECURITY)) != 0u) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER);
    }
    if (zero_bits > 21u && zero_bits < 32u) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER_3);
    }
    return thread_create(frame, out, (uint32_t)want, oa, process, start, param,
                         (flags & NT_THREAD_CREATE_SUSPENDED) != 0u,
                         (flags & NT_THREAD_HIDE_FROM_DEBUGGER) != 0u,
                         zero_bits, stack_size, max_stack, 0u);
}

/* NtCreateThread(ThreadHandle, DesiredAccess, ObjectAttributes, ProcessHandle,
 * ClientId, ThreadContext, InitialTeb, CreateSuspended): the older form, which
 * passes a whole CONTEXT. Its rip and rcx are the routine and the argument the
 * Win32 start in kernel32 put there; the stack the caller made is not used -
 * the kernel makes one, as NtCreateThreadEx does. */
static long nt_create_thread(ks_regs_t *frame, uint64_t out, uint64_t want, uint64_t oa,
                             uint64_t process, uint64_t client_u, uint64_t ctx_u,
                             uint64_t suspended) {
    uint64_t rcx = 0, rip = 0;

    if (ctx_u == 0u || nt_copy_in(&rcx, ctx_u + VIBEOS_CONTEXT_RCX, 8u) != 0 ||
        nt_copy_in(&rip, ctx_u + VIBEOS_CONTEXT_RIP, 8u) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    return thread_create(frame, out, (uint32_t)want, oa, process, rip, rcx, suspended != 0u, 0, 0u,
                         0u, 0u, client_u);
}

/* ---- naming one: the calling thread or a handle's --------------------------------------- */

/* What a service knows of the thread a handle names: the pseudo-handle and 0
 * name the caller, anything else must be a thread object granted `need`. */
typedef struct {
    int slot;
    uint32_t seq;
    uint32_t tid;
    uint32_t pid;
    uint64_t teb;
    uint64_t start;
    uint32_t exit_code;
    int ended;
    int hidden;
    vibeos_file_t *f;      /* the object's description, or 0 for the caller */
} thread_view_t;

static void thread_view_fill(thread_view_t *v);

static uint32_t thread_view(uint64_t h, uint32_t need, thread_view_t *v) {
    int me = ks_current();
    uint32_t st;

    v->f = 0;
    if (h == VIBEOS_NT_CURRENT_THREAD) {
        v->slot = me;
        v->seq = ks_seq(me);
        v->tid = ks_id(me)->pid;
        v->pid = ks_id(me)->tgid;
        v->teb = ks_gs_get(me);
        v->start = 0;
        v->exit_code = NT_STILL_ACTIVE;
        v->ended = 0;
        v->hidden = 0;
        return VIBEOS_STATUS_SUCCESS;
    }
    st = nt_handle_ref(h, &g_nt_thread_ops, need, &v->f, 0);
    if (st != VIBEOS_STATUS_SUCCESS) {
        return st;
    }
    thread_view_fill(v);
    return VIBEOS_STATUS_SUCCESS;
}

/* The view of the object `v->f` names, which the caller holds a reference to. */
static void thread_view_fill(thread_view_t *v) {
    nt_ob_t *o;

    nt_ob_lock();
    o = nt_ob_of(v->f);
    v->slot = o->u.th.slot;
    v->seq = o->u.th.seq;
    v->tid = o->u.th.tid;
    v->pid = o->u.th.pid;
    v->teb = o->u.th.teb;
    v->start = o->u.th.start;
    v->exit_code = o->u.th.exit_code;
    v->ended = thread_ended(o);
    v->hidden = (int)o->u.th.hidden;
    nt_ob_unlock();
    if (v->ended && v->exit_code == NT_STILL_ACTIVE) {
        v->exit_code = 0;   /* ended some way that left no code: its process was killed */
    }
}

static void thread_unview(thread_view_t *v) {
    if (v->f) {
        vibeos_file_put(v->f);
    }
}

uint32_t nt_thread_target(uint64_t h, uint32_t need, int *slot, uint32_t *seq) {
    thread_view_t v;
    uint32_t st = thread_view(h, need, &v);

    if (st != VIBEOS_STATUS_SUCCESS) {
        return st;
    }
    st = !v.ended && v.slot >= 0 && ks_seq(v.slot) == v.seq ? VIBEOS_STATUS_SUCCESS
                                                             : VIBEOS_STATUS_THREAD_IS_TERMINATING;
    *slot = v.slot;
    *seq = v.seq;
    thread_unview(&v);
    return st;
}

/* Is the view's thread still the task its slot holds? */
static int thread_live(const thread_view_t *v) {
    return !v->ended && v->slot >= 0 && ks_seq(v->slot) == v->seq;
}

/* Alert the thread the view names, if it is still that thread. The check and
 * the store under the scheduler's lock, which a slot is reused under: between
 * the two, an exit and a spawn used to alert the slot's next tenant (#269). */
static void thread_alert(const thread_view_t *v) {
    ks_lock(ks_sched_lock(), __func__);
    if (thread_live(v)) {
        __atomic_store_n(&ks_id(v->slot)->nt_alerted, 1u, __ATOMIC_RELEASE);
    }
    ks_unlock(ks_sched_lock());
}

/* A thread as it was when it was chosen, read under the scheduler's lock:
 * the handle is made of this and not of whatever holds the slot by the time
 * the object exists. Read afterwards, an exit and a spawn between the choice
 * and the handle gave a handle to the slot's next tenant - another
 * process's thread, past the check that it was this process's (issue #189).
 * A handle to a thread that has gone since says so. */
typedef struct {
    int slot;
    uint32_t seq, tid, pid;
    uint64_t teb;
} thread_seen_t;

static void thread_seen_fill(int slot, thread_seen_t *t) {
    t->slot = slot;
    t->seq = ks_seq(slot);
    t->tid = ks_id(slot)->pid;
    t->pid = ks_id(slot)->tgid;
    t->teb = ks_gs_get(slot);
}

/* A new handle to the thread `t` describes: an object of its own, as
 * NtOpenThread and NtGetNextThread give, with what is known of the thread. */
static long thread_open_slot(const thread_seen_t *t, uint64_t out, uint32_t want, uint64_t oa) {
    vibeos_file_t *f = 0;
    nt_ob_t *o;
    long r = nt_create_common_obj(&g_nt_thread_ops, out, want, oa, 0, thread_init, 0, &f, 0);

    if (r != NT_STATUS(VIBEOS_STATUS_SUCCESS)) {
        return r;
    }
    /* The object this call made, not whatever the handle's word in user
     * memory names by now (M-175). */
    nt_ob_lock();
    o = nt_ob_of(f);
    o->u.th.slot = t->slot;
    o->u.th.seq = t->seq;
    o->u.th.tid = t->tid;
    o->u.th.pid = t->pid;
    o->u.th.teb = t->teb;
    nt_ob_unlock();
    vibeos_file_put(f);
    return NT_STATUS(VIBEOS_STATUS_SUCCESS);
}

/* A live thread by its id, described into `t`, and its process held; -1 for
 * none. */
static int thread_by_tid(uint32_t tid, thread_seen_t *t, vibeos_procstate_t **ps) {
    int slot;
    uint32_t i;

    ks_lock(ks_sched_lock(), __func__);
    slot = ks_task_by_tid(tid);
    /* One made suspended is whole and is a thread, though not started: held
     * in SETUP, which by_tid takes for a slot being filled in. */
    for (i = 0; slot < 0 && i < ks_slots(); i++) {
        if (vibeos_task_state(i) == VIBEOS_TASK_SETUP && ks_id((int)i)->held && ks_id((int)i)->pid == tid) {
            slot = (int)i;
        }
    }
    if (slot >= 0) {
        vibeos_task_state_t s = vibeos_task_state((uint32_t)slot);

        if (!ks_id(slot)->is_user || s == VIBEOS_TASK_ZOMBIE || s == VIBEOS_TASK_FREE) {
            slot = -1;
        } else {
            thread_seen_fill(slot, t);
            *ps = nt_process_hold(slot);
        }
    }
    ks_unlock(ks_sched_lock());
    return slot;
}

/* NtOpenThread(ThreadHandle, DesiredAccess, ObjectAttributes, ClientId): a
 * thread by its id, of this process or of one the caller may open (H-040). */
static long nt_open_thread(uint64_t out, uint64_t want, uint64_t oa, uint64_t client_u) {
    uint64_t cid[2];
    thread_seen_t t;
    vibeos_procstate_t *ps = 0;
    uint32_t st;
    int slot;

    if (client_u == 0u || nt_copy_in(cid, client_u, sizeof(cid)) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    slot = thread_by_tid((uint32_t)cid[1], &t, &ps);
    st = nt_process_judged(ps);
    if (slot >= 0 && t.pid == ks_id(ks_current())->tgid) {
        st = VIBEOS_STATUS_SUCCESS;   /* one's own, whatever its credentials keep */
    }
    if (slot < 0 || (cid[0] != 0u && cid[0] != t.pid)) {
        st = VIBEOS_STATUS_INVALID_CID;
    }
    if (st != VIBEOS_STATUS_SUCCESS) {
        return NT_STATUS(st);
    }
    return thread_open_slot(&t, out, (uint32_t)want, oa);
}

/* NtGetNextThread(ProcessHandle, ThreadHandle, DesiredAccess, HandleAttributes,
 * Flags, NewThreadHandle): this process's threads, in the order of their
 * slots, after the one `prev` names (0: from the first). */
static long next_thread(uint64_t process, uint64_t prev, uint64_t want, uint64_t out) {
    thread_view_t v;
    uint32_t i, tgid, start = 0;

    if (process != VIBEOS_NT_CURRENT_PROCESS) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_HANDLE);
    }
    tgid = ks_id(ks_current())->tgid;
    if (prev != 0u) {
        uint32_t st = thread_view(prev, 0u, &v);

        if (st != VIBEOS_STATUS_SUCCESS) {
            return NT_STATUS(st);
        }
        start = v.slot < 0 ? 0u : (uint32_t)v.slot + 1u;
        thread_unview(&v);
    }
    ks_lock(ks_sched_lock(), __func__);
    for (i = start; i < ks_slots(); i++) {
        vibeos_task_state_t s = vibeos_task_state(i);

        if (s != VIBEOS_TASK_FREE && s != VIBEOS_TASK_ZOMBIE && ks_id((int)i)->is_user &&
            ks_id((int)i)->tgid == tgid) {
            thread_seen_t t;

            thread_seen_fill((int)i, &t);
            ks_unlock(ks_sched_lock());
            return thread_open_slot(&t, out, (uint32_t)want, 0u);
        }
    }
    ks_unlock(ks_sched_lock());
    return NT_STATUS(VIBEOS_STATUS_NO_MORE_ENTRIES);
}

/* Without a next one the handle reads 0. No flag is known: 1, the last first,
 * is newer than what is said to be Windows here. */
static long nt_get_next_thread(uint64_t process, uint64_t prev, uint64_t want, uint32_t flags, uint64_t out) {
    const uint64_t none = 0;
    const long r = flags != 0u ? NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER) : next_thread(process, prev, want, out);

    if (r != NT_STATUS(VIBEOS_STATUS_SUCCESS)) {
        (void)nt_copy_out(out, &none, sizeof(none));
    }
    return r;
}

/* ---- what a thread says of itself ------------------------------------------------------ */

#define NT_TI_BASIC          0u
#define NT_TI_TIMES          1u
#define NT_TI_PRIORITY       2u
#define NT_TI_BASE_PRIORITY  3u
#define NT_TI_AFFINITY       4u
#define NT_TI_START_ADDRESS  9u
#define NT_TI_LAST_THREAD   12u
#define NT_TI_HIDE          17u
#define NT_TI_IS_TERMINATED 20u
#define NT_TI_NAME          38u   /* a UNICODE_STRING, the characters after it */
#define NT_TI_GROUP         30u   /* GROUP_AFFINITY: a mask, a group, six bytes */

static void put32_(uint8_t *b, uint32_t at, uint32_t v) {
    uint32_t i;

    for (i = 0; i < 4u; i++) {
        b[at + i] = (uint8_t)(v >> (8u * i));
    }
}

static void put64_(uint8_t *b, uint32_t at, uint64_t v) {
    put32_(b, at, (uint32_t)v);
    put32_(b, at + 4u, (uint32_t)(v >> 32));
}

/* The cores a thread may run on: the scheduler's own answer. */
static uint64_t thread_affinity(const thread_view_t *v) {
    uint64_t mask;

    ks_lock(ks_sched_lock(), __func__);
    mask = thread_live(v) ? ks_task_affinity(v->slot) : 0u;
    ks_unlock(ks_sched_lock());
    return mask ? mask & ks_cpus_online_mask() : ks_cpus_online_mask();
}

/* Keep it on `mask`: a core the machine has not is refused, where Linux's call
 * ignores it. A caller that moved itself is on one of them when this returns,
 * within the second Linux's own is given. */
static uint32_t thread_set_affinity(const thread_view_t *v, uint64_t mask) {
    const uint64_t all = ks_cpus_online_mask();
    uint32_t st = VIBEOS_STATUS_SUCCESS, ticks;

    if (mask == 0u || (mask & ~all) != 0u) {
        return VIBEOS_STATUS_INVALID_PARAMETER;
    }
    ks_lock(ks_sched_lock(), __func__);
    if (!thread_live(v)) {
        st = VIBEOS_STATUS_THREAD_IS_TERMINATING;
    } else if (ks_task_set_affinity(v->slot, mask == all ? 0u : (uint32_t)mask) != 0) {
        st = VIBEOS_STATUS_INVALID_PARAMETER;
    }
    ks_unlock(ks_sched_lock());
    for (ticks = 0; st == VIBEOS_STATUS_SUCCESS && v->slot == ks_current() && ticks < 100u &&
                    !(mask & (1ull << ks_cpu_id())); ticks++) {
        nt_wait_tick();
    }
    return st;
}

/* What a thread was called (ThreadNameInformation), for whoever debugs it: by
 * the slot, and the slot's number at the time, so that the next tenant has no
 * name of the last one's. Longer ones are cut, as Linux cuts its own. Under
 * the scheduler's lock, as the slot is. */
#define NT_NAME_BYTES 256u
typedef struct {
    uint32_t seq;
    uint32_t len;
    uint8_t text[NT_NAME_BYTES];
} thread_name_t;
/* quota: none - one a task, which is what is counted */
static thread_name_t g_thread_names[VIBEOS_SCHED_MAX_SLOTS];

static uint32_t thread_name_set(const thread_view_t *v, const uint8_t *text, uint32_t len) {
    uint32_t st = VIBEOS_STATUS_THREAD_IS_TERMINATING, i;

    ks_lock(ks_sched_lock(), __func__);
    if (thread_live(v) && (uint32_t)v->slot < sizeof(g_thread_names) / sizeof(g_thread_names[0])) {
        thread_name_t *n = &g_thread_names[v->slot];

        for (i = 0; i < len; i++) {
            n->text[i] = text[i];
        }
        n->len = len;
        n->seq = v->seq;
        st = VIBEOS_STATUS_SUCCESS;
    }
    ks_unlock(ks_sched_lock());
    return st;
}

static uint32_t thread_name_get(const thread_view_t *v, uint8_t *text) {
    uint32_t len = 0, i;

    ks_lock(ks_sched_lock(), __func__);
    if (thread_live(v) && (uint32_t)v->slot < sizeof(g_thread_names) / sizeof(g_thread_names[0]) &&
        g_thread_names[v->slot].seq == v->seq) {
        len = g_thread_names[v->slot].len;
        for (i = 0; i < len; i++) {
            text[i] = g_thread_names[v->slot].text[i];
        }
    }
    ks_unlock(ks_sched_lock());
    return len;
}

/* The two classes either right will do for: the limited one, or the full. */
static uint32_t thread_view_limited(uint64_t h, uint32_t limited, uint32_t full, thread_view_t *v) {
    const uint32_t st = thread_view(h, limited, v);

    return st == VIBEOS_STATUS_ACCESS_DENIED ? thread_view(h, full, v) : st;
}

/* ThreadNameInformation, whose length is the answer's: a UNICODE_STRING that
 * points at the characters behind it. */
static long thread_name_query(uint64_t h, uint64_t out, uint32_t len, uint64_t ret_u) {
    uint8_t b[16 + NT_NAME_BYTES] = { 0 };
    thread_view_t v;
    uint32_t n, need, st = thread_view_limited(h, NT_THREAD_QUERY_LIMITED, NT_THREAD_QUERY_INFORMATION, &v);

    if (st != VIBEOS_STATUS_SUCCESS) {
        return NT_STATUS(st);
    }
    n = thread_name_get(&v, b + 16);
    thread_unview(&v);
    need = 16u + n;
    b[0] = b[2] = (uint8_t)n;
    b[1] = b[3] = (uint8_t)(n >> 8);
    put64_(b, 8, out + 16u);
    if (ret_u != 0u && nt_copy_out(ret_u, &need, 4u) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    if (out == 0u || len < need) {
        return NT_STATUS(VIBEOS_STATUS_BUFFER_TOO_SMALL);
    }
    return NT_STATUS(nt_copy_out(out, b, need) != 0 ? VIBEOS_STATUS_ACCESS_VIOLATION : VIBEOS_STATUS_SUCCESS);
}

static long thread_name_change(uint64_t h, uint64_t in, uint32_t len) {
    uint8_t text[NT_NAME_BYTES] = { 0 };
    uint64_t s[2] = { 0, 0 };   /* UNICODE_STRING: Length in the first word, Buffer the second */
    thread_view_t v;
    uint32_t n, st;

    if (len != sizeof(s)) {
        return NT_STATUS(VIBEOS_STATUS_INFO_LENGTH_MISMATCH);
    }
    if (nt_copy_in(s, in, sizeof(s)) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    n = (uint32_t)(s[0] & 0xFFFEu);
    n = n > sizeof(text) ? (uint32_t)sizeof(text) : n;
    if (n != 0u && nt_copy_in(text, s[1], n) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    st = thread_view_limited(h, NT_THREAD_SET_LIMITED, NT_THREAD_SET_INFORMATION, &v);
    if (st == VIBEOS_STATUS_SUCCESS) {
        st = thread_name_set(&v, text, n);
        thread_unview(&v);
    }
    return NT_STATUS(st);
}

/* NtQueryInformationThread(ThreadHandle, Class, Information, Length,
 * ReturnLength): basic (exit status, TEB, client id, affinity, priorities),
 * times, the start address, whether it is the last thread, whether it is
 * hidden from a debugger, whether it has ended. */
static long nt_query_information_thread(uint64_t h, uint64_t cls, uint64_t out, uint64_t len,
                                        uint64_t ret_u) {
    uint8_t b[48];
    thread_view_t v;
    uint32_t need = 0, i, st;
    int inc;

    if ((uint32_t)cls == NT_TI_NAME) {
        return thread_name_query(h, out, (uint32_t)len, ret_u);
    }
    switch ((uint32_t)cls) {
        case NT_TI_BASIC: need = 48u; break;
        case NT_TI_TIMES: need = 32u; break;
        case NT_TI_AFFINITY: need = 8u; break;
        case NT_TI_START_ADDRESS: need = 8u; break;
        case NT_TI_GROUP: need = 16u; break;
        case NT_TI_LAST_THREAD: need = 4u; break;
        case NT_TI_HIDE: need = 1u; break;
        case NT_TI_IS_TERMINATED: need = 4u; break;
        default: return NT_STATUS(VIBEOS_STATUS_INVALID_INFO_CLASS);
    }
    if ((uint32_t)len != need) {
        return NT_STATUS(VIBEOS_STATUS_INFO_LENGTH_MISMATCH);
    }
    /* The classes Windows answers with THREAD_QUERY_LIMITED_INFORMATION, which
     * QUERY_INFORMATION implies; the rest need the full right
     * (kernel32:thread's test_thread_info opens with the limited one). */
    if (cls == NT_TI_BASIC || cls == NT_TI_TIMES || cls == NT_TI_LAST_THREAD ||
        cls == NT_TI_IS_TERMINATED) {
        st = thread_view_limited(h, NT_THREAD_QUERY_LIMITED, NT_THREAD_QUERY_INFORMATION, &v);
    } else {
        st = thread_view(h, NT_THREAD_QUERY_INFORMATION, &v);
    }
    if (st != VIBEOS_STATUS_SUCCESS) {
        return NT_STATUS(st);
    }
    for (i = 0; i < sizeof(b); i++) {
        b[i] = 0;
    }
    switch ((uint32_t)cls) {
        case NT_TI_BASIC:
            put32_(b, 0, v.ended ? v.exit_code : NT_STILL_ACTIVE);
            put64_(b, 8, v.teb);
            put64_(b, 16, v.pid);
            put64_(b, 24, v.tid);
            ks_lock(ks_sched_lock(), __func__);
            inc = thread_live(&v) ? ks_id(v.slot)->nt_priority : 0;
            ks_unlock(ks_sched_lock());
            put64_(b, 32, thread_affinity(&v));
            /* Of a normal class: 8 and the increment, or its two ends. */
            put32_(b, 40, inc == 15 ? 15u : inc == -15 ? 1u : (uint32_t)(8 + inc));
            put32_(b, 44, (uint32_t)inc);
            break;
        case NT_TI_TIMES: {
            /* Creation from the boot's start in 100 ns, CPU time from the
             * account; no exit time while it runs. */
            uint64_t created, all, user = 0;

            /* Checked and read under one lock: a reused slot's start_tick
             * is its new tenant's (#267). */
            ks_lock(ks_sched_lock(), __func__);
            created = thread_live(&v) ? ks_id(v.slot)->start_tick : 0u;
            all = thread_live(&v) ? vibeos_linux_cpu(v.slot, 0, &user) : 0u;
            ks_unlock(ks_sched_lock());

            put64_(b, 0, nt_ticks_to_filetime(created));
            put64_(b, 16, nt_ticks_to_100ns(all - user));
            put64_(b, 24, nt_ticks_to_100ns(user));
            break;
        }
        case NT_TI_AFFINITY:
        case NT_TI_GROUP:   /* group 0, the only one */
            put64_(b, 0, thread_affinity(&v));
            break;
        case NT_TI_START_ADDRESS:
            put64_(b, 0, v.start);
            break;
        case NT_TI_LAST_THREAD:
            /* The queried thread's process, not the caller's (#268), counted
             * while the slot is still that thread; one that has ended is
             * nobody's last thread. */
            ks_lock(ks_sched_lock(), __func__);
            put32_(b, 0, thread_live(&v) && threads_in_process(v.slot) <= 1u);
            ks_unlock(ks_sched_lock());
            break;
        case NT_TI_HIDE:
            b[0] = (uint8_t)(v.hidden != 0);
            break;
        default:
            put32_(b, 0, (uint32_t)(v.ended != 0));
            break;
    }
    thread_unview(&v);
    if (nt_copy_out(out, b, need) != 0 ||
        (ret_u != 0u && nt_copy_out(ret_u, &need, 4u) != 0)) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    return NT_STATUS(VIBEOS_STATUS_SUCCESS);
}

/* NtSetInformationThread(ThreadHandle, Class, Information, Length): hiding a
 * thread from a debugger (no length, no data), and the priorities and
 * affinity, which are taken and kept as Windows reports them back only through
 * calls W5 does not answer from the scheduler. */
static long nt_set_information_thread(uint64_t h, uint64_t cls, uint64_t in, uint64_t len) {
    thread_view_t v;
    uint32_t st;

    if ((uint32_t)cls == NT_TI_NAME) {
        return thread_name_change(h, in, (uint32_t)len);
    }
    switch ((uint32_t)cls) {
        case NT_TI_HIDE:
            if (len != 0u) {
                return NT_STATUS(VIBEOS_STATUS_INFO_LENGTH_MISMATCH);
            }
            break;
        case NT_TI_PRIORITY:
        case NT_TI_BASE_PRIORITY:
            if (len != 4u) {
                return NT_STATUS(VIBEOS_STATUS_INFO_LENGTH_MISMATCH);
            }
            break;
        case NT_TI_AFFINITY:
            if (len != 8u) {
                return NT_STATUS(VIBEOS_STATUS_INFO_LENGTH_MISMATCH);
            }
            break;
        case NT_TI_GROUP:
            if (len != 16u) {
                return NT_STATUS(VIBEOS_STATUS_INFO_LENGTH_MISMATCH);
            }
            break;
        default:
            return NT_STATUS(VIBEOS_STATUS_INVALID_INFO_CLASS);
    }
    st = thread_view(h, NT_THREAD_SET_INFORMATION, &v);
    if (st != VIBEOS_STATUS_SUCCESS) {
        return NT_STATUS(st);
    }
    if ((uint32_t)cls == NT_TI_AFFINITY) {
        uint64_t mask = 0;

        if (nt_copy_in(&mask, in, 8u) != 0) {
            st = VIBEOS_STATUS_ACCESS_VIOLATION;
        } else {
            /* The low half all ones is every core, whatever the rest says. */
            st = thread_set_affinity(&v, (uint32_t)mask == 0xFFFFFFFFu ? ks_cpus_online_mask() : mask);
        }
    } else if ((uint32_t)cls == NT_TI_GROUP) {
        uint64_t g[2] = { 0, 0 };

        if (nt_copy_in(g, in, sizeof(g)) != 0) {
            st = VIBEOS_STATUS_ACCESS_VIOLATION;
        } else {
            st = (g[1] & 0xFFFFu) != 0u ? VIBEOS_STATUS_INVALID_PARAMETER : thread_set_affinity(&v, g[0]);
        }
    } else if ((uint32_t)cls == NT_TI_BASE_PRIORITY) {
        int32_t inc = 0;

        if (nt_copy_in(&inc, in, 4u) != 0) {
            st = VIBEOS_STATUS_ACCESS_VIOLATION;
        } else if ((inc < -2 || inc > 2) && inc != 15 && inc != -15) {
            st = VIBEOS_STATUS_INVALID_PARAMETER;
        } else {
            ks_lock(ks_sched_lock(), __func__);
            if (thread_live(&v)) {
                ks_id(v.slot)->nt_priority = (int8_t)inc;
            }
            ks_unlock(ks_sched_lock());
        }
    } else if ((uint32_t)cls == NT_TI_HIDE && v.f) {
        nt_ob_lock();
        nt_ob_of(v.f)->u.th.hidden = 1;
        nt_ob_unlock();
    }
    thread_unview(&v);
    return NT_STATUS(st);
}

/* NtGetCurrentProcessorNumber(): the core the caller is on. */
static long nt_get_current_processor_number(void) {
    return (long)ks_cpu_id();
}

/* ---- suspend, resume, alert ------------------------------------------------------------ */

/* NtSuspendThread(ThreadHandle, PreviousSuspendCount). The count goes up; the
 * first suspension stops the thread, by the machinery SIGSTOP uses - on its
 * way out of the kernel, at its next tick or system call - but that thread
 * alone: a SIGSTOP is its process's, and stopped whoever asked with it. */
static uint32_t thread_suspend(const thread_view_t *v, uint32_t *prev_out) {
    uint32_t st = VIBEOS_STATUS_SUCCESS, prev = 0;

    ks_lock(ks_sched_lock(), __func__);
    if (!thread_live(v)) {
        st = VIBEOS_STATUS_THREAD_IS_TERMINATING;
    } else if ((prev = ks_id(v->slot)->nt_suspend) >= NT_MAXIMUM_SUSPEND_COUNT) {
        st = VIBEOS_STATUS_SUSPEND_COUNT_EXCEEDED;
    } else {
        ks_id(v->slot)->nt_suspend = prev + 1u;
        /* Stopped in the same critical section that found it alive: sent
         * after the unlock, the slot could be another thread's by then
         * (v8 review, M-135). */
        if (prev == 0u && vibeos_task_state((uint32_t)v->slot) != VIBEOS_TASK_SETUP) {
            vibeos_siginfo_t why = { 0 };

            why.from = VIBEOS_SIG_FROM_SUSPEND;
            (void)ks_signal_send(v->slot, VIBEOS_SIGSTOP, &why);
        }
    }
    ks_unlock(ks_sched_lock());
    *prev_out = prev;
    return st;
}

static long nt_suspend_thread(uint64_t h, uint64_t prev_u) {
    thread_view_t v;
    uint32_t st = thread_view(h, NT_THREAD_SUSPEND_RESUME, &v), prev = 0;

    if (st != VIBEOS_STATUS_SUCCESS) {
        return NT_STATUS(st);
    }
    st = thread_suspend(&v, &prev);
    thread_unview(&v);
    if (st == VIBEOS_STATUS_SUCCESS && prev_u != 0u && nt_copy_out(prev_u, &prev, 4u) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    return NT_STATUS(st);
}

/* The count goes down; at zero a thread that never started is started, and
 * one that was stopped is continued. The previous count in *prev. A status. */
static uint32_t thread_resume(const thread_view_t *v, uint32_t *prev) {
    ks_lock(ks_sched_lock(), __func__);
    if (!thread_live(v)) {
        ks_unlock(ks_sched_lock());
        return VIBEOS_STATUS_THREAD_IS_TERMINATING;
    }
    *prev = ks_id(v->slot)->nt_suspend;
    if (*prev > 0u) {
        ks_id(v->slot)->nt_suspend = *prev - 1u;
        /* Started or continued while the tenancy is the one just checked
         * (M-135): after the unlock it could have been another's. */
        if (*prev == 1u && vibeos_task_state((uint32_t)v->slot) == VIBEOS_TASK_SETUP) {
            ks_id(v->slot)->held = 0;
            (void)ks_set_state(v->slot, VIBEOS_TASK_READY, __func__);
            ks_mark_ready(v->slot, "NtResumeThread");
        } else if (*prev == 1u) {
            ks_thread_unsuspend(v->slot);
        }
    }
    ks_unlock(ks_sched_lock());
    return VIBEOS_STATUS_SUCCESS;
}

void nt_thread_let_go(int slot, uint32_t seq) {
    thread_view_t v = { .slot = slot, .seq = seq };
    uint32_t prev;

    (void)thread_resume(&v, &prev);
}

/* NtResumeThread(ThreadHandle, PreviousSuspendCount). */
static long nt_resume_thread(uint64_t h, uint64_t prev_u) {
    thread_view_t v;
    uint32_t st = thread_view(h, NT_THREAD_SUSPEND_RESUME, &v), prev = 0;

    if (st != VIBEOS_STATUS_SUCCESS) {
        return NT_STATUS(st);
    }
    st = thread_resume(&v, &prev);
    thread_unview(&v);
    if (st == VIBEOS_STATUS_SUCCESS && prev_u != 0u && nt_copy_out(prev_u, &prev, 4u) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    return NT_STATUS(st);
}

/* NtAlertThread(ThreadHandle): the thread is alerted; its next alertable wait
 * ends at once with STATUS_ALERTED (step 4). */
static long nt_alert_thread(uint64_t h) {
    thread_view_t v;
    uint32_t st = thread_view(h, NT_THREAD_ALERT, &v);

    if (st != VIBEOS_STATUS_SUCCESS) {
        return NT_STATUS(st);
    }
    thread_alert(&v);
    thread_unview(&v);
    return NT_STATUS(VIBEOS_STATUS_SUCCESS);
}

/* NtAlertResumeThread(ThreadHandle, PreviousSuspendCount): both. */
static long nt_alert_resume_thread(uint64_t h, uint64_t prev_u) {
    thread_view_t v;
    uint32_t st = thread_view(h, NT_THREAD_SUSPEND_RESUME, &v), prev = 0;

    if (st != VIBEOS_STATUS_SUCCESS) {
        return NT_STATUS(st);
    }
    thread_alert(&v);
    st = thread_resume(&v, &prev);
    thread_unview(&v);
    if (st == VIBEOS_STATUS_SUCCESS && prev_u != 0u && nt_copy_out(prev_u, &prev, 4u) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    return NT_STATUS(st);
}

/* ---- a thread's registers ----------------------------------------------------------------
 *
 * CONTEXT for the calling thread, from the registers it entered the call with,
 * and for another from where it was stopped (ks_suspended_regs, WO-007). */

#define NT_CONTEXT_CONTROL  0x00100001u
#define NT_CONTEXT_INTEGER  0x00100002u

static const struct {
    uint32_t at;
    uint32_t reg;   /* index into vibeos_uregs_t, as uint64_t */
} g_ctx_int[] = {
    { 0x78u, 13u },  /* rax */ { 0x80u, 14u },  /* rcx */ { 0x88u, 12u },  /* rdx */
    { 0x90u, 11u },  /* rbx */ { 0xA0u, 10u },  /* rbp */ { 0xA8u, 9u },   /* rsi */
    { 0xB0u, 8u },   /* rdi */ { 0xB8u, 0u },   /* r8  */ { 0xC0u, 1u },   /* r9  */
    { 0xC8u, 2u },   /* r10 */ { 0xD0u, 3u },   /* r11 */ { 0xD8u, 4u },   /* r12 */
    { 0xE0u, 5u },   /* r13 */ { 0xE8u, 6u },   /* r14 */ { 0xF0u, 7u },   /* r15 */
};

/* The registers into a CONTEXT's integer and control fields, as `flags` asks. */
void nt_context_from_regs(const vibeos_uregs_t *r, uint8_t *ctx, uint32_t flags) {
    const uint64_t *g = (const uint64_t *)(const void *)r;
    uint32_t i;

    if ((flags & NT_CONTEXT_INTEGER) == NT_CONTEXT_INTEGER) {
        for (i = 0; i < sizeof(g_ctx_int) / sizeof(g_ctx_int[0]); i++) {
            put64_(ctx, g_ctx_int[i].at, g[g_ctx_int[i].reg]);
        }
    }
    if ((flags & NT_CONTEXT_CONTROL) == NT_CONTEXT_CONTROL) {
        ctx[0x38] = (uint8_t)r->cs;
        ctx[0x39] = (uint8_t)(r->cs >> 8);
        ctx[0x42] = (uint8_t)r->ss;
        ctx[0x43] = (uint8_t)(r->ss >> 8);
        put32_(ctx, 0x44u, (uint32_t)r->rflags);
        put64_(ctx, 0x98u, r->rsp);
        put64_(ctx, 0xF8u, r->rip);
    }
}

/* And back: what the CONTEXT says, for the parts `flags` names, over `r`. */
void nt_context_to_regs(const uint8_t *ctx, vibeos_uregs_t *r, uint32_t flags) {
    uint64_t *g = (uint64_t *)(void *)r;
    uint32_t i, k;

    if ((flags & NT_CONTEXT_INTEGER) == NT_CONTEXT_INTEGER) {
        for (i = 0; i < sizeof(g_ctx_int) / sizeof(g_ctx_int[0]); i++) {
            uint64_t v = 0;

            for (k = 0; k < 8u; k++) {
                v |= (uint64_t)ctx[g_ctx_int[i].at + k] << (8u * k);
            }
            g[g_ctx_int[i].reg] = v;
        }
    }
    if ((flags & NT_CONTEXT_CONTROL) == NT_CONTEXT_CONTROL) {
        uint64_t sp = 0, ip = 0, fl = 0;

        for (k = 0; k < 8u; k++) {
            sp |= (uint64_t)ctx[0x98u + k] << (8u * k);
            ip |= (uint64_t)ctx[0xF8u + k] << (8u * k);
        }
        for (k = 0; k < 4u; k++) {
            fl |= (uint64_t)ctx[0x44u + k] << (8u * k);
        }
        r->rsp = sp;
        r->rip = ip;
        r->rflags = fl;   /* ks_regs_set forces the privileged bits */
    }
}

#define NT_CONTEXT_FLOATING_POINT 0x00100008u
#define NT_CONTEXT_FLTSAVE        0x100u   /* XMM_SAVE_AREA32: FXSAVE's layout */
#define NT_CONTEXT_MXCSR          0x34u

/* The calling thread's x87 and SSE state into the CONTEXT at `ctx_u`, which
 * the caller has already written: FltSave from the CPU, and MxCsr beside it as
 * Windows keeps it twice. CONTEXT_FULL says FLOATING_POINT, and a handler or
 * an APC that used an XMM register handed the interrupted code back one it
 * never wrote (v8 review, M-139). The registers are still the task's while the
 * kernel runs on its behalf - the kernel is built without SSE - which is what
 * makes saving them here true. 0, or -1. */
int nt_context_fpu_out(uint64_t ctx_u) {
    uint32_t mxcsr = 0;

    if (!nt_user_ok(ctx_u + NT_CONTEXT_FLTSAVE, ks_fpu_size(), 1) ||
        ks_fpu_save(ctx_u + NT_CONTEXT_FLTSAVE) != 0 ||
        nt_copy_in(&mxcsr, ctx_u + NT_CONTEXT_FLTSAVE + 24u, 4u) != 0 ||
        nt_copy_out(ctx_u + NT_CONTEXT_MXCSR, &mxcsr, 4u) != 0) {
        return -1;
    }
    return 0;
}

/* And back, when the CONTEXT's flags name FLOATING_POINT: everything read is
 * the program's, and ks_fpu_restore clears what FXRSTOR would fault on. */
int nt_context_fpu_in(uint64_t ctx_u, uint32_t flags) {
    if ((flags & NT_CONTEXT_FLOATING_POINT) != NT_CONTEXT_FLOATING_POINT) {
        return 0;
    }
    if (!nt_user_ok(ctx_u + NT_CONTEXT_FLTSAVE, ks_fpu_size(), 0) ||
        ks_fpu_restore(ctx_u + NT_CONTEXT_FLTSAVE) != 0) {
        return -1;
    }
    return 0;
}

/* Another thread's CONTEXT, read into `ctx_u` or taken from it. One that runs is
 * suspended for as long as it takes, as Windows interrupts it with an APC of its
 * own: what is read is one moment's, and what is written is what it goes on from. */
static uint32_t thread_context_other(const thread_view_t *v, uint64_t ctx_u, int set) {
    uint8_t ctx[0x100], fpu[512];
    vibeos_uregs_t r;
    uint32_t flags, prev, st, i;
    int got;

    if (!nt_user_ok(ctx_u, NT_CONTEXT_FLTSAVE + sizeof(fpu), !set) || nt_copy_in(ctx, ctx_u, sizeof(ctx)) != 0) {
        return VIBEOS_STATUS_ACCESS_VIOLATION;
    }
    flags = (uint32_t)ctx[0x30] | (uint32_t)ctx[0x31] << 8 | (uint32_t)ctx[0x32] << 16 | (uint32_t)ctx[0x33] << 24;
    st = thread_suspend(v, &prev);
    if (st != VIBEOS_STATUS_SUCCESS) {
        return st;
    }
    while ((got = ks_suspended_regs(v->slot, v->seq, 0, &r, fpu)) == 0) {
        if (nt_interrupted(ks_current())) {
            got = -1;   /* this thread is ending: nobody reads the status */
            break;
        }
        ks_wait_tick();
    }
    st = got < 0 ? VIBEOS_STATUS_THREAD_IS_TERMINATING : VIBEOS_STATUS_SUCCESS;
    if (st == VIBEOS_STATUS_SUCCESS && set) {
        nt_context_to_regs(ctx, &r, flags);
        if ((flags & NT_CONTEXT_FLOATING_POINT) == NT_CONTEXT_FLOATING_POINT &&
            nt_copy_in(fpu, ctx_u + NT_CONTEXT_FLTSAVE, sizeof(fpu)) != 0) {
            st = VIBEOS_STATUS_ACCESS_VIOLATION;
        } else if (ks_suspended_regs(v->slot, v->seq, 1, &r, fpu) != 1) {
            st = VIBEOS_STATUS_INVALID_PARAMETER;
        }
    }
    (void)thread_resume(v, &prev);
    if (st != VIBEOS_STATUS_SUCCESS || set) {
        return st;
    }
    for (i = 0x48u; i < 0x78u; i++) {
        ctx[i] = 0;   /* no debug registers */
    }
    nt_context_from_regs(&r, ctx, flags);
    if ((flags & NT_CONTEXT_FLOATING_POINT) == NT_CONTEXT_FLOATING_POINT) {
        for (i = 0; i < 4u; i++) {
            ctx[NT_CONTEXT_MXCSR + i] = fpu[24u + i];
        }
        if (nt_copy_out(ctx_u + NT_CONTEXT_FLTSAVE, fpu, sizeof(fpu)) != 0) {
            return VIBEOS_STATUS_ACCESS_VIOLATION;
        }
    }
    return nt_copy_out(ctx_u, ctx, sizeof(ctx)) == 0 ? VIBEOS_STATUS_SUCCESS : VIBEOS_STATUS_ACCESS_VIOLATION;
}

/* The status of the call when `h` is another thread's, or 1 when it is the
 * caller's - by the pseudo-handle or a real one. */
static long thread_context_by_handle(uint64_t h, uint64_t ctx_u, int set) {
    thread_view_t v;
    uint32_t st = thread_view(h, set ? NT_THREAD_SET_CONTEXT : NT_THREAD_GET_CONTEXT, &v);

    if (st != VIBEOS_STATUS_SUCCESS) {
        return NT_STATUS(st);
    }
    if (v.slot == ks_current() && thread_live(&v)) {
        thread_unview(&v);
        return 1;
    }
    st = thread_context_other(&v, ctx_u, set);
    thread_unview(&v);
    return NT_STATUS(st);
}

/* NtGetContextThread(ThreadHandle, Context). */
static long nt_get_context_thread(ks_regs_t *frame, uint64_t h, uint64_t ctx_u) {
    const long other = thread_context_by_handle(h, ctx_u, 0);
    uint8_t ctx[0x100];
    vibeos_uregs_t r;
    uint32_t flags = 0, i;

    if (other != 1) {
        return other;
    }
    if (nt_copy_in(&flags, ctx_u + 0x30u, 4u) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    if (nt_copy_in(ctx, ctx_u, sizeof(ctx)) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    for (i = 0x48u; i < 0x78u; i++) {
        ctx[i] = 0;   /* no debug registers */
    }
    ks_regs_get(frame, &r);
    nt_context_from_regs(&r, ctx, flags);
    if (nt_copy_out(ctx_u, ctx, sizeof(ctx)) != 0 ||
        ((flags & NT_CONTEXT_FLOATING_POINT) == NT_CONTEXT_FLOATING_POINT && nt_context_fpu_out(ctx_u) != 0)) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    return NT_STATUS(VIBEOS_STATUS_SUCCESS);
}

/* NtSetContextThread(ThreadHandle, Context): the calling thread resumes from
 * the context - as NtContinue does - for the parts its flags name. */
static long nt_set_context_thread(ks_regs_t *frame, uint64_t h, uint64_t ctx_u) {
    const long other = thread_context_by_handle(h, ctx_u, 1);
    uint8_t ctx[0x100];
    vibeos_uregs_t r;
    uint32_t flags;

    if (other != 1) {
        return other;
    }
    if (nt_copy_in(ctx, ctx_u, sizeof(ctx)) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    flags = (uint32_t)ctx[0x30] | (uint32_t)ctx[0x31] << 8 | (uint32_t)ctx[0x32] << 16 |
            (uint32_t)ctx[0x33] << 24;
    ks_regs_get(frame, &r);
    nt_context_to_regs(ctx, &r, flags);
    if (nt_context_fpu_in(ctx_u, flags) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    if (ks_regs_set(frame, &r) != 0) {
        return NT_STATUS(VIBEOS_STATUS_INVALID_PARAMETER);
    }
    return (long)r.rax;   /* the frame is the context now, rax included */
}

/* The end of another thread of this process: its handles told the status first,
 * then the thread ended alone, by the path a sibling's exec ends one by. */
static uint32_t thread_terminate_view(thread_view_t *pv, uint32_t status);

static uint32_t thread_terminate_other(uint64_t h, uint32_t status) {
    thread_view_t v;
    uint32_t st = thread_view(h, NT_THREAD_TERMINATE, &v);

    if (st != VIBEOS_STATUS_SUCCESS) {
        return st;
    }
    return thread_terminate_view(&v, status);
}

/* The thread `f` is, by the object rather than by a handle's number. */
static uint32_t thread_terminate_obj(vibeos_file_t *f, uint32_t status) {
    thread_view_t v;

    vibeos_file_get(f);   /* the view's, which thread_unview gives back */
    v.f = f;
    thread_view_fill(&v);
    return thread_terminate_view(&v, status);
}

static uint32_t thread_terminate_view(thread_view_t *pv, uint32_t status) {
    thread_view_t v = *pv;
    thread_exit_t e;

    if (thread_live(&v)) {
        e.slot = v.slot;
        e.seq = v.seq;
        e.code = status;
        nt_ob_lock();
        nt_ob_each(&g_nt_thread_ops, thread_mark, &e);
        nt_ob_unlock();
        /* Marked and killed only while the slot is still this thread's,
         * asked again under the scheduler's lock (M-135): the thread could
         * have ended since thread_live, and its slot gone to a stranger. */
        ks_lock(ks_sched_lock(), __func__);
        if (thread_live(&v)) {
            ks_id(v.slot)->exec_killed = 1;
            ks_id(v.slot)->nt_suspend = 0;
            if (vibeos_task_state((uint32_t)v.slot) == VIBEOS_TASK_SETUP) {
                ks_id(v.slot)->held = 0;
                (void)ks_set_state(v.slot, VIBEOS_TASK_READY, __func__);   /* to take the kill */
            }
            (void)ks_signal_send(v.slot, VIBEOS_SIGKILL, 0);
        }
        ks_unlock(ks_sched_lock());
    }
    thread_unview(&v);
    return VIBEOS_STATUS_SUCCESS;
}

/* ---- ending one ------------------------------------------------------------------------ */

/* NtTerminateThread(ThreadHandle, ExitStatus). The calling thread - by 0, by
 * the pseudo-handle, or by a handle naming it - ends with the status, and the
 * process with it when it is the last. Another thread is W5 step 3's. */
static long nt_terminate_thread(uint64_t h, uint64_t status) {
    int me = ks_current();

    if (h != 0u && h != VIBEOS_NT_CURRENT_THREAD) {
        vibeos_file_t *f = 0;
        nt_ob_t *o;
        int mine;
        uint32_t st = nt_handle_ref(h, &g_nt_thread_ops, NT_THREAD_TERMINATE, &f, 0);

        if (st != VIBEOS_STATUS_SUCCESS) {
            return NT_STATUS(st);
        }
        nt_ob_lock();
        o = nt_ob_of(f);
        mine = o->u.th.slot == me && o->u.th.seq == ks_seq(me);
        nt_ob_unlock();
        vibeos_file_put(f);
        if (!mine) {
            return NT_STATUS(thread_terminate_other(h, (uint32_t)status));
        }
    }
    thread_record_exit((uint32_t)status);
    if (threads_in_process(me) <= 1u) {
        nt_reg_settle(1);
        ks_task_exit_group((uint64_t)(uint32_t)status);   /* the last thread: the process */
    }
    ks_task_exit((uint64_t)(uint32_t)status);
    return NT_STATUS(VIBEOS_STATUS_SUCCESS);   /* not reached */
}

#define NT_THREAD_SERVICES(X) \
    X(VIBEOS_NT_NR_NtCreateThreadEx, NtCreateThreadEx, THREAD_CREATE, \
      PTRS(OUT(0, 8)), \
      nt_create_thread_ex(FRAME, ARG(0), NT_ARG32(1), ARG(2), ARG(3), ARG(4), ARG(5), NT_ARG32(6), \
                          ARG(7), ARG(8), ARG(9))) \
    X(VIBEOS_NT_NR_NtCreateThread, NtCreateThread, THREAD_CREATE, \
      PTRS(OUT(0, 8)), \
      nt_create_thread(FRAME, ARG(0), NT_ARG32(1), ARG(2), ARG(3), ARG(4), ARG(5), ARG(7) & 0xFFu)) \
    X(VIBEOS_NT_NR_NtTerminateThread, NtTerminateThread, EXIT, NOPTR, \
      nt_terminate_thread(ARG(0), NT_ARG32(1))) \
    X(VIBEOS_NT_NR_NtOpenThread, NtOpenThread, GETPID, PTRS(OUT(0, 8), IN(3, 16)), \
      nt_open_thread(ARG(0), NT_ARG32(1), ARG(2), ARG(3))) \
    X(VIBEOS_NT_NR_NtGetNextThread, NtGetNextThread, GETPID, PTRS(OUT(5, 8)), \
      nt_get_next_thread(ARG(0), ARG(1), NT_ARG32(2), NT_ARG32(4), ARG(5))) \
    X(VIBEOS_NT_NR_NtQueryInformationThread, NtQueryInformationThread, GETPID, \
      PTRS(NT_OUT_BUF(2, 3), OUT_OPT(4, 4)), \
      nt_query_information_thread(ARG(0), NT_ARG32(1), ARG(2), NT_ARG32(3), ARG(4))) \
    X(VIBEOS_NT_NR_NtSetInformationThread, NtSetInformationThread, GETPID, PTRS(NT_IN_BUF(2, 3)), \
      nt_set_information_thread(ARG(0), NT_ARG32(1), ARG(2), NT_ARG32(3))) \
    X(VIBEOS_NT_NR_NtGetCurrentProcessorNumber, NtGetCurrentProcessorNumber, GETPID, NOPTR, \
      nt_get_current_processor_number()) \
    X(VIBEOS_NT_NR_NtSuspendThread, NtSuspendThread, KILL, PTRS(OUT_OPT(1, 4)), \
      nt_suspend_thread(ARG(0), ARG(1))) \
    X(VIBEOS_NT_NR_NtResumeThread, NtResumeThread, KILL, PTRS(OUT_OPT(1, 4)), \
      nt_resume_thread(ARG(0), ARG(1))) \
    X(VIBEOS_NT_NR_NtAlertThread, NtAlertThread, KILL, NOPTR, nt_alert_thread(ARG(0))) \
    X(VIBEOS_NT_NR_NtAlertResumeThread, NtAlertResumeThread, KILL, PTRS(OUT_OPT(1, 4)), \
      nt_alert_resume_thread(ARG(0), ARG(1))) \
    X(VIBEOS_NT_NR_NtGetContextThread, NtGetContextThread, GETPID, PTRS(IN(1, 0x100)), \
      nt_get_context_thread(FRAME, ARG(0), ARG(1))) \
    X(VIBEOS_NT_NR_NtSetContextThread, NtSetContextThread, GETPID, PTRS(IN(1, 0x100)), \
      nt_set_context_thread(FRAME, ARG(0), ARG(1)))

NT_DEFINE_SERVICES(thread, NT_THREAD_SERVICES)
