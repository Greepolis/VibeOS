/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Hooks: a program's own procedure asked before a message, a window or a focus goes on
 * (docs/abi/windows.md W9 step 5). MFC makes every window through one.
 *
 * They are this process's: a hook for all threads is for all of its own, since there is no way
 * yet to run its procedure in another program. The kinds that see other programs' input are
 * refused and not accepted in silence, for who asked would wait for what never comes. */
#include "vibeos_window.h"

#define ERROR_INVALID_HOOK_HANDLE 1404u
#define ERROR_INVALID_HOOK_FILTER 1426u
#define ERROR_INVALID_FILTER_PROC 1427u

typedef struct hook {
    struct hook *next;               /* the one put on before it */
    uint64_t self;
    uint32_t tid;                    /* 0: every thread's */
    int32_t kind;
    hookproc_t proc;
    uint32_t refs;                   /* calls it is in the middle of */
    uint8_t gone;
} hook_t;

typedef struct call {                /* somebody being called */
    struct call *up;
    uint32_t tid;
    hook_t *at;
} call_t;

static hook_t *g_hooks;
static call_t *g_calls;
static uint32_t g_kinds;             /* a bit for each there is one of: who sends a message asks each time */
static uint64_t g_last = 0x20000u;

static uint32_t bit_of(int32_t kind) { return 1u << (uint32_t)(kind + 1); }

static hook_t *next_for(hook_t *h, int32_t kind, uint32_t tid) {
    while (h && (h->gone || h->kind != kind || (h->tid && h->tid != tid))) {
        h = h->next;
    }
    return h;
}

/* Those that were taken off and that nobody is in any more. Under the lock. */
static void sweep(void) {
    uint32_t kinds = 0;
    hook_t *h;

    for (hook_t **at = &g_hooks; (h = *at) != NULL;) {
        if (h->gone && !h->refs) {
            *at = h->next;
            uh_free(h);
            continue;
        }
        kinds |= h->gone ? 0u : bit_of(h->kind);
        at = &h->next;
    }
    __atomic_store_n(&g_kinds, kinds, __ATOMIC_RELEASE);
}

/* Called with the lock held, and left without it. */
static int64_t run(hook_t *h, int32_t code, uint64_t wp, int64_t lp) {
    call_t *const c = uh_alloc(sizeof(*c));
    int64_t r;

    if (!c) {                        /* as if it were not there */
        uh_unlock();
        return 0;
    }
    *c = (call_t){g_calls, uh_tid(), h};

    h->refs++;
    g_calls = c;
    uh_unlock();
    r = h->proc(code, wp, lp);
    uh_lock();
    for (call_t **at = &g_calls; *at; at = &(*at)->up) {   /* another thread's may have come on top */
        if (*at == c) {
            *at = c->up;
            uh_free(c);
            break;
        }
    }
    h->refs--;
    if (h->gone) {
        sweep();
    }
    uh_unlock();
    return r;
}

int64_t uh_hook(int32_t kind, int32_t code, uint64_t wp, int64_t lp) {
    hook_t *h;

    if (!(__atomic_load_n(&g_kinds, __ATOMIC_ACQUIRE) & bit_of(kind))) {
        return 0;
    }
    uh_lock();
    h = next_for(g_hooks, kind, uh_tid());
    if (!h) {
        uh_unlock();
        return 0;
    }
    return run(h, code, wp, lp);
}

/* The handle is not asked, as in Windows: which one is being called is known here. */
int64_t CallNextHookEx(uint64_t hook, int32_t code, uint64_t wp, int64_t lp) {
    const uint32_t tid = uh_tid();
    const call_t *c;
    hook_t *h;

    (void)hook;
    uh_lock();
    for (c = g_calls; c && c->tid != tid; c = c->up) {
    }
    h = c ? next_for(c->at->next, c->at->kind, tid) : NULL;
    if (!h) {
        uh_unlock();
        return 0;
    }
    return run(h, code, wp, lp);
}

static uint64_t put_on(int32_t kind, hookproc_t proc, uint32_t tid) {
    const int known = kind == WH_MSGFILTER || (kind >= WH_KEYBOARD && kind <= WH_MOUSE) || kind == WH_CALLWNDPROCRET;
    uint64_t self;
    hook_t *h;

    if (!proc || !known) {
        uh_error(!proc ? ERROR_INVALID_FILTER_PROC : ERROR_INVALID_HOOK_FILTER);
        return 0;
    }
    h = uh_alloc(sizeof(*h));
    if (!h) {
        uh_error(UERR_NOT_ENOUGH_MEMORY);
        return 0;
    }
    h->kind = kind;
    h->proc = proc;
    h->tid = tid;
    uh_lock();
    self = h->self = ++g_last;
    h->next = g_hooks;
    g_hooks = h;
    sweep();
    uh_unlock();
    return self;
}

uint64_t SetWindowsHookExA(int32_t kind, hookproc_t proc, uint64_t module, uint32_t tid) { (void)module; return put_on(kind, proc, tid); }
uint64_t SetWindowsHookExW(int32_t kind, hookproc_t proc, uint64_t module, uint32_t tid) { (void)module; return put_on(kind, proc, tid); }
uint64_t SetWindowsHookA(int32_t kind, hookproc_t proc) { return put_on(kind, proc, uh_tid()); }
uint64_t SetWindowsHookW(int32_t kind, hookproc_t proc) { return put_on(kind, proc, uh_tid()); }

static ubool_t take_off(uint64_t self, int32_t kind, hookproc_t proc) {
    hook_t *h;

    uh_lock();
    for (h = g_hooks; h && (h->gone || (self ? h->self != self : h->kind != kind || h->proc != proc)); h = h->next) {
    }
    if (h) {
        h->gone = 1;
        sweep();
    }
    uh_unlock();
    if (!h) {
        uh_error(ERROR_INVALID_HOOK_HANDLE);
    }
    return h != NULL;
}

ubool_t UnhookWindowsHookEx(uint64_t hook) { return take_off(hook ? hook : ~0ull, 0, NULL); }
ubool_t UnhookWindowsHook(int32_t kind, hookproc_t proc) { return take_off(0, kind, proc); }

/* A dialog's loop and a menu's ask this before each message, and so may a program's. */
ubool_t CallMsgFilterW(umsg_t *m, int32_t code) {
    return uh_hook(WH_SYSMSGFILTER, code, 0, (int64_t)(intptr_t)m) || uh_hook(WH_MSGFILTER, code, 0, (int64_t)(intptr_t)m);
}
ubool_t CallMsgFilterA(umsg_t *m, int32_t code) { return CallMsgFilterW(m, code); }

/* The thread ends, maybe in the middle of one. With the lock held. */
void uh_hooks_gone(uint32_t tid) {
    for (call_t **at = &g_calls; *at;) {
        call_t *const c = *at;

        if (c->tid == tid) {
            c->at->refs--;
            *at = c->up;
            uh_free(c);
        } else {
            at = &(*at)->up;
        }
    }
    for (hook_t *h = g_hooks; h; h = h->next) {
        h->gone |= h->tid == tid;
    }
    sweep();
}
