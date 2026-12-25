/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Fibers and their storage (docs/abi/windows.md W5; WO-058): stacks a thread
 * moves between by itself. The kernel knows nothing of them: a switch saves what
 * a call must keep, exchanges the stack and with it what the TEB says of the
 * stack, and returns on the other side. The storage is ntdll's (rtl/fls.c). */

#pragma GCC optimize("no-tree-loop-distribute-patterns")

#include "vibeos_ntdll.h"

typedef int32_t BOOL32;

void SetLastError(uint32_t e);
__attribute__((noreturn)) void ExitThread(uint32_t code);
void vibeos_k32_contexts_drop(void **top);   /* actctx.c */

#define ERROR_ALREADY_FIBER  1280u
#define ERROR_ALREADY_THREAD 1281u
#define TEB_FIBER_DATA 0x20u
#define TEB_SAME_FLAGS 0x17EEu   /* SameTebFlags: bit 2 is HasFiberData */

/* GetFiberData, inline in every program, reads the first field. The switch
 * below knows the offsets of the five after it. */
typedef struct {
    void *param;
    uint64_t sp;           /* 8: where the switch left its registers */
    uint64_t base, limit;  /* 16, 24 */
    uint64_t allocation;   /* 32 */
    void *fls;             /* 40 */
    void (*start)(void *);
    uint32_t made;         /* by CreateFiber: the stack is the fiber's to free */
    void *contexts;        /* 64: its active activation contexts */
} fiber_t;

_Static_assert(__builtin_offsetof(fiber_t, fls) == 40u && __builtin_offsetof(fiber_t, contexts) == 64u, "the switch's offsets");
_Static_assert(VIBEOS_TEB_DEALLOCATION_STACK == 0x1478u && VIBEOS_TEB_FLS_SLOTS == 0x17C8u, "the switch's offsets");

/* Eight registers, ten vector registers and the two control words; then the
 * stack, and the same back. A new fiber's stack looks like one that was left
 * here (CreateFiberEx), its return address fiber_first. */
void SwitchToFiber(void *fiber);
__asm__(
    ".text\n\t"
    ".globl SwitchToFiber\n\t"
    ".p2align 4\n"
    "SwitchToFiber:\n\t"
    "pushq %rbp\n\t" "pushq %rbx\n\t" "pushq %rsi\n\t" "pushq %rdi\n\t"
    "pushq %r12\n\t" "pushq %r13\n\t" "pushq %r14\n\t" "pushq %r15\n\t"
    "subq $0xa8,%rsp\n\t"
    "movaps %xmm6,(%rsp)\n\t" "movaps %xmm7,0x10(%rsp)\n\t"
    "movaps %xmm8,0x20(%rsp)\n\t" "movaps %xmm9,0x30(%rsp)\n\t"
    "movaps %xmm10,0x40(%rsp)\n\t" "movaps %xmm11,0x50(%rsp)\n\t"
    "movaps %xmm12,0x60(%rsp)\n\t" "movaps %xmm13,0x70(%rsp)\n\t"
    "movaps %xmm14,0x80(%rsp)\n\t" "movaps %xmm15,0x90(%rsp)\n\t"
    "stmxcsr 0xa0(%rsp)\n\t" "fnstcw 0xa4(%rsp)\n\t"
    "movq %gs:0x20,%rax\n\t"
    "movq %rsp,8(%rax)\n\t"
    "movq %gs:0x10,%rdx\n\t" "movq %rdx,24(%rax)\n\t"
    "movq %gs:0x17c8,%rdx\n\t" "movq %rdx,40(%rax)\n\t"
    "movq %gs:0x2c8,%rdx\n\t" "movq %rdx,64(%rax)\n\t"
    "movq %rcx,%gs:0x20\n\t"
    "movq 16(%rcx),%rdx\n\t" "movq %rdx,%gs:0x8\n\t"
    "movq 24(%rcx),%rdx\n\t" "movq %rdx,%gs:0x10\n\t"
    "movq 32(%rcx),%rdx\n\t" "movq %rdx,%gs:0x1478\n\t"
    "movq 40(%rcx),%rdx\n\t" "movq %rdx,%gs:0x17c8\n\t"
    "movq 64(%rcx),%rdx\n\t" "movq %rdx,%gs:0x2c8\n\t"
    "movq 8(%rcx),%rsp\n\t"
    "movaps (%rsp),%xmm6\n\t" "movaps 0x10(%rsp),%xmm7\n\t"
    "movaps 0x20(%rsp),%xmm8\n\t" "movaps 0x30(%rsp),%xmm9\n\t"
    "movaps 0x40(%rsp),%xmm10\n\t" "movaps 0x50(%rsp),%xmm11\n\t"
    "movaps 0x60(%rsp),%xmm12\n\t" "movaps 0x70(%rsp),%xmm13\n\t"
    "movaps 0x80(%rsp),%xmm14\n\t" "movaps 0x90(%rsp),%xmm15\n\t"
    "ldmxcsr 0xa0(%rsp)\n\t" "fldcw 0xa4(%rsp)\n\t"
    "addq $0xa8,%rsp\n\t"
    "popq %r15\n\t" "popq %r14\n\t" "popq %r13\n\t" "popq %r12\n\t"
    "popq %rdi\n\t" "popq %rsi\n\t" "popq %rbx\n\t" "popq %rbp\n\t"
    "ret\n"
    "fiber_first:\n\t"
    "subq $32,%rsp\n\t"
    "call fiber_main\n\t"
    "int3\n");
