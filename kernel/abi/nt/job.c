/* SPDX-License-Identifier: GPL-3.0-or-later */
/* NT personality: job objects.
 *
 * A job is a group of processes: what is started by one in it is in it too,
 * they can be ended together, and a port is told of each that comes and goes.
 * Build tools keep what they start in one, so that nothing outlives them
 * (JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE).
 *
 * A process is in one job, and through it in that job's parent, and so on: a
 * job is put under another when a process already in one is given to it. The
 * job outlives its last handle for as long as a process is in it, so it is a
 * table of its own and the object only names an entry.
 *
 * Nobody is told when a process ends, as everywhere in this personality: the
 * members are looked at before a service and at every look of a wait. */

#include "nt_internal.h"

#define NT_JOB_MAX 64u
#define NT_JOB_PER_PROCESS 16u
#define NT_JOB_PER_USER 32u
#define NT_JOB_SLOTS VIBEOS_SCHED_MAX_SLOTS   /* tasks */

#define JOB_ASSIGN_PROCESS 0x1u
#define JOB_SET_ATTRIBUTES 0x2u
#define JOB_QUERY 0x4u
#define JOB_TERMINATE 0x8u
#define JOB_ALL_ACCESS 0x001F003Fu
#define PROCESS_JOIN_RIGHTS 0x0101u   /* SET_QUOTA and TERMINATE */

#define JOB_MSG_ACTIVE_PROCESS_LIMIT 3u
#define JOB_MSG_ACTIVE_PROCESS_ZERO 4u
#define JOB_MSG_NEW_PROCESS 6u
#define JOB_MSG_EXIT_PROCESS 7u
#define JOB_MSG_ABNORMAL_EXIT_PROCESS 8u

#define LIMIT_ACTIVE_PROCESS 0x0008u
#define LIMIT_DIE_ON_EXCEPTION 0x0400u   /* no box is ever shown here */
#define LIMIT_BREAKAWAY 0x0800u
#define LIMIT_SILENT_BREAKAWAY 0x1000u
#define LIMIT_KILL_ON_CLOSE 0x2000u
#define LIMITS_BASIC 0x00FFu
#define LIMITS_ALL 0x7FFFu
#define LIMITS_DONE (LIMIT_ACTIVE_PROCESS | LIMIT_DIE_ON_EXCEPTION | LIMIT_BREAKAWAY | \
                     LIMIT_SILENT_BREAKAWAY | LIMIT_KILL_ON_CLOSE)

typedef struct {
    uint32_t used;
    uint32_t open;       /* an object names it, or is about to */
    uint32_t attached;   /* and does: its release lets go of it */
    uint32_t claim;      /* which claim of the entry this is */
    uint32_t tgid, uid;  /* whose share it is of */
    int parent;          /* the job it is in, or -1 */
    uint32_t children;
    uint32_t active;     /* processes in it, and in those under it */
    uint32_t total;
    uint32_t limits, active_max;
    uint32_t terminating, signaled;
    vibeos_file_t *port;   /* a reference */
    uint64_t port_key;
} nt_job_t;

typedef struct {
    int job;             /* -1: in none */
    uint32_t seq, pid;
    uint32_t order;      /* who came first */
    uint32_t ended;      /* and is counted no more; still known to have been in it */
} nt_member_t;

/* quota: NT_JOB_PER_PROCESS jobs a process and NT_JOB_PER_USER a user but
 * root, enforced in job_claim; one is given back when it has no handle and no
 * process (jobs_free). */
static nt_job_t g_job[NT_JOB_MAX];               /* under the object lock */
/* quota: none - one a task, which is what is counted */
static nt_member_t g_member[NT_JOB_SLOTS];       /* by its first thread's slot */
static uint32_t g_jobs;                          /* in use: with none there is nothing to look at */
static uint32_t g_order, g_claims;

void nt_job_reset(void) {
    uint32_t i;

    for (i = 0; i < NT_JOB_MAX; i++) {
        g_job[i].used = 0;
    }
    for (i = 0; i < NT_JOB_SLOTS; i++) {
        g_member[i].job = -1;
    }
    g_jobs = 0;
}

