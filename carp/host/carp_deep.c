// carp_deep_call and carp_yield for stages run on the host (carp_run_host;
// milestone5.md 4.2). The tiles' version is carp/device/carp_main.c.
//
// Each device stack (a carp_dptr) gets a host stack and a saved context the
// first time it is used. fn runs on the host stack; carp_yield switches back
// to carp_deep_call's caller, and the next carp_deep_call on the same device
// stack switches back into fn. x86 uses ucontext; BlackParrot (RV64, lp64d)
// saves the callee-saved registers itself, as the tiles do.
#include <stdlib.h>
#include <string.h>
#include "carp_host_internal.h"

#if defined(__x86_64__)
#define HOST_STACK (1u << 20)
#else
#define HOST_STACK (32u << 10)      // BlackParrot: from a static pool (its malloc heap is small)
#define POOL_STACKS 16
static char pool[POOL_STACKS][HOST_STACK] __attribute__((aligned(16)));
#endif
#define MAX_DEEP 64

#if defined(__x86_64__)
#include <ucontext.h>
typedef struct { ucontext_t co, caller; } deep_ctx;
#elif defined(__riscv) && __riscv_xlen == 64
// ra, sp, s0-s11 (14 x 8 bytes), then fs0-fs11 (12 x 8 bytes)
typedef struct { uint64_t co[26], caller[26]; } deep_ctx;
#else
#error "carp_deep.c: no context switch for this host"
#endif

typedef struct {
    carp_dptr stack;
    void (*fn)(void *);
    void *arg;
    int suspended, finished;
    char *host_stack;
    deep_ctx ctx;
} deep;

static deep deeps[MAX_DEEP];
static int n_deeps;
#if defined(__x86_64__)
// The CPU runtime (x86/carp_cpu.c) runs stages on several threads, and a
// stage that yielded on one thread may resume on another, as on the tiles:
// the current context is per thread, and the table is locked.
#include <pthread.h>
static __thread deep *cur;
static pthread_mutex_t deeps_lock = PTHREAD_MUTEX_INITIALIZER;
// Not inlined: a context resumed on another thread must read that thread's cur.
static __attribute__((noinline)) deep *current(void) { return cur; }
#else
static deep *cur;
static deep *current(void) { return cur; }
#endif

static deep *find_locked(carp_dptr stack) {
    for (int i = 0; i < n_deeps; i++)
        if (deeps[i].stack == stack) return &deeps[i];
    if (n_deeps == MAX_DEEP) { carp__puts("carp_deep_call: too many stacks\n"); carp__abort(); }
    deep *d = &deeps[n_deeps++];
    memset(d, 0, sizeof *d);
    d->stack = stack;
#ifdef POOL_STACKS
    d->host_stack = n_deeps <= POOL_STACKS ? pool[n_deeps - 1] : NULL;
#else
    d->host_stack = malloc(HOST_STACK);
#endif
    if (!d->host_stack) { carp__puts("carp_deep_call: no memory for a stack\n"); carp__abort(); }
    return d;
}

static deep *find(carp_dptr stack) {
#if defined(__x86_64__)
    pthread_mutex_lock(&deeps_lock);
    deep *d = find_locked(stack);
    pthread_mutex_unlock(&deeps_lock);
    return d;
#else
    return find_locked(stack);
#endif
}

#if defined(__x86_64__)

static void trampoline(void) {
    deep *d = current();
    d->fn(d->arg);
    d = current();              // fn may have yielded and resumed on another thread
    d->finished = 1;
    swapcontext(&d->ctx.co, &d->ctx.caller);
}

int carp_deep_call(void (*fn)(void *), void *arg, carp_dptr stack, uint32_t bytes) {
    (void)bytes;
    deep *d = find(stack);
    if (!d->suspended) {
        d->fn = fn;
        d->arg = arg;
        d->finished = 0;
        getcontext(&d->ctx.co);
        d->ctx.co.uc_stack.ss_sp = d->host_stack;
        d->ctx.co.uc_stack.ss_size = HOST_STACK;
        d->ctx.co.uc_link = NULL;
        makecontext(&d->ctx.co, trampoline, 0);
    }
    d->suspended = 0;
    cur = d;
    swapcontext(&d->ctx.caller, &d->ctx.co);
    cur = NULL;
    return d->finished ? 0 : 1;
}