void fiber_first(void);

static volatile uint64_t *teb64(uint32_t at) {
    return (volatile uint64_t *)(uintptr_t)(vibeos_nt_teb() + at);
}

static volatile uint16_t *teb_flags(void) {
    return (volatile uint16_t *)(uintptr_t)(vibeos_nt_teb() + TEB_SAME_FLAGS);
}

BOOL32 IsThreadAFiber(void) {
    return (*teb_flags() & 4u) != 0u;
}

static fiber_t *current(void) {
    return IsThreadAFiber() ? (fiber_t *)(uintptr_t)*teb64(TEB_FIBER_DATA) : 0;
}

/* A fiber's routine that returns ends its thread, with 1 as on Windows. */
__attribute__((noreturn, used)) void fiber_main(void) {
    fiber_t *f = current();

    f->start(f->param);
    ExitThread(1);
}

static fiber_t *fiber_new(void *param) {
    fiber_t *f = (fiber_t *)RtlAllocateHeap((void *)(uintptr_t)vibeos_nt_rd64(vibeos_nt_rd64(vibeos_nt_teb() + VIBEOS_TEB_PEB) +
                                                                          VIBEOS_PEB_PROCESS_HEAP), 8u, sizeof(*f));

    if (f) {
        f->param = param;
    } else {
        SetLastError(8u /* ERROR_NOT_ENOUGH_MEMORY */);
    }
    return f;
}

static void fiber_free(fiber_t *f) {
    (void)RtlFreeHeap((void *)(uintptr_t)vibeos_nt_rd64(vibeos_nt_rd64(vibeos_nt_teb() + VIBEOS_TEB_PEB) +
                                                        VIBEOS_PEB_PROCESS_HEAP), 0, f);
}