/* ---- under the object lock ------------------------------------------------------------- */

/* Is job `j` job `in`, or somewhere below it? */
static int job_within(int j, int in) {
    while (j >= 0 && j != in) {
        j = g_job[j].parent;
    }
    return j >= 0;
}

static void job_tell(const nt_job_t *j, uint32_t msg, uint32_t pid) {
    if (j->port) {
        nt_port_put(j->port, j->port_key, pid, 0, msg);
    }
}

/* Windows tells a crash from an end by the code left behind. */
static int abnormal(uint32_t code) {
    return (code >> 28) == 0xCu || code == 0x80000002u || code == 0x80000003u || code == 0x80000004u;
}

static void member_end(nt_member_t *m, uint32_t code) {
    int j;

    m->ended = 1;
    for (j = m->job; j >= 0; j = g_job[j].parent) {
        job_tell(&g_job[j], abnormal(code) ? JOB_MSG_ABNORMAL_EXIT_PROCESS : JOB_MSG_EXIT_PROCESS, m->pid);
        if (--g_job[j].active == 0u) {
            job_tell(&g_job[j], JOB_MSG_ACTIVE_PROCESS_ZERO, 0);
            if (g_job[j].terminating) {
                g_job[j].terminating = 0;
                g_job[j].signaled = 1;   /* by its being ended, not by its running dry */
            }
        }
    }
}

static void members_settle(void) {
    uint32_t i, code;

    for (i = 0; i < NT_JOB_SLOTS; i++) {
        if (g_member[i].job >= 0 && !g_member[i].ended && nt_process_gone((int)i, g_member[i].seq, &code)) {
            member_end(&g_member[i], code);
        }
    }
}

/* One job nothing holds any more, given back: 1, and its port for the caller to
 * put once the lock is let go. */
static int jobs_free(vibeos_file_t **port) {
    uint32_t i, k;

    for (i = 0; i < NT_JOB_MAX; i++) {
        nt_job_t *j = &g_job[i];

        if (!j->used || j->open || j->active != 0u || j->children != 0u) {
            continue;
        }
        for (k = 0; k < NT_JOB_SLOTS; k++) {
            if (g_member[k].job == (int)i) {
                g_member[k].job = -1;
            }
        }
        if (j->parent >= 0) {
            g_job[j->parent].children--;
        }
        *port = j->port;
        j->port = 0;
        j->used = 0;
        (void)__atomic_sub_fetch(&g_jobs, 1u, __ATOMIC_RELAXED);
        return 1;
    }
    return 0;
}

/* The member in `slot` at tenancy `seq`, or null. */
static nt_member_t *member_of(int slot, uint32_t seq) {
    nt_member_t *m = slot >= 0 && slot < (int)NT_JOB_SLOTS ? &g_member[slot] : 0;

    return m && m->job >= 0 && m->seq == seq ? m : 0;
}

/* Would one more process in `j`, and above it below `stop`, be too many? */
static int job_full(int j, int stop) {
    for (; j >= 0 && j != stop; j = g_job[j].parent) {
        if ((g_job[j].limits & LIMIT_ACTIVE_PROCESS) && g_job[j].active >= g_job[j].active_max) {
            job_tell(&g_job[j], JOB_MSG_ACTIVE_PROCESS_LIMIT, 0);
            return 1;
        }
    }
    return 0;
}

/* The process in `slot` is of `j` now: known above it already from `stop` on. */
static void member_join(int j, int stop, int slot, uint32_t seq) {
    nt_member_t *m = &g_member[slot];

    m->job = j;
    m->seq = seq;
    m->pid = ks_id(slot)->tgid;
    m->order = g_order++;
    m->ended = 0;
    for (; j >= 0 && j != stop; j = g_job[j].parent) {
        g_job[j].total++;
        job_tell(&g_job[j], JOB_MSG_NEW_PROCESS, m->pid);
    }
}

/* ---- */