void carp_yield(void) {
    deep *d = current();
    if (!d) { carp__puts("carp_yield: not inside carp_deep_call\n"); carp__abort(); }
    d->suspended = 1;
    swapcontext(&d->ctx.co, &d->ctx.caller);
}

#else  // RV64

// carp__swap(save, load): saves the callee-saved state into save, loads it
// from load, and returns into load's ra (with a0 = the a1 it was given there
// is not needed: both sides return through their own calls).
void carp__swap(uint64_t *save, const uint64_t *load);
__asm__(".text\n.globl carp__swap\n.type carp__swap, @function\ncarp__swap:\n"
        "    sd ra, 0(a0)\n    sd sp, 8(a0)\n"
        "    sd s0, 16(a0)\n  sd s1, 24(a0)\n  sd s2, 32(a0)\n  sd s3, 40(a0)\n"
        "    sd s4, 48(a0)\n  sd s5, 56(a0)\n  sd s6, 64(a0)\n  sd s7, 72(a0)\n"
        "    sd s8, 80(a0)\n  sd s9, 88(a0)\n  sd s10, 96(a0)\n sd s11, 104(a0)\n"
        "    fsd fs0, 112(a0)\n fsd fs1, 120(a0)\n fsd fs2, 128(a0)\n fsd fs3, 136(a0)\n"
        "    fsd fs4, 144(a0)\n fsd fs5, 152(a0)\n fsd fs6, 160(a0)\n fsd fs7, 168(a0)\n"
        "    fsd fs8, 176(a0)\n fsd fs9, 184(a0)\n fsd fs10, 192(a0)\n fsd fs11, 200(a0)\n"
        "    ld ra, 0(a1)\n    ld sp, 8(a1)\n"
        "    ld s0, 16(a1)\n  ld s1, 24(a1)\n  ld s2, 32(a1)\n  ld s3, 40(a1)\n"
        "    ld s4, 48(a1)\n  ld s5, 56(a1)\n  ld s6, 64(a1)\n  ld s7, 72(a1)\n"
        "    ld s8, 80(a1)\n  ld s9, 88(a1)\n  ld s10, 96(a1)\n ld s11, 104(a1)\n"
        "    fld fs0, 112(a1)\n fld fs1, 120(a1)\n fld fs2, 128(a1)\n fld fs3, 136(a1)\n"
        "    fld fs4, 144(a1)\n fld fs5, 152(a1)\n fld fs6, 160(a1)\n fld fs7, 168(a1)\n"
        "    fld fs8, 176(a1)\n fld fs9, 184(a1)\n fld fs10, 192(a1)\n fld fs11, 200(a1)\n"
        "    ret\n.size carp__swap, .-carp__swap\n");

static void trampoline(void) {
    cur->fn(cur->arg);
    cur->finished = 1;
    carp__swap(cur->ctx.co, cur->ctx.caller);
}

int carp_deep_call(void (*fn)(void *), void *arg, carp_dptr stack, uint32_t bytes) {
    (void)bytes;
    deep *d = find(stack);
    if (!d->suspended) {
        d->fn = fn;
        d->arg = arg;
        d->finished = 0;
        memset(d->ctx.co, 0, sizeof d->ctx.co);
        d->ctx.co[0] = (uint64_t)(uintptr_t)trampoline;                          // ra
        d->ctx.co[1] = ((uint64_t)(uintptr_t)(d->host_stack + HOST_STACK)) & ~15ull;   // sp
    }
    d->suspended = 0;
    cur = d;
    carp__swap(d->ctx.caller, d->ctx.co);
    cur = NULL;
    return d->finished ? 0 : 1;
}

void carp_yield(void) {
    deep *d = cur;
    if (!d) { carp__puts("carp_yield: not inside carp_deep_call\n"); carp__abort(); }
    d->suspended = 1;
    carp__swap(d->ctx.co, d->ctx.caller);
}
#endif
