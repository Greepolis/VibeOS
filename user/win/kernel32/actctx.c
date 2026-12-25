/* SPDX-License-Identifier: GPL-3.0-or-later */
/* kernel32's activation contexts, as far as a program carries them about.
 *
 * On Windows a context is a manifest read, and decides which version of a side
 * by side assembly a name means while it is active. There are no such
 * assemblies here - C:\Windows\WinSxS does not exist, and a DLL is found by
 * its path alone - so the manifest has to be there and is not read. What is
 * kept is what a program sees of it: the count of references, the stack of
 * active ones a thread has, and that a thread begins in its maker's. */

#pragma GCC optimize("no-tree-loop-distribute-patterns")

#include "vibeos_ntdll.h"

typedef int32_t BOOL32;

#define INVALID_H ((uint64_t)-1)
#define CONTEXT_MAGIC 0x78746341u   /* "Actx" */
#define TEB_CONTEXTS  0x2C8u        /* ActivationContextStackPointer */
#define FROM_RESOURCE 0x08u         /* ACTCTX_FLAG_RESOURCE_NAME_VALID */
#define FROM_MODULE   0x80u         /* ACTCTX_FLAG_HMODULE_VALID */
#define RT_MANIFEST   24u
#define FORCE_EARLY   1u            /* DEACTIVATE_ACTCTX_FLAG_FORCE_EARLY_DEACTIVATION */

void SetLastError(uint32_t e);
uint32_t GetFileAttributesW(const uint16_t *name);
uint32_t GetFileAttributesA(const char *name);
const void *FindResourceW(uint64_t module, const uint16_t *name, const uint16_t *type);
const void *FindResourceA(uint64_t module, const char *name, const char *type);
void vibeos_k32_contexts_gone(void);
void vibeos_k32_contexts_drop(void **at);

typedef struct {
    uint32_t magic;
    volatile uint32_t refs;
} context_t;

/* One activation; the newest is what the TEB points at. */
typedef struct frame {
    struct frame *under;
    context_t *ctx;   /* a reference, or 0: none is active above this */
    uint64_t cookie;
} frame_t;

typedef struct {
    uint32_t (*start)(void *);
    void *param;
    context_t *ctx;   /* a reference */
} begin_t;

static volatile uint64_t g_cookie = 0x10000000u;

static BOOL32 refuse(uint32_t e) {
    SetLastError(e);
    return 0;
}

static void *heap(void) {
    return (void *)(uintptr_t)vibeos_nt_rd64(vibeos_nt_rd64(vibeos_nt_teb() + VIBEOS_TEB_PEB) + VIBEOS_PEB_PROCESS_HEAP);
}

static frame_t **top(void) {
    return (frame_t **)(uintptr_t)(vibeos_nt_teb() + TEB_CONTEXTS);
}

static context_t *context_of(uint64_t h) {
    context_t *c = (context_t *)(uintptr_t)h;

    return h != 0u && h != INVALID_H && (h & 7u) == 0u && c->magic == CONTEXT_MAGIC ? c : 0;
}

void AddRefActCtx(uint64_t h) {
    context_t *c = context_of(h);

    if (c) {
        (void)__sync_add_and_fetch(&c->refs, 1u);
    }
}

void ReleaseActCtx(uint64_t h) {
    context_t *c = context_of(h);

    if (c && __sync_sub_and_fetch(&c->refs, 1u) == 0u) {
        c->magic = 0;
        (void)RtlFreeHeap(heap(), 0, c);
    }
}

static uint64_t create(uint32_t attributes) {
    context_t *c;

    if (attributes == 0xFFFFFFFFu) {
        return INVALID_H;   /* the error is the lookup's */
    }
    c = (context_t *)RtlAllocateHeap(heap(), 0, sizeof(*c));
    if (!c) {
        SetLastError(8u);   /* ERROR_NOT_ENOUGH_MEMORY */
        return INVALID_H;
    }
    c->magic = CONTEXT_MAGIC;
    c->refs = 1;
    return (uint64_t)(uintptr_t)c;
}

/* ACTCTX: its size, flags, the manifest's path at 8; or, for one that is a
 * resource, its name at 32 and its module at 48. Flags past the eight there
 * are, and neither, are refused. */