/* Who has ended, told; and what is left with nobody, given back. */
void nt_job_look(void) {
    vibeos_file_t *port = 0;
    int more;

    if (__atomic_load_n(&g_jobs, __ATOMIC_RELAXED) == 0u) {
        return;
    }
    nt_ob_lock();
    members_settle();
    do {
        more = jobs_free(&port);
        if (more && port) {
            nt_ob_unlock();
            vibeos_file_put(port);
            port = 0;
            nt_ob_lock();
        }
    } while (more);
    nt_ob_unlock();
}

/* A process ended by somebody: its handles say so already, so its jobs do. */
void nt_job_ended(int slot, uint32_t seq, uint32_t code) {
    nt_member_t *m;

    nt_ob_lock();
    m = member_of(slot, seq);
    if (m && !m->ended) {
        member_end(m, code);
    }
    nt_ob_unlock();
}

/* Every process of job `j`, ended with `status`: the caller's own last, which
 * may be of it. One started meanwhile by one that is ending ends as it joins. */
static void job_end_all(int j, uint32_t status) {
    int self = -1;
    uint32_t seq = 0, ended;

    (void)nt_process_where(VIBEOS_NT_CURRENT_PROCESS, 0, &self, &seq, &ended);
    for (;;) {
        int found = -1;
        uint32_t i;

        nt_ob_lock();
        for (i = 0; i < NT_JOB_SLOTS; i++) {
            if (g_member[i].job >= 0 && !g_member[i].ended && job_within(g_member[i].job, j) &&
                (found < 0 || found == self)) {
                found = (int)i;
                seq = g_member[i].seq;
            }
        }
        nt_ob_unlock();
        if (found < 0) {
            return;
        }
        nt_process_end(found, seq, status);
    }
}

/* A child of the caller's is about to be: the job it will be in, in *job, or -1
 * for none, and its place there. `leave` is CREATE_BREAKAWAY_FROM_JOB, for the
 * jobs that let one. */
uint32_t nt_job_child_admit(int leave, int *job) {
    int slot, j;
    uint32_t seq, ended, st = VIBEOS_STATUS_SUCCESS;
    const nt_member_t *m;

    *job = -1;
    if (__atomic_load_n(&g_jobs, __ATOMIC_RELAXED) == 0u ||
        nt_process_where(VIBEOS_NT_CURRENT_PROCESS, 0, &slot, &seq, &ended) != VIBEOS_STATUS_SUCCESS) {
        return st;
    }
    nt_ob_lock();
    m = member_of(slot, seq);
    j = m ? m->job : -1;
    if (j >= 0 && leave && !(g_job[j].limits & (LIMIT_BREAKAWAY | LIMIT_SILENT_BREAKAWAY))) {
        st = VIBEOS_STATUS_ACCESS_DENIED;
    }
    while (j >= 0 && ((g_job[j].limits & LIMIT_SILENT_BREAKAWAY) || (leave && (g_job[j].limits & LIMIT_BREAKAWAY)))) {
        j = g_job[j].parent;
    }
    if (st == VIBEOS_STATUS_SUCCESS && job_full(j, -1)) {
        st = VIBEOS_STATUS_QUOTA_EXCEEDED;
    }
    if (st == VIBEOS_STATUS_SUCCESS) {
        *job = j;
        for (; j >= 0; j = g_job[j].parent) {
            g_job[j].active++;
        }
    }
    nt_ob_unlock();
    return st;
}

/* And here it is, before it has run - or, `slot` negative, it is not. */
void nt_job_child_join(int job, int slot, uint32_t seq) {
    int me, dying = 0, j;
    uint32_t my_seq, ended;

    if (job < 0) {
        return;
    }
    (void)nt_process_where(VIBEOS_NT_CURRENT_PROCESS, 0, &me, &my_seq, &ended);
    nt_ob_lock();
    if (slot >= 0 && slot < (int)NT_JOB_SLOTS) {
        const nt_member_t *m = member_of(me, my_seq);

        dying = m && m->ended;
        members_settle();   /* the slot's last tenant, if nobody looked since */
        member_join(job, -1, slot, seq);
    } else {
        for (j = job; j >= 0; j = g_job[j].parent) {
            g_job[j].active--;
        }
    }
    nt_ob_unlock();
    if (dying) {
        nt_process_end(slot, seq, 1u);
    }
}

