/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef VIBEOS_NT_INTERNAL_H
#define VIBEOS_NT_INTERNAL_H

/* What the NT handlers share (docs/abi/windows.md W1).
 *
 * The same rules as the Linux handlers': nothing here names the architecture -
 * the kernel is reached through vibeos/ksvc.h alone, so these files run on the
 * host against tests/kernel/ksvc_fake.c - every user pointer is judged before it
 * is used, and every structure copied to or from a program is declared in
 * vibeos/nt_layout.h. */

#include <stdint.h>

#include "vibeos/ksvc.h"
#include "vibeos/abi.h"
#include "vibeos/abi_nt.h"
#include "vibeos/abi_rows.h"
#include "vibeos/nt_layout.h"
#include "vibeos/procstate.h"
#include "vibeos/fdtable.h"
#include "vibeos/file.h"
#include "vibeos/fileops.h"
/* For the kernel's error numbers (VIBEOS_E*), which the file layer answers in
 * whichever personality asked - they are Linux's numbers because Linux was the
 * first to need them, and nt_status_of_errno is where NT translates them. */
#include "vibeos/abi_linux.h"

/* A table of rows, as LINUX_DEFINE_SYSCALLS makes one: X(nr, name, op, ptrs,
 * expr), with the number spelled VIBEOS_NT_NR_<name>. */
#define NT_DEFINE_SERVICES(topic, LIST) VIBEOS_DEFINE_SYSCALLS(nt, topic, LIST)

/* A buffer whose length is another argument. Windows' lengths are ULONG, and in
 * its calling convention the upper half of a register holding a 32-bit
 * argument is whatever the caller left there - so the length is read as 32
 * bits, never 64, by the descriptor and by the handler alike. */
#define NT_OUT_BUF(a, la) PTR_(a, VIBEOS_PTR_WRITE | VIBEOS_PTR_LEN32, (la) + 1, 1, 0, 0, 0)
#define NT_IN_BUF(a, la)  PTR_(a, VIBEOS_PTR_LEN32, (la) + 1, 1, 0, 0, 0)
#define NT_ARG32(i)       ((uint64_t)(uint32_t)ARG(i))

/* An NTSTATUS as a handler returns it: zero-extended, as rax carries it. */
#define NT_STATUS(s) ((long)(uint32_t)(s))

/* The one call site of ks_user_ok for this personality (dispatch.c). */
int nt_user_ok(uint64_t base, uint64_t len, int write);
/* Copies to and from the calling program's memory: 0, or -1 for a range that
 * is not the program's or a page that faulted (dispatch.c). */
int nt_copy_in(void *dst, uint64_t src, uint64_t len);
int nt_copy_out(uint64_t dst, const void *src, uint64_t len);
/* Who is asking: the calling process's credentials, root for the kernel
 * itself (file.c). */
void nt_cred(vibeos_cred_t *out);
/* The calling thread's x87/SSE state into and out of a CONTEXT in the
 * program's memory, at FltSave (thread.c). 0, or -1. */
int nt_context_fpu_out(uint64_t ctx_u);
int nt_context_fpu_in(uint64_t ctx_u, uint32_t flags);

/* A handle, as W1 has them: a descriptor of the process's table, (fd + 1) * 4.
 * Windows' handles are multiples of four counted from four, and the program's
 * standard handles - set from descriptors 0, 1 and 2 when it starts - are the
 * ones W1 uses. W2's object manager replaces this with handles of their own;
 * until then a handle and a descriptor are the same entry, which is why NT and
 * Linux code may share the table without disagreeing about it. The reference
 * returned is the caller's to put. */
vibeos_file_t *nt_file_get(uint64_t handle, uint32_t need, uint32_t *granted);
/* The file OBJECT_ATTRIBUTES name, opened to read and write for the kernel to
 * keep, judged and claimed as the caller's own open of it would be; no handle.
 * The reference is the caller's (file.c, for key.c's hives). */
uint32_t nt_file_open_kept(uint64_t oa, vibeos_file_t **f);
#define NT_FILE_READ_DATA  0x0001u
#define NT_FILE_WRITE_DATA 0x0002u
uint64_t nt_handle_of_fd(uint32_t fd);