static uint64_t made_of(const void *ctx, int is_wide) {
    const uint32_t *w = (const uint32_t *)ctx;
    const uint64_t *q = (const uint64_t *)ctx;

    if (w && w[0] >= 32u && (w[1] & ~0xFFu) == 0u) {
        if ((w[1] & (FROM_RESOURCE | FROM_MODULE)) == (FROM_RESOURCE | FROM_MODULE) && w[0] >= 56u) {
            const void *name = (const void *)(uintptr_t)q[4];
            const void *type = (const void *)(uintptr_t)RT_MANIFEST;

            return create((is_wide ? FindResourceW(q[6], (const uint16_t *)name, (const uint16_t *)type)
                                   : FindResourceA(q[6], (const char *)name, (const char *)type)) ? 0u : 0xFFFFFFFFu);
        }
        if (q[1] != 0u) {
            return create(is_wide ? GetFileAttributesW((const uint16_t *)(uintptr_t)q[1])
                                  : GetFileAttributesA((const char *)(uintptr_t)q[1]));
        }
    }
    SetLastError(87u);   /* ERROR_INVALID_PARAMETER */
    return INVALID_H;
}

uint64_t CreateActCtxW(const void *ctx) {
    return made_of(ctx, 1);
}

uint64_t CreateActCtxA(const void *ctx) {
    return made_of(ctx, 0);
}

static frame_t *push(context_t *c) {
    frame_t *f = (frame_t *)RtlAllocateHeap(heap(), 0, sizeof(*f));

    if (f) {
        f->under = *top();
        f->ctx = c;
        f->cookie = __sync_add_and_fetch(&g_cookie, 1u);
        *top() = f;
    }
    return f;
}

static void pop(frame_t **at) {
    frame_t *f = *at;

    *at = f->under;
    ReleaseActCtx((uint64_t)(uintptr_t)f->ctx);
    (void)RtlFreeHeap(heap(), 0, f);
}

/* ActivateActCtx(0): no context, whatever was active. */
BOOL32 ActivateActCtx(uint64_t h, uint64_t *cookie) {
    context_t *c = context_of(h);
    frame_t *f;

    if ((h != 0u && !c) || !cookie) {
        return refuse(h != 0u && !c ? 6u /* ERROR_INVALID_HANDLE */ : 87u);
    }
    AddRefActCtx(h);
    f = push(c);
    if (!f) {
        ReleaseActCtx(h);
        return refuse(8u);
    }
    *cookie = f->cookie;
    return 1;
}

/* Windows raises an exception for a cookie that is not on the stack, or not on
 * its top; it is refused here, which a program that checks sees and one that
 * does not is none the worse for. */
BOOL32 DeactivateActCtx(uint32_t flags, uint64_t cookie) {
    const frame_t *f = *top();

    while (f && f->cookie != cookie) {
        f = f->under;
    }
    if (!f || (f != *top() && !(flags & FORCE_EARLY))) {
        return refuse(87u);
    }
    while (*top() != f) {
        pop(top());
    }
    pop(top());
    return 1;
}

BOOL32 GetCurrentActCtx(uint64_t *h) {
    const frame_t *f = *top();

    if (!h) {
        return refuse(87u);
    }
    *h = f ? (uint64_t)(uintptr_t)f->ctx : 0u;
    AddRefActCtx(*h);   /* the caller's to release */
    return 1;
}

/* The calling thread ends, with whatever it left active. */
void vibeos_k32_contexts_gone(void) {
    vibeos_k32_contexts_drop((void **)top());
}

/* A fiber's, which is not running. */
void vibeos_k32_contexts_drop(void **at) {
    while (*at) {
        pop((frame_t **)at);
    }
}

static uint32_t begin(void *p) {
    begin_t b = *(begin_t *)p;

    (void)RtlFreeHeap(heap(), 0, p);
    if (!push(b.ctx)) {
        ReleaseActCtx((uint64_t)(uintptr_t)b.ctx);
    }
    {
        const uint32_t code = b.start(b.param);

        vibeos_k32_contexts_gone();
        return code;
    }
}

/* What a new thread is started at instead, and with, when its maker has a
 * context active: `start` itself when it has none. */
void *vibeos_k32_context_start(void *start, void **param) {
    const frame_t *f = *top();
    begin_t *b;

    if (!f || !f->ctx || (b = (begin_t *)RtlAllocateHeap(heap(), 0, sizeof(*b))) == 0) {
        return start;
    }
    b->start = (uint32_t (*)(void *))(uintptr_t)start;
    b->param = *param;
    b->ctx = f->ctx;
    AddRefActCtx((uint64_t)(uintptr_t)b->ctx);
    *param = b;
    return (void *)(uintptr_t)begin;
}

void vibeos_k32_context_unstart(void *param) {
    ReleaseActCtx((uint64_t)(uintptr_t)((begin_t *)param)->ctx);
    (void)RtlFreeHeap(heap(), 0, param);
}