/* ---- the type --------------------------------------------------------------------------- */

static nt_job_t *job_of(const nt_ob_t *o) {
    int j = o ? o->u.jb.job : -1;

    return j >= 0 && j < (int)NT_JOB_MAX && g_job[j].used ? &g_job[j] : 0;
}

static int job_signaled(nt_ob_t *o, uint32_t tid) {
    const nt_job_t *j = job_of(o);

    (void)tid;
    return j && j->signaled;
}

static uint32_t job_acquire(nt_ob_t *o, uint32_t tid) {
    (void)o;
    (void)tid;
    return 0;
}

static const nt_type_t g_job_type = {
    "Job",
    JOB_ALL_ACCESS,
    VIBEOS_READ_CONTROL | JOB_QUERY,
    VIBEOS_READ_CONTROL | JOB_ASSIGN_PROCESS | JOB_SET_ATTRIBUTES | JOB_TERMINATE,
    VIBEOS_READ_CONTROL | VIBEOS_SYNCHRONIZE,
    job_signaled,
    job_acquire,
    0,
};

static void job_release(vibeos_file_t *f) {
    nt_job_t *j;
    int kill = 0, at = -1;

    nt_ob_lock();
    j = job_of(nt_ob_of(f));
    if (j) {
        at = (int)(j - g_job);
        kill = (j->limits & LIMIT_KILL_ON_CLOSE) != 0u;
    }
    nt_ob_unlock();
    if (kill) {
        job_end_all(at, 0);   /* while it is held still: nobody else's by then */
    }
    if (at >= 0) {
        nt_ob_lock();
        g_job[at].open = 0;
        nt_ob_unlock();
    }
    nt_ob_release(f);
    nt_job_look();
}

static const vibeos_file_ops_t g_nt_job_ops = {
    .name = "nt-job",
    .release = job_release,
    .nt_type = &g_job_type,
};

static void job_init(nt_ob_t *o, const void *ctx) {
    o->u.jb.job = *(const int *)ctx;
    g_job[o->u.jb.job].attached = 1;
}

/* Called with the object lock held. */
static int job_claim(uint32_t tgid, uint32_t uid, uint32_t *claim) {
    uint32_t i, mine = 0, users = 0;
    int at = -1;

    for (i = 0; i < NT_JOB_MAX; i++) {
        if (!g_job[i].used && at < 0) {
            at = (int)i;
        }
        mine += g_job[i].used && g_job[i].tgid == tgid;
        users += g_job[i].used && g_job[i].uid == uid;
    }
    if (at < 0 || mine >= NT_JOB_PER_PROCESS || (uid != 0u && users >= NT_JOB_PER_USER)) {
        return -1;
    }
    g_job[at] = (nt_job_t){ .used = 1, .open = 1, .claim = ++g_claims, .tgid = tgid, .uid = uid, .parent = -1 };
    *claim = g_claims;
    (void)__atomic_add_fetch(&g_jobs, 1u, __ATOMIC_RELAXED);
    return at;
}

/* NtCreateJobObject(JobHandle, DesiredAccess, ObjectAttributes). */
static long nt_create_job(uint64_t out, uint32_t want, uint64_t oa) {
    vibeos_cred_t cred;
    uint32_t claim = 0;
    int at;
    long r;

    nt_cred(&cred);
    nt_ob_lock();
    at = job_claim(ks_id(ks_current())->tgid, cred.euid, &claim);
    nt_ob_unlock();
    if (at < 0) {
        return NT_STATUS(VIBEOS_STATUS_INSUFFICIENT_RESOURCES);
    }
    r = nt_create_common(&g_nt_job_ops, out, want, oa, 0, job_init, &at);
    if (r != NT_STATUS(VIBEOS_STATUS_SUCCESS)) {
        /* Nothing took it - or what did has let go of it in its release, and
         * it is somebody else's by now (M-165's rule for a port). */
        nt_ob_lock();
        if (g_job[at].used && g_job[at].claim == claim && !g_job[at].attached) {
            g_job[at].open = 0;
        }
        nt_ob_unlock();
        nt_job_look();
    }
    return r;
}