/* An errno a file operation answered, as the NTSTATUS Windows gives for it. */
uint32_t nt_status_of_errno(long err);
uint32_t nt_status_of_open(long err);   /* and of a walk to a name (file.c) */

/* ---- the object manager (object.c, W2) --------------------------------------------- */

#define NT_OB_MAX 1024u
/* The most objects one process may have made and still have alive: a quarter of
 * the table, as M-092 bounds the timers - one process making events in a loop
 * took all there were and every other process's NtCreate failed (M-110). It was
 * 64, which is one wait's worth of events: a program that made that many beside
 * anything else was refused the last ones. */
#define NT_OB_PER_PROCESS (NT_OB_MAX / 4u)
#define NT_NAME_MAX 128u   /* characters of an object's name; more is refused */
/* And of a path to a file, which any name a program gives may be: Windows' own
 * MAX_PATH is 260, and it was refused past 128 until M-262. */
#define NT_PATH_CHARS 512u

struct nt_ob;

/* The keys a keyed event tracks at once: a key with a waiter or a release
 * pending holds a slot (W5 step 7). */
#define NT_KEYED_SLOTS 16u
typedef struct {
    uint64_t key;
    uint32_t owner;      /* handle 0's: the process, whose key it is; else 0 */
    uint32_t waiting;
    uint32_t released;
} nt_keyed_t;

#define VIBEOS_STATUS_INVALID_PARAMETER_MIX 0xC0000030u

/* An NT object type: a description type's operations carry one. */
typedef struct vibeos_nt_type {
    const char *name;            /* "Event", as NtQueryObject names it        */
    uint32_t all_access;         /* what GENERIC_ALL and MAXIMUM_ALLOWED give */
    uint32_t generic_read;
    uint32_t generic_write;
    uint32_t generic_execute;
    /* Waiting, under the object lock: is it signalled for thread `tid`, and
     * what acquiring it costs. Null for a type nobody waits on. */
    int (*signaled)(struct nt_ob *o, uint32_t tid);
    uint32_t (*acquire)(struct nt_ob *o, uint32_t tid);   /* a WAIT_0 or ABANDONED_WAIT_0 offset */
    uint32_t valid_more;         /* rights a handle may hold that "all" leaves out */
} nt_type_t;

/* An object for the calling process or thread, as its pseudo-handle names it:
 * the caller's reference, in no table yet. */
uint32_t nt_process_self(vibeos_file_t **out);
uint32_t nt_thread_self(vibeos_file_t **out);