void *CreateFiberEx(size_t commit, size_t reserve, uint32_t flags, void (*start)(void *), void *param) {
    fiber_t *f = fiber_new(param);
    void *stack[5];
    vibeos_ntstatus_t st;
    uint64_t *top;

    (void)flags;   /* FIBER_FLAG_FLOAT_SWITCH: always */
    if (!f) {
        return 0;
    }
    st = RtlCreateUserStack(commit, reserve, 0, 1, 1, stack);
    if (st != 0) {
        fiber_free(f);
        SetLastError(RtlNtStatusToDosError(st));
        return 0;
    }
    f->base = (uint64_t)(uintptr_t)stack[2];
    f->allocation = (uint64_t)(uintptr_t)stack[4];
    f->limit = f->allocation + 0x1000u;   /* past the page that is no memory */
    f->start = start;
    f->made = 1;
    /* The return address where a call would have it, and below it what the
     * switch takes back: zeroes but for the control words a thread starts with. */
    top = (uint64_t *)(uintptr_t)(f->base - 0x18u);
    *top = (uint64_t)(uintptr_t)fiber_first;
    f->sp = (uint64_t)(uintptr_t)top - 64u - 0xA8u;
    *(uint32_t *)(uintptr_t)(f->sp + 0xA0u) = 0x1F80u;
    *(uint16_t *)(uintptr_t)(f->sp + 0xA4u) = 0x27Fu;
    return f;
}

void *CreateFiber(size_t stack, void (*start)(void *), void *param) {
    return CreateFiberEx(stack, 0, 0, start, param);
}

void *ConvertThreadToFiberEx(void *param, uint32_t flags) {
    fiber_t *f;

    (void)flags;
    if (IsThreadAFiber()) {
        SetLastError(ERROR_ALREADY_FIBER);
        return 0;
    }
    f = fiber_new(param);
    if (f) {
        f->base = *teb64(VIBEOS_TEB_STACK_BASE);
        f->limit = *teb64(VIBEOS_TEB_STACK_LIMIT);
        f->allocation = *teb64(VIBEOS_TEB_DEALLOCATION_STACK);
        *teb64(TEB_FIBER_DATA) = (uint64_t)(uintptr_t)f;
        *teb_flags() |= 4u;
    }
    return f;
}

void *ConvertThreadToFiber(void *param) {
    return ConvertThreadToFiberEx(param, 0);
}

BOOL32 ConvertFiberToThread(void) {
    fiber_t *f = current();

    if (!f) {
        SetLastError(ERROR_ALREADY_THREAD);
        return 0;
    }
    *teb_flags() &= (uint16_t)~4u;
    *teb64(TEB_FIBER_DATA) = 0;
    if (!f->made) {
        fiber_free(f);   /* a made one's stack is what this runs on */
    }
    return 1;
}

/* The running one ends its thread, as on Windows. */
void DeleteFiber(void *fiber) {
    fiber_t *f = (fiber_t *)fiber;

    if (!f) {
        return;
    }
    if (f == current()) {
        ExitThread(1);
    }
    RtlProcessFlsData(f->fls, 3u);
    vibeos_k32_contexts_drop(&f->contexts);
    if (f->made) {
        RtlFreeUserStack((void *)(uintptr_t)f->allocation);
    }
    fiber_free(f);
}

/* ---- their storage ------------------------------------------------------------------ */

static BOOL32 fls_answer(vibeos_ntstatus_t st) {
    if (st != 0) {
        SetLastError(RtlNtStatusToDosError(st));
        return 0;
    }
    return 1;
}

uint32_t FlsAlloc(void *callback) {
    uint32_t i = 0xFFFFFFFFu;   /* FLS_OUT_OF_INDEXES */

    (void)fls_answer(RtlFlsAlloc(callback, &i));
    return i;
}

BOOL32 FlsFree(uint32_t i) {
    return fls_answer(RtlFlsFree(i));
}

/* Success clears the last error, as TlsGetValue does. A fiber that has set
 * nothing has no values, which is an error and not a null (kernel32:fiber). */
void *FlsGetValue(uint32_t i) {
    void *v = 0;

    if (RtlFlsGetValue(i, &v) != 0) {
        SetLastError(87u /* ERROR_INVALID_PARAMETER */);
        return 0;
    }
    SetLastError(0);
    return v;
}

BOOL32 FlsSetValue(uint32_t i, void *v) {
    return fls_answer(RtlFlsSetValue(i, v));
}