/* The job a handle names, or for none the caller's own. *f is a reference to
 * put, or null; the job stays while it is held, or the caller is in it. */
static uint32_t job_ref(uint64_t h, uint32_t need, vibeos_file_t **f, int *job) {
    int slot;
    uint32_t seq, ended, st;
    const nt_member_t *m;

    *f = 0;
    if (h != 0u) {
        st = nt_handle_ref(h, &g_nt_job_ops, need, f, 0);
        if (st == VIBEOS_STATUS_SUCCESS) {
            nt_ob_lock();
            *job = nt_ob_of(*f)->u.jb.job;
            nt_ob_unlock();
        }
        return st;
    }
    st = nt_process_where(VIBEOS_NT_CURRENT_PROCESS, 0, &slot, &seq, &ended);
    if (st == VIBEOS_STATUS_SUCCESS) {
        nt_ob_lock();
        m = member_of(slot, seq);
        *job = m ? m->job : -1;
        nt_ob_unlock();
        st = m ? st : VIBEOS_STATUS_ACCESS_DENIED;
    }
    return st;
}

/* NtAssignProcessToJobObject(Job, Process). */
static long nt_assign_job(uint64_t job, uint64_t process) {
    vibeos_procstate_t *ps;
    vibeos_file_t *f;
    nt_member_t *m;
    int slot = -1, j, in = -1, refused = 0;
    uint32_t seq = 0, ended = 0, st = nt_handle_ref(job, &g_nt_job_ops, JOB_ASSIGN_PROCESS, &f, 0);

    if (st != VIBEOS_STATUS_SUCCESS) {
        return NT_STATUS(st);
    }
    st = nt_process_ps_get(process, PROCESS_JOIN_RIGHTS, &ps);   /* whose it is, judged again */
    if (st == VIBEOS_STATUS_SUCCESS) {
        ks_procstate_put(ps);
        st = nt_process_where(process, PROCESS_JOIN_RIGHTS, &slot, &seq, &ended);
    }
    if (st == VIBEOS_STATUS_SUCCESS && (ended || slot >= (int)NT_JOB_SLOTS)) {
        st = VIBEOS_STATUS_PROCESS_IS_TERMINATING;
    }
    if (st != VIBEOS_STATUS_SUCCESS) {
        vibeos_file_put(f);
        return NT_STATUS(st);
    }
    nt_ob_lock();
    members_settle();
    j = nt_ob_of(f)->u.jb.job;
    m = member_of(slot, seq);
    if (m) {
        in = m->job;
        st = m->ended ? VIBEOS_STATUS_PROCESS_IS_TERMINATING : st;
    }
    if (st != VIBEOS_STATUS_SUCCESS || job_within(in, j)) {
        ;   /* ending, or there already */
    } else {
        const int nest = in >= 0 && !job_within(j, in);

        if (nest && (g_job[j].parent >= 0 || g_job[j].total != 0u)) {
            st = VIBEOS_STATUS_ACCESS_DENIED;   /* a place of its own already */
        } else if (job_full(j, in)) {
            st = VIBEOS_STATUS_QUOTA_EXCEEDED;
            refused = 1;
        } else {
            int k;

            if (nest) {   /* under the one the process is in */
                g_job[j].parent = in;
                g_job[in].children++;
            }
            for (k = j; k >= 0 && k != in; k = g_job[k].parent) {
                g_job[k].active++;
            }
            member_join(j, in, slot, seq);
        }
    }
    nt_ob_unlock();
    vibeos_file_put(f);
    if (refused) {
        nt_process_end(slot, seq, st);   /* one too many is ended, as Windows has it */
    }
    return NT_STATUS(st);
}