/* One object's state. The description is the object; this is what it holds. */
typedef struct nt_ob {
    uint32_t used;
    uint32_t owner;               /* the process that made it, for its share     */
    uint32_t charged;             /* the user whose share it is of, 0 for root's (M-284) */
    uint32_t owner_uid;           /* whose it is, until descriptors exist (#170) */
    vibeos_file_t *file;          /* no reference: the description owns the slot */
    uint32_t serial;              /* which object: a slot is used again          */
    uint32_t parent;              /* its directory's, 0 for one of the system's  */
    uint16_t name[NT_NAME_MAX];
    uint32_t name_len;            /* characters; 0 for an unnamed object         */
    uint32_t name_ci;
    uint32_t waiters;             /* threads in a wait naming it now             */
    union {
        struct {
            uint32_t kind;        /* VIBEOS_NT_NOTIFICATION_EVENT or _SYNCHRONIZATION_ */
            int32_t state;
            uint32_t pulses;      /* every NtPulseEvent: a waiter that saw it begin
                                   * and end while it waited is satisfied by it    */
            uint32_t pulse_open;  /* a synchronization event's pulse no waiter has
                                   * taken yet - only one present at it may (#278) */
        } ev;
        struct {
            uint32_t owner;       /* thread id, 0 when free                     */
            uint32_t count;       /* recursion                                   */
            uint32_t abandoned;
        } mu;
        struct {
            int32_t count;
            int32_t max;
        } sem;
        struct {
            int port;             /* its queue in iocp.c's table, -1 once gone */
        } io;
        struct {
            uint32_t kind;        /* NotificationTimer 0, SynchronizationTimer 1 */
            uint32_t armed;
            uint32_t state;
            uint64_t due;         /* in ticks                                  */
            uint64_t period;      /* in ticks; 0 for a one-shot timer          */
            uint64_t apc;         /* its completion routine, 0 for none        */
            uint64_t apc_ctx;
            uint64_t apc_at;      /* the due time that called for it, in ticks */
            int apc_slot;         /* the thread that set it, and which tenancy */
            uint32_t apc_seq;
            uint32_t apc_fired;   /* due, and not run yet                      */
        } tm;
        struct {
            nt_keyed_t slot[NT_KEYED_SLOTS];
        } ke;
        struct {
            int slot;             /* the task, -1 until it is made             */
            uint32_t seq;         /* and which tenancy of the slot it is       */
            uint32_t tid;
            uint32_t pid;
            uint64_t teb;
            uint32_t exit_code;   /* STILL_ACTIVE until it ends                */
            uint32_t ended;       /* it ended through NtTerminateThread        */
            uint64_t start;       /* the routine it was made with              */
            uint32_t hidden;      /* THREAD_CREATE_FLAGS_HIDE_FROM_DEBUGGER     */
        } th;
        struct {
            int slot;             /* the process's first task                  */
            uint32_t seq;         /* and which tenancy of the slot it is       */
            uint32_t pid;
            uint32_t exit_code;   /* STILL_ACTIVE until it is seen to end      */
            uint32_t ended;
        } pr;
        struct {
            vibeos_file_t *file;  /* a reference: the image's file             */
            uint64_t image_size;  /* an image's span, a data section's size */
            uint32_t data;        /* a data section (W3), not an image        */
            uint32_t shared;      /* its views map the file's own pages       */
            uint32_t protect;     /* the section's page protection            */
            uint32_t attributes;  /* SEC_*, as NtQuerySection reports them    */
        } sec;
        struct {
            int job;              /* its entry in job.c's table               */
        } jb;
        struct {
            uint32_t system;      /* one of the system's, there without this  */
            uint32_t len;         /* a symbolic link's target, in characters  */
            uint16_t target[NT_NAME_MAX];
        } dir;
    } u;
} nt_ob_t;

typedef struct {
    uint16_t chars[NT_PATH_CHARS];
    uint32_t len;
    int insensitive;
    int null;          /* no string at all, which is not an empty one          */
    /* Where the walk starts, when it is from a directory's handle: past its
     * own name, in the directory of this serial. */
    uint32_t base;
    uint32_t from;
    /* What the walk found: the directory's serial, and one of the system's
     * names (its place in object.c's list and one), or 0. */
    uint32_t parent;
    uint32_t system;
} nt_name_t;

void nt_ob_lock(void);
/* Must this task's wait end, for a signal? (sync.c) */
int nt_interrupted(int me);
void nt_ob_unlock(void);
void nt_ob_reset(void);
nt_ob_t *nt_ob_of(const vibeos_file_t *f);
/* Every live object of `ops`'s type, to `fn` - under the object lock, which the
 * caller holds (W5: a thread's end told to its handles). */
void nt_ob_each(const vibeos_file_ops_t *ops, void (*fn)(nt_ob_t *o, void *ctx), void *ctx);
void nt_ob_release(vibeos_file_t *f);   /* a type's release */

/* OBJECT_ATTRIBUTES from a program: the name and the attributes. A status. */
uint32_t nt_read_attributes(uint64_t oa, nt_name_t *out, uint32_t *attributes);
/* The same for an object, whose name may be in a directory held by its handle:
 * `*root` is that directory, the caller's to put, or null. */
uint32_t nt_read_object_attributes(uint64_t oa, nt_name_t *out, uint32_t *attributes, vibeos_file_t **root);
/* The `i`th name in directory `f`, as the caller sees it: 0 past the last. */
typedef struct {
    uint16_t name[NT_NAME_MAX];
    uint32_t len;
    const char *type;
} nt_ob_entry_t;
int nt_ob_entry(const vibeos_file_t *f, uint32_t i, nt_ob_entry_t *out);
/* A new object of `ops`'s type, or - for a name that exists - the one there,
 * with OBJECT_NAME_EXISTS; the reference is the caller's. */