/* NtIsProcessInJob(Process, Job): in that one, or for none in any. */
static long nt_is_in_job(uint64_t process, uint64_t job) {
    vibeos_file_t *f = 0;
    const nt_member_t *m;
    int slot, in;
    uint32_t seq, ended, st = VIBEOS_STATUS_SUCCESS;

    if (job != 0u) {
        st = nt_handle_ref(job, &g_nt_job_ops, JOB_QUERY, &f, 0);
    }
    if (st == VIBEOS_STATUS_SUCCESS) {
        st = nt_process_where(process, 0x1000u /* QUERY_LIMITED_INFORMATION */, &slot, &seq, &ended);
        if (st == VIBEOS_STATUS_ACCESS_DENIED) {
            st = nt_process_where(process, 0x0400u /* QUERY_INFORMATION */, &slot, &seq, &ended);
        }
    }
    if (st == VIBEOS_STATUS_SUCCESS) {
        nt_ob_lock();
        m = member_of(slot, seq);
        in = m && (!f || job_within(m->job, nt_ob_of(f)->u.jb.job));
        nt_ob_unlock();
        st = in ? VIBEOS_STATUS_PROCESS_IN_JOB : VIBEOS_STATUS_PROCESS_NOT_IN_JOB;
    }
    if (f) {
        vibeos_file_put(f);
    }
    return NT_STATUS(st);
}

/* NtTerminateJobObject(Job, ExitStatus). */
static long nt_terminate_job(uint64_t job, uint32_t status) {
    vibeos_file_t *f;
    int j;
    uint32_t st = nt_handle_ref(job, &g_nt_job_ops, JOB_TERMINATE, &f, 0);

    if (st != VIBEOS_STATUS_SUCCESS) {
        return NT_STATUS(st);
    }
    nt_ob_lock();
    j = nt_ob_of(f)->u.jb.job;
    if (g_job[j].active != 0u) {
        g_job[j].terminating = 1;
    } else {
        g_job[j].signaled = 1;
    }
    nt_ob_unlock();
    job_end_all(j, status);
    vibeos_file_put(f);
    return NT_STATUS(st);
}

/* ---- what is asked of one, and what it is told ----------------------------------------- */

/* The ids of a job's processes, in the order they came: as many as fit. */
static uint32_t job_list(int j, uint64_t buf, uint32_t len, uint32_t *need) {
    uint64_t ids[NT_JOB_SLOTS];
    uint32_t n = 0, i, head[2], from = 0, fit;

    nt_ob_lock();
    members_settle();
    for (;;) {
        const nt_member_t *next = 0;

        for (i = 0; i < NT_JOB_SLOTS; i++) {
            const nt_member_t *m = &g_member[i];

            if (m->job >= 0 && !m->ended && job_within(m->job, j) && (n == 0u || m->order > from) &&
                (!next || m->order < next->order)) {
                next = m;
            }
        }
        if (!next) {
            break;
        }
        from = next->order;
        ids[n++] = next->pid;
    }
    nt_ob_unlock();
    if (len < VIBEOS_JOB_PIDS_LIST) {
        return VIBEOS_STATUS_INFO_LENGTH_MISMATCH;
    }
    fit = (len - VIBEOS_JOB_PIDS_LIST) / 8u;
    fit = fit < n ? fit : n;
    head[0] = n;
    head[1] = fit;
    *need = VIBEOS_JOB_PIDS_LIST + 8u * fit;
    if (nt_copy_out(buf, head, sizeof(head)) != 0 || nt_copy_out(buf + VIBEOS_JOB_PIDS_LIST, ids, 8ull * fit) != 0) {
        return VIBEOS_STATUS_ACCESS_VIOLATION;
    }
    return fit < n ? VIBEOS_STATUS_BUFFER_OVERFLOW : VIBEOS_STATUS_SUCCESS;
}

/* NtQueryInformationJobObject(Job, Class, Buffer, Length, ReturnLength). The
 * processor time in the accounting is 0: nothing here adds it up. */