uint32_t nt_ob_create(const vibeos_file_ops_t *ops, nt_name_t *name, uint32_t attributes,
                      vibeos_file_t **out, int *existed,
                      void (*init)(struct nt_ob *o, const void *ctx), const void *ctx);
uint32_t nt_ob_open(const vibeos_file_ops_t *ops, nt_name_t *name, vibeos_file_t **out);
/* What `want` grants of `ops`'s type: the generic rights mapped onto its own. */
uint32_t nt_rights_known(const vibeos_file_ops_t *ops, uint32_t want);
uint32_t nt_map_access(const vibeos_file_ops_t *ops, uint32_t want);
/* What the caller may hold of an object it found by name rather than made,
 * until objects carry security descriptors (#170): everything for its owner
 * and root, waiting and reading its security for anyone else. SUCCESS with
 * *granted, or ACCESS_DENIED for a request past that. */
uint32_t nt_ob_authorize(const vibeos_file_t *f, uint32_t want, uint32_t mapped, uint32_t *granted);
uint32_t nt_map_access_with(const nt_type_t *t, uint32_t want);
/* For NtQueryObject (object.c): what a plain file's handle is of, and the names
 * a file and a key have as objects - UTF-16 into `out` (`cap` bytes), the size
 * in bytes, which is more than `cap` when it did not fit. */
const nt_type_t *nt_file_nt_type(void);
/* The name of the image at `exe`, a path of the kernel's, in UTF-16 at `out`:
 * the device's (\Device\HarddiskVolume1\...) or, `win32`, the drive's (C:\...).
 * Its size in bytes, written only if it fits; 0 for one out of the caller's root. */
/* A region of a view - a section's or an image's - and not private memory. */
static inline int nt_is_view(const vibeos_vma_t *r) {
    return r->backing != VIBEOS_BACKING_ANON || (r->alloc_prot & VIBEOS_NT_ALLOC_IMAGE) != 0u;
}
/* A view of memory that is only reserved (SEC_RESERVE), which is the section's
 * to commit: a page of it committed through one view is there in every other,
 * of any process. The section's file says which: it has them. Here a page still
 * says it is reserved until somebody asks, and nt_view_settle is the asking: it
 * maps those of [start, end) the section has by now. nt_view_commit gives the
 * section the rest of them first. 0, or -1 for no memory. Under the mm lock. */
static inline int nt_view_reserves(const vibeos_vma_t *r) {
    return r->backing == VIBEOS_BACKING_SHARED && (r->backing_offset & VIBEOS_MM_MAPPED_TAG) != 0u;
}
int nt_view_settle(vibeos_vmspace_t *v, vibeos_procstate_t *ps, uint64_t start, uint64_t end);
int nt_view_commit(vibeos_vmspace_t *v, vibeos_procstate_t *ps, uint64_t start, uint64_t end);
uint32_t nt_image_name(const char *exe, int win32, uint8_t *out, uint32_t cap);
/* Ticks of CPU time in the 100 ns Windows counts it in. */
uint64_t nt_ticks_to_100ns(uint64_t ticks);
uint32_t nt_file_object_name(const vibeos_file_t *f, uint8_t *out, uint32_t cap);
uint32_t nt_key_object_name(const vibeos_file_t *f, uint8_t *out, uint32_t cap);
/* Reset (set = 0) or set an event handle for an I/O (sync.c). */
uint32_t nt_io_event(uint64_t h, int set);
/* Committed read-write memory of the calling process's, `size` bytes, placed
 * by the kernel, and giving it back (memory.c): a thread's TEB and stack (W5). */
uint32_t nt_alloc_rw(uint64_t size, uint64_t *base);
/* May a caller name [base, base + len) as the place of something new? What
 * ks_user_fixed_ok allows, and the arena below four gigabytes that this
 * personality places things in itself. */
int nt_fixed_ok(uint64_t base, uint64_t len);
/* A process a memory call is about, held for the call: its state, its address
 * space - pinned when it is another's, so an exit or exec there cannot free
 * the tables under the call - and the slot and tenancy of a task of it (W7). */
typedef struct {
    vibeos_procstate_t *ps;
    vibeos_vmspace_t v;
    int pin;   /* -1: the caller's own, nothing held */
    int slot;
    uint32_t seq;
} nt_mm_t;
#define NT_MM_NONE { 0, { 0, 0 }, -1, -1, 0 }
/* The handle must grant `need`; the pseudo-handle for oneself grants all. */
uint32_t nt_mm_get(uint64_t process, uint32_t need, nt_mm_t *m);
void nt_mm_put(nt_mm_t *m);
/* The mm lock of the process held: nonzero when the wait was interrupted. */
int nt_mm_lock(vibeos_procstate_t *ps);
/* Where the kernel may place an allocation it chooses the address of: at or
 * above `lo`, ending at or below `hi` (0: anywhere), at a multiple of `align`
 * (0: 64 KiB). NtAllocateVirtualMemoryEx's MEM_ADDRESS_REQUIREMENTS. */
typedef struct {
    uint64_t lo;
    uint64_t hi;
    uint64_t align;
} nt_place_t;

/* PAGE_WRITECOPY, executable or not. */
int nt_copies(uint32_t protect);
/* A read is about to fill [base, base + len) of the calling process: every page
 * of it counts as written to NtGetWriteWatch, whatever the read then brings. */
void nt_watch_filled(uint64_t base, uint64_t len);
/* The ceiling ZeroBits sets, for a value a service has let through: 0 is none. */
uint64_t nt_zero_bits_top(uint64_t zero_bits);
/* The extended parameters: the place, the attribute flags, the image's machine. */
uint32_t nt_ext_params(uint64_t params_u, uint64_t count, nt_place_t *at, uint32_t *attributes,
                       uint32_t *machine);
uint32_t nt_mm_alloc_rw(nt_mm_t *m, uint64_t size, uint64_t *base);
/* A thread's stack: `reserve` bytes at *base, the last `commit` committed and
 * the page below them a guard. */
uint32_t nt_mm_alloc_stack(nt_mm_t *m, uint64_t zero_bits, uint64_t reserve, uint64_t commit, uint64_t *base);
void nt_mm_free(nt_mm_t *m, uint64_t base, uint64_t size);
/* The ending thread's stack and TEB, given back. Only from its own exit. */
void nt_thread_memory_release(int slot);
uint32_t nt_mm_write(nt_mm_t *m, uint64_t va, void *src, uint64_t len);

/* ---- the registry (key.c, W8 step 3) ------------------------------------------------ */

extern const vibeos_file_ops_t g_nt_key_ops;
/* As a reboot leaves it: pending changes written, started again from its
 * hives at the next call. */
void nt_reg_restart(void);
void nt_reg_settle(int now);   /* pending changes written: due ones, or all */
void nt_free_alloc(uint64_t base, uint64_t size);
extern const vibeos_file_ops_t g_nt_thread_ops;
/* A handle in *out for the thread in `slot` - a new process's first (W6). */
uint32_t nt_thread_handle_for(int slot, uint32_t want, uint64_t out);
/* A CONTEXT's integer and control registers, to and from the machine's
 * (thread.c): NtGetContextThread, NtContinue, the APC and exception frames. */
void nt_context_from_regs(const vibeos_uregs_t *r, uint8_t *ctx, uint32_t flags);
void nt_context_to_regs(const uint8_t *ctx, vibeos_uregs_t *r, uint32_t flags);
/* Ticks since boot as a FILETIME: 100 ns since 1601, on the clock NtQuerySystemTime uses. */
uint64_t nt_ticks_to_filetime(uint64_t ticks);
/* Is there a file to run at `path`, a VFS path, for the calling process?
 * A status: NtCreateUserProcess refuses before it makes anything (W6). */
uint32_t nt_image_present(const char *path);
/* The process state a process handle names, with a reference the caller gives
 * back with ks_procstate_put - pinned, so a process that ends meanwhile leaves
 * the structure where it is (W6: a handle duplicated into it). A status. */