static long nt_query_job(uint64_t h, uint32_t cls, uint64_t buf, uint32_t len, uint64_t ret_u) {
    union {
        vibeos_nt_job_accounting_t a;
        vibeos_nt_job_limits_t l;
        uint8_t b[sizeof(vibeos_nt_job_limits_t)];
    } u;
    vibeos_file_t *f;
    uint32_t need, i, st;
    int j;

    switch (cls) {
        case VIBEOS_JOB_BASIC_ACCOUNTING: need = sizeof(vibeos_nt_job_accounting_t); break;
        case VIBEOS_JOB_BASIC_LIMITS: need = VIBEOS_JOB_BASIC_LIMITS_SIZE; break;
        case VIBEOS_JOB_EXTENDED_LIMITS: need = sizeof(vibeos_nt_job_limits_t); break;
        case VIBEOS_JOB_PROCESS_IDS: need = 0; break;
        default: return NT_STATUS(VIBEOS_STATUS_INVALID_INFO_CLASS);
    }
    if (need != 0u && len != need) {
        return NT_STATUS(VIBEOS_STATUS_INFO_LENGTH_MISMATCH);
    }
    st = job_ref(h, JOB_QUERY, &f, &j);
    if (st != VIBEOS_STATUS_SUCCESS) {
        return NT_STATUS(st);
    }
    for (i = 0; i < sizeof(u.b); i++) {
        u.b[i] = 0;
    }
    if (cls == VIBEOS_JOB_PROCESS_IDS) {
        st = job_list(j, buf, len, &need);
    } else {
        nt_ob_lock();
        if (cls == VIBEOS_JOB_BASIC_ACCOUNTING) {
            u.a.total = g_job[j].total;
            u.a.active = g_job[j].active;
        } else {
            u.l.flags = g_job[j].limits & (cls == VIBEOS_JOB_BASIC_LIMITS ? LIMITS_BASIC : LIMITS_ALL);
            u.l.active_max = g_job[j].active_max;
        }
        nt_ob_unlock();
        st = nt_copy_out(buf, u.b, need) != 0 ? VIBEOS_STATUS_ACCESS_VIOLATION : st;
    }
    if (f) {
        vibeos_file_put(f);
    }
    if ((st == VIBEOS_STATUS_SUCCESS || st == VIBEOS_STATUS_BUFFER_OVERFLOW) && ret_u != 0u &&
        nt_copy_out(ret_u, &need, sizeof(need)) != 0) {
        st = VIBEOS_STATUS_ACCESS_VIOLATION;
    }
    return NT_STATUS(st);
}

/* The port told of what happens in job `j`, once, and first of who is in it. */
static uint32_t job_port(int j, uint64_t key, uint64_t port) {
    vibeos_file_t *p;
    uint32_t i, st = nt_handle_ref(port, &g_nt_iocp_ops, VIBEOS_IO_COMPLETION_MODIFY_STATE, &p, 0);

    if (st != VIBEOS_STATUS_SUCCESS) {
        return st;
    }
    nt_ob_lock();
    if (g_job[j].port) {
        st = VIBEOS_STATUS_INVALID_PARAMETER;
    } else {
        g_job[j].port = p;
        g_job[j].port_key = key;
        p = 0;
        for (i = 0; i < NT_JOB_SLOTS; i++) {
            if (g_member[i].job >= 0 && !g_member[i].ended && job_within(g_member[i].job, j)) {
                job_tell(&g_job[j], JOB_MSG_NEW_PROCESS, g_member[i].pid);
            }
        }
    }
    nt_ob_unlock();
    if (p) {
        vibeos_file_put(p);
    }
    return st;
}

/* NtSetInformationJobObject(Job, Class, Buffer, Length). A limit that is not
 * enforced here is refused, not taken and forgotten. */