uint32_t nt_process_ps_get(uint64_t h, uint32_t need, vibeos_procstate_t **out);
/* The same, and the slot and tenancy of a task of that process: what an
 * address space is pinned by (ks_aspace_pin, W7 step 1). */
uint32_t nt_process_ps_slot_get(uint64_t h, uint32_t need, vibeos_procstate_t **out, int *slot,
                                uint32_t *seq);
/* An NT path - "\??\C:\..." - as the VFS path it names. A status. */
uint32_t nt_vfs_path(const nt_name_t *n, char *out, uint32_t cap);
/* A handle for `f`, taking over the caller's reference (released on failure). */
uint32_t nt_handle_install(vibeos_file_t *f, uint32_t access, uint32_t attributes,
                           uint64_t *handle);
/* The description `h` names - of `ops`'s type, if not null - and the handle's
 * granted rights, which must include `need`. The reference is the caller's. */
uint32_t nt_handle_ref(uint64_t h, const vibeos_file_ops_t *ops, uint32_t need,
                       vibeos_file_t **out, uint32_t *granted);
uint32_t nt_close_handle(uint64_t h);

/* ---- memory (memory.c, W3) ---------------------------------------------------------- */

/* A PAGE_* protection as a region's, or -1 for one Windows refuses. The
 * copy-on-write pair is taken: private memory's allocation refuses it itself. */
int nt_prot_to_region(uint32_t page, vibeos_prot_t *out);
/* A fault at `addr`: no guard page, one whose touch the program is told of,
 * the caller's stack grown - the access is tried again - or at its end. */
#define NT_GUARD_NONE     0
#define NT_GUARD_RAISE    1
#define NT_GUARD_GREW     2
#define NT_GUARD_OVERFLOW 3
int nt_guard_touched(uint64_t addr);
/* Grow the calling thread's stack until [base, base + len) is part of it, as
 * the program touching it would. 1 if it grew, 0 if the range is not the
 * stack's to grow to. */
int nt_stack_reach(uint64_t base, uint64_t len);
/* The question under nt_user_ok, asked without growing anything: only for the
 * code that grows the stack. */
int nt_user_there(uint64_t base, uint64_t len, int write);

/* ---- creating objects and waiting on them (sync.c) ---------------------------------- */

/* NtCreate<type> and NtOpen<type>'s shared part. `init` sets a new object's
 * state from `args`; an existing named object keeps its own. */
long nt_create_common(const vibeos_file_ops_t *ops, uint64_t handle_u, uint32_t want,
                      uint64_t oa, int open_only,
                      void (*init)(nt_ob_t *o, const void *ctx), const void *ctx);
/* The same, and the object the handle names, with a reference of its own, for
 * a caller that goes on to set it up (M-175): reading the handle back from
 * user memory let a sibling thread swap another object's in first. */
long nt_create_common_obj(const vibeos_file_ops_t *ops, uint64_t handle_u, uint32_t want,
                          uint64_t oa, int open_only,
                          void (*init)(nt_ob_t *o, const void *ctx), const void *ctx,
                          vibeos_file_t **obj, uint64_t *handle);
/* Take `h` out of `ps`'s table only if it still names `f`. */
void nt_handle_uninstall_in(vibeos_procstate_t *ps, uint64_t h, const vibeos_file_t *f);
/* Wait for `n` handles - all, or any - until the timeout (a user pointer to an
 * NT time, 0 for none). An NTSTATUS. */
long nt_wait(uint32_t n, const uint64_t *handles, int all, int alertable, uint64_t timeout_u);
/* APCs (apc.c, W5 step 4): is one queued for `slot`; how an alertable wait
 * ends - USER_APC for a queued APC, ALERTED for the alert, 0 for neither; and
 * the delivery a service's result asks for - USER_APC with an APC queued
 * sends the frame into ntdll for it. */
int nt_apc_pending(int slot);
/* A completion routine of a timer the thread set, due and not run: 1, and with
 * `out` taken - the routine and its three arguments. Under the object lock. */
int nt_timer_apc(int slot, uint32_t seq, uint64_t out[4]);
uint32_t nt_alertable_end(int me);
uint64_t nt_wait_deadline(int64_t t);   /* sync.c: an NT timeout as a tick */
int nt_signal_ends_wait(int me);        /* sync.c: a signal that must end a wait */
void nt_iocp_reset(void);               /* iocp.c */
/* Watched directories (change.c): the answers this process is due, written by
 * whichever thread of it asks first; a thread's requests gone with it; and those
 * of a handle cancelled - all, or the one at `iosb` - and how many there were. */
void nt_change_reset(void);
void nt_change_deliver(void);
void nt_change_thread_gone(uint32_t tid);
uint32_t nt_change_cancel(const vibeos_file_t *f, uint64_t iosb, int any_thread);
void nt_wait_tick(void);                /* sync.c: a wait's look, a tick apart */
/* An APC for the thread that is `slot` in its tenancy `seq` (apc.c). */
uint32_t nt_apc_put(int slot, uint32_t seq, uint32_t tgid, uint64_t routine, uint64_t a1, uint64_t a2, uint64_t a3);
/* A path as UTF-16 at b + at, as much as fits below `cap`: its units (file.c). */
uint32_t nt_utf16_put(const char *s, uint8_t *b, uint32_t at, uint32_t cap);
#define NT_FILE_SYNCHRONOUS 0x30u       /* FILE_SYNCHRONOUS_IO_ALERT, _NONALERT, of an open's options */
/* Named pipes (pipe.c): the pipe's name inside an NT one, 0 for no pipe's;
 * opening one; and what the file services do with an end of one. */
void nt_pipe_reset(void);
uint32_t nt_pipe_name(const nt_name_t *n);
long nt_pipe_open(const nt_name_t *name, uint32_t at, uint32_t access, uint32_t attributes,
                  uint32_t disposition, uint32_t options, uint64_t out, uint64_t iosb_u);
int nt_pipe_is(const vibeos_file_t *f);
uint32_t nt_pipe_rw(vibeos_file_t *f, int write, uint64_t buf, uint32_t len, uint32_t *moved);
uint32_t nt_pipe_query(const vibeos_file_t *f, uint32_t cls, uint8_t *b);
uint32_t nt_pipe_set(vibeos_file_t *f, uint32_t mode, uint32_t nowait);
/* And of an end opened for overlapped I/O: what is asked and not waited for, as
 * a watched directory's above. */
enum { NT_PIPE_ASK_READ, NT_PIPE_ASK_WRITE, NT_PIPE_ASK_LISTEN };
typedef struct {
    uint64_t buf;
    uint32_t len;
    uint64_t event, apc, ctx, iosb;
} nt_pipe_ask_t;
int nt_pipe_async(const vibeos_file_t *f);
uint32_t nt_pipe_ask(vibeos_file_t *f, int kind, const nt_pipe_ask_t *a, uint32_t *moved);
uint32_t nt_pipe_cancel(const vibeos_file_t *f, uint64_t iosb, int any_thread);
void nt_pipe_deliver(void);
void nt_pipe_thread_gone(uint32_t tid);
/* What pipes and mailslots share: a device's name inside an NT one, their
 * names' case, and the handle an open of one gives. */
static inline uint16_t nt_device_up(uint16_t c) {
    return c >= 'a' && c <= 'z' ? (uint16_t)(c - 32u) : c;
}
uint32_t nt_device_name(const nt_name_t *n, const char *const at[2]);
long nt_device_handle(vibeos_file_t *f, uint32_t access, uint32_t attributes, uint64_t out,
                      uint64_t iosb_u, uint32_t info);
/* Mailslots (mailslot.c), by the same names. */
void nt_slot_reset(void);
uint32_t nt_slot_name(const nt_name_t *n);
long nt_slot_open(const nt_name_t *name, uint32_t at, uint32_t access, uint32_t attributes,
                  uint32_t disposition, uint32_t options, uint64_t out, uint64_t iosb_u);