static long nt_set_job(uint64_t h, uint32_t cls, uint64_t buf, uint32_t len) {
    vibeos_nt_job_limits_t l;
    uint64_t port[2] = { 0, 0 };
    vibeos_file_t *f;
    uint32_t need, known = LIMITS_ALL, st;
    int j;

    switch (cls) {
        case VIBEOS_JOB_BASIC_LIMITS: need = VIBEOS_JOB_BASIC_LIMITS_SIZE; known = LIMITS_BASIC; break;
        case VIBEOS_JOB_EXTENDED_LIMITS: need = sizeof(l); break;
        case VIBEOS_JOB_PORT: need = sizeof(port); break;
        default: return NT_STATUS(VIBEOS_STATUS_INVALID_INFO_CLASS);
    }
    if (len != need) {
        return NT_STATUS(VIBEOS_STATUS_INFO_LENGTH_MISMATCH);
    }
    if (nt_copy_in(cls == VIBEOS_JOB_PORT ? (void *)port : (void *)&l, buf, need) != 0) {
        return NT_STATUS(VIBEOS_STATUS_ACCESS_VIOLATION);
    }
    st = nt_handle_ref(h, &g_nt_job_ops, JOB_SET_ATTRIBUTES, &f, 0);
    if (st != VIBEOS_STATUS_SUCCESS) {
        return NT_STATUS(st);
    }
    nt_ob_lock();
    j = nt_ob_of(f)->u.jb.job;
    nt_ob_unlock();
    if (cls == VIBEOS_JOB_PORT) {
        st = job_port(j, port[0], port[1]);
    } else if ((l.flags & ~known) != 0u || ((l.flags & LIMIT_ACTIVE_PROCESS) && l.active_max == 0u)) {
        st = VIBEOS_STATUS_INVALID_PARAMETER;
    } else if ((l.flags & ~LIMITS_DONE) != 0u) {
        st = VIBEOS_STATUS_NOT_SUPPORTED;
    } else {
        nt_ob_lock();
        g_job[j].limits = (g_job[j].limits & ~known) | l.flags;
        g_job[j].active_max = (l.flags & LIMIT_ACTIVE_PROCESS) ? l.active_max : 0u;
        nt_ob_unlock();
    }
    vibeos_file_put(f);
    return NT_STATUS(st);
}

#define NT_JOB_SERVICES(X) \
    X(VIBEOS_NT_NR_NtCreateJobObject, NtCreateJobObject, FCNTL, PTRS(OUT(0, 8)), \
      nt_create_job(ARG(0), NT_ARG32(1), ARG(2))) \
    X(VIBEOS_NT_NR_NtOpenJobObject, NtOpenJobObject, FCNTL, PTRS(OUT(0, 8)), \
      nt_create_common(&g_nt_job_ops, ARG(0), NT_ARG32(1), ARG(2), 1, 0, 0)) \
    X(VIBEOS_NT_NR_NtAssignProcessToJobObject, NtAssignProcessToJobObject, FCNTL, NOPTR, \
      nt_assign_job(ARG(0), ARG(1))) \
    X(VIBEOS_NT_NR_NtIsProcessInJob, NtIsProcessInJob, IDENTITY_GET, NOPTR, nt_is_in_job(ARG(0), ARG(1))) \
    X(VIBEOS_NT_NR_NtTerminateJobObject, NtTerminateJobObject, EXIT_GROUP, NOPTR, \
      nt_terminate_job(ARG(0), NT_ARG32(1))) \
    X(VIBEOS_NT_NR_NtQueryInformationJobObject, NtQueryInformationJobObject, IDENTITY_GET, \
      PTRS(NT_OUT_BUF(2, 3), OUT_OPT(4, 4)), \
      nt_query_job(ARG(0), NT_ARG32(1), ARG(2), NT_ARG32(3), ARG(4))) \
    X(VIBEOS_NT_NR_NtSetInformationJobObject, NtSetInformationJobObject, FCNTL, PTRS(NT_IN_BUF(2, 3)), \
      nt_set_job(ARG(0), NT_ARG32(1), ARG(2), NT_ARG32(3)))

NT_DEFINE_SERVICES(job, NT_JOB_SERVICES)