int nt_slot_is(const vibeos_file_t *f);
uint32_t nt_slot_rw(vibeos_file_t *f, int write, uint64_t buf, uint32_t len, uint32_t *moved);
uint32_t nt_slot_query(const vibeos_file_t *f, vibeos_nt_mailslot_info_t *out);
uint32_t nt_slot_set(const vibeos_file_t *f, int64_t wait);
/* The compositor's connection (display.c), by the same names. */
int nt_display_is(const vibeos_file_t *f);
uint32_t nt_display_name(const nt_name_t *n);
long nt_display_open(const nt_name_t *name, uint32_t at, uint32_t access, uint32_t attributes,
                     uint32_t disposition, uint64_t out, uint64_t iosb_u);
uint32_t nt_display_send(vibeos_file_t *f, uint64_t in, uint32_t in_len, uint32_t *moved);
uint32_t nt_display_ask(vibeos_file_t *f, uint64_t in, uint32_t in_len, uint64_t out, uint32_t out_len, uint32_t *moved);
uint32_t nt_display_hear(vibeos_file_t *f, uint64_t out, uint32_t out_len, uint32_t *moved);
/* The file a section of memory alone lives in, to hand to somebody else: the
 * caller's reference (section.c). */
uint32_t nt_section_memory(uint64_t h, vibeos_file_t **out);
/* The root a program's paths are walked from (file.c). */
void nt_root(char *out, uint32_t cap);
/* The APC of a call on `f` over when it returns with `st`, for its thread, or
 * its completion for the port `f` is joined to (file.c). */
void nt_io_told(const vibeos_file_t *f, uint32_t st, uint64_t info, uint64_t apc, uint64_t ctx, uint64_t iosb);
/* A file's port (iocp.c): joined to it for good, with the last reference to the
 * file given back; and a completion for it, of a call that gave a context. */
uint32_t nt_port_join(vibeos_file_t *f, uint64_t port, uint64_t key);
void nt_port_leave(vibeos_file_t *f);
vibeos_file_t *nt_port_of(const vibeos_file_t *f, uint64_t *key);
void nt_port_post(vibeos_file_t *port, uint64_t key, uint64_t ctx, uint32_t status, uint64_t info);
void nt_port_put(vibeos_file_t *port, uint64_t key, uint64_t ctx, uint32_t status, uint64_t info);   /* the object lock held */
extern const vibeos_file_ops_t g_nt_iocp_ops;
/* Jobs (job.c): who has ended, told; a process ended by a service; and a child
 * about to be made, and made (`slot` negative: not), in its creator's job. */
void nt_job_reset(void);
void nt_job_look(void);
void nt_job_ended(int slot, uint32_t seq, uint32_t code);
uint32_t nt_job_child_admit(int leave, int *job);
void nt_job_child_join(int job, int slot, uint32_t seq);
/* The process whose first thread had `slot` at tenancy `seq` (process.c): is it
 * over, and the code it left; which it is, for a handle granted `need`, over or
 * not; and ended, with its handles and its jobs saying so. */
int nt_process_gone(int slot, uint32_t seq, uint32_t *code);
uint32_t nt_process_where(uint64_t h, uint32_t need, int *slot, uint32_t *seq, uint32_t *ended);
void nt_process_end(int slot, uint32_t seq, uint32_t status);
/* May the caller have a handle into the process `slot` is a task of (H-040)?
 * Held under the scheduler's lock, judged and let go outside it. */
vibeos_procstate_t *nt_process_hold(int slot);
uint32_t nt_process_judged(vibeos_procstate_t *ps);
/* The process id of a task's parent, as Windows has it: whose it was made by. */
static inline uint32_t nt_maker_of(int slot) {
    return ks_id(slot)->nt_creator ? ks_id(slot)->nt_creator : ks_id(slot)->ppid;
}
/* A thread made suspended, let go as NtResumeThread lets it (thread.c). */
void nt_thread_let_go(int slot, uint32_t seq);
long nt_apc_after(ks_regs_t *frame, long result);
/* The thread a handle names, granted `need`: its slot and tenancy (thread.c). */
uint32_t nt_thread_target(uint64_t h, uint32_t need, int *slot, uint32_t *seq);
extern const vibeos_file_ops_t g_nt_event_ops;
extern const vibeos_file_ops_t g_nt_directory_ops, g_nt_symlink_ops;   /* directory.c */
/* An event set by the kernel, by a reference held since its handle was judged. */
void nt_event_set(vibeos_file_t *f);

#endif
