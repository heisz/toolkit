/**
 * Multi-thread/fiber scheduler, modelled after the Go G-M-P scheduler design.
 *
 * Copyright (C) 2024-2026 J.M. Heisz.  All Rights Reserved.
 * See the LICENSE file accompanying the distribution your rights to use
 * this software.
 */
#include "stdconfig.h"
#include <stdint.h>
#include <stddef.h>
#include <sys/mman.h>
#include <sys/epoll.h>
#include <sys/resource.h>
#include <time.h>
#include <errno.h>
#include "scheduler.h"
#include "schedulerint.h"
#include "channel.h"
#include "mem.h"
#ifdef HAVE_VALGRIND_VALGRIND_H
#include <valgrind/valgrind.h>
#endif

/* Only turn this on if you really mean it... */
// #define SCHEDULER_DEBUG 1

/**
 * Design/Documentation Note: unfortunately, there isn't a clean linguistic
 * path to the naming used here.  While a significant portion of this code is
 * based on the G-M-P scheduler used in Go, this isn't Go by any stretch of
 * the imagination.  The M:N threading model is closer (in generic terminology)
 * to fibers and that's the naming convention used herein.  But if it makes you
 * feel better, call it a goroutine (even if it isn't written in go).  At the
 * same time, it just seemed clearer to call a thread running on the machine a
 * thread...
 *
 * Also note that the WXEvent system uses or simulates epoll() with level
 * triggering.  For efficiency and C10K, this directly uses native epoll()
 * with edge-triggering for fiber yield/restart.  Fiber methods need to
 * ensure all data from the edge trigger is consumed.
 */

/*
 * OS thread-local storage element for associated scheduler thread instance.
 * Note that the init-exec tls model is required to pin lookup to %fs-relative
 * and prevent corruption across fiber migrations.
 */
__thread GMPS_Thread *_tlsThread
                     __attribute__((tls_model("initial-exec"))) = NULL;

/*
 * Lightweight context switching implementation, similar to ucontext but
 * without the unneeded overhead of signal mask retention (needs a syscall).
 * Of course, different signal masking inside this library is not supported.
 * Unlike the Go gogo/mcall functions, however, this library is for methods
 * written in C and will need to support callee-saved register conditions
 * (Go uses stack exclusively).
 */

/*
 * Switch from one context to another (defined in assembly).  Saves the
 * current state into the provided 'from' context and then restores and
 * jumps to the provided 'to' context.
 */
extern void _gmps_ctx_switch(GMPS_Ctx *from, GMPS_Ctx *to);

/*
 * Jump to a context without saving current state (defined in assembly).
 */
extern void _gmps_ctx_jump(GMPS_Ctx *ctx);

/*
 * Assembly trampoline which is set up at root of stack to 'return' to g0.
 * Just a call wrapper for the return function to deal with ABI alignment.
 */
extern void _gmps_ctx_trampoline();

/*
 * Explicitly retrieve the g0 for the current thread for the trampoline/return
 * jump to allow fibers to safely migrate between threads.  Technically is
 * never called (by design) but just in case...
 */
void _gmps_ctx_trampoline_return() {
    GMPS_Thread *thr = _tlsThread;
    _gmps_ctx_jump(&(thr->g0->ctx));
}

/*
 * Initialize a context for a new fiber.  Sets up the initial stack so that
 * when the provided start function 'returns' after launching the context it
 * transfers execution back to g0 through the assembly trampoline (which
 * calls _gmps_trampoline_return above).  Provided context must have
 * stack/size stored.
 */
static void gmps_ctx_init(GMPS_Ctx *ctx, void (*startFn)()) {
    uintptr_t top;

    /* Save stack info, calculate top as x86 and ARM both grow downwards */
    top = (uintptr_t) (ctx->stack + ctx->stackSize);

#if defined(__x86_64__) || defined(_M_X64)
    /* x86-64 ABI requires 16 byte alignment for call, add return address gap */
    top &= ~((uintptr_t) 15);
    top -= 8;

    /* Stack will 'exit' through the trampoline */
    *((uintptr_t *) top) = (uintptr_t) _gmps_ctx_trampoline;

    /* Set up the context registers to target the start function */
    ctx->rsp = top;
    ctx->rip = (uintptr_t) startFn;

#elif defined(__aarch64__) || defined(_M_ARM64)
    /* AAPCS64 requires 16 byte alignment always, return is through x30 */
    top &= ~((uintptr_t) 15);

    /* Set up the context registers to target the start function */
    ctx->sp = top;
    ctx->pc = (uintptr_t) startFn;

    /* Cannot just set x30 because ctx switch manipulates it for pc. */
    /* Simulate a function prologue with x30/x29 (lr/fp) to trampoline. */
    top -= 16;
    *((uintptr_t *) (top + 8)) = (uintptr_t) _gmps_ctx_trampoline;
    *((uintptr_t *) top) = 0;
    ctx->sp = top;
    ctx->x29 = 0;

#endif
}

/*
 * Check if a context is initialized and valid (has a stack pointer).
 */
static inline int gmps_ctx_valid(GMPS_Ctx *ctx) {
#if defined(__x86_64__) || defined(_M_X64)
    return (ctx != NULL) && (ctx->rsp != 0);
#elif defined(__aarch64__) || defined(_M_ARM64)
    return (ctx != NULL) && (ctx->sp != 0);
#endif
}

/* Reset the context without wiping stack data */
static inline void gmps_ctx_reset(GMPS_Ctx *ctx) {
    uint8_t *origStack = ctx->stack;
    size_t origSize = ctx->stackSize;
    (void) memset(ctx, 0, sizeof(GMPS_Ctx));
    ctx->stack = origStack;
    ctx->stackSize = origSize;
}

/*****************************************/

/* The Marsgalia xor-shift random number generator, separate per thread */
static __thread uint32_t rstate
                         __attribute__((tls_model("initial-exec"))) = 1;

static void fastRandInit(uint64_t seed) {
    struct timespec ts;
    (void) clock_gettime(CLOCK_MONOTONIC, &ts);
    rstate = (uint32_t) (seed ^ (ts.tv_sec * 1000000000LL + ts.tv_nsec));
}

static uint32_t fastRandN(uint32_t range) {
    uint32_t x = rstate;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    rstate = x;
    return x % range;
}

/* Note: the global queue is an FIFO queue and always accessed under lock */

typedef struct GMPS_FiberQueue {
    GMPS_Fiber *head;
    GMPS_Fiber *tail;
    uint32_t size;
} GMPS_FiberQueue;

static void fiberQueueInit(GMPS_FiberQueue *q) {
    q->head = NULL;
    q->tail = NULL;
    q->size = 0;
}

static int fiberQueueIsEmpty(GMPS_FiberQueue *q) {
    return (q->head == NULL);
}

/* Note that nextFiber is volatile and inside fiber, needs atomic access */

static void fiberQueuePush(GMPS_FiberQueue *q, GMPS_Fiber *fbr) {
    atomic_store(&(fbr->nextFiber), NULL);
    if (q->tail != NULL) {
        atomic_store(&(q->tail->nextFiber), fbr);
    } else {
        q->head = fbr;
    }
    q->tail = fbr;
    q->size++;
}

static GMPS_Fiber *fiberQueuePop(GMPS_FiberQueue *q) {
    GMPS_Fiber *fbr = q->head;

    /* FIFO queue so pop takes from head */
    if (fbr == NULL) return NULL;
    q->head = atomic_load(&(fbr->nextFiber));
    if (q->head == NULL) q->tail = NULL;
    q->size--;
    atomic_store(&(fbr->nextFiber), NULL);

    return fbr;
}

/* This is the fixed limit for processors (static allocation) */
#define MAXPROCS 256

/* Global scheduler tracking/management object */
struct GMPS_Sched {
    /* Mutex for controlling non-atomic field access */
    WXThread_Mutex lock;

    /* Id generators for fibers and threads, processors are fixed */
    _Atomic(uint64_t) fIdGen;
    _Atomic(uint64_t) tIdGen;

    /* Global run queue, only modify under scheduler.lock */
    GMPS_FiberQueue runQ;

    /* Free fiber list (global) */
    WXThread_Mutex freeFiberLock;
    GMPS_Fiber *freeFiberList;
    int32_t freeFiberCount;

    /* Full and idle processor list */
    uint32_t procCount;
    GMPS_Processor *processors[MAXPROCS];
    _Atomic(GMPS_Processor *) idleProcList;
    _Atomic(uint32_t) idleProcCount;

    /* Thread management elements (note that idle is managed under lock) */
    _Atomic(GMPS_Thread *) threadList;
    _Atomic(uint32_t) threadCount;
    GMPS_Thread *idleThreadList;
    int32_t idleThreadCount;
    _Atomic(int32_t) spinningCount;

    /* Network polling via epoll, thread-safe without mutex */
    int epollFd;

} scheduler;

/* Global registry for fiber-local storage support */
#define GMPS_FLS_MAX_KEYS 16
static struct {
    WXThread_Mutex lock;
    _Atomic(uint32_t) keyCount;
    GMPS_FlsDestructor destructors[GMPS_FLS_MAX_KEYS];
} flsRegistry;

/* For lack of a better place, wrap the global run queue here */
static void globRunQPut(GMPS_Fiber *fbr) {
    (void) WXThread_MutexLock(&(scheduler.lock));
    fiberQueuePush(&(scheduler.runQ), fbr);
    (void) WXThread_MutexUnlock(&(scheduler.lock));
}

/* Give up counting, lots of forward declarations to keep things tidy */
static void runQPut(GMPS_Processor *proc, GMPS_Fiber *fbr, int next);
static int runQPutIfRoom(GMPS_Processor *proc, GMPS_Fiber *fbr);
static void startThread(GMPS_Processor *proc, int spinning);
static void parkThread(GMPS_Thread *thr);
static int netpoll(int32_t delay, GMPS_FiberQueue *q);
static void yieldFiber(GMPS_Fiber *fbr, GMPS_ParkFn parkFn, void *parkArg);

/* NOTE: this method *must* be called under scheduler lock */
GMPS_Fiber *globRunQGet(GMPS_Processor *proc, int32_t max) {
    GMPS_Fiber *fbr, *tfbr;
    uint32_t cnt;

    /* Grabs one but drag in extras if local was drained */
    if (fiberQueueIsEmpty(&(scheduler.runQ))) return NULL;
    cnt = scheduler.runQ.size;
    if (cnt > scheduler.procCount) cnt = scheduler.procCount;
    if ((max > 0) && (cnt > max)) cnt = max;
    if (cnt > (LOCAL_RUNQ_SIZE / 2)) cnt = LOCAL_RUNQ_SIZE / 2;

    /* Grab the one we are going to return */
    fbr = fiberQueuePop(&(scheduler.runQ));
    cnt--;

    /* Push without overflow (already have lock), return to global if full */
    for (; cnt > 0; cnt--) {
        tfbr = fiberQueuePop(&(scheduler.runQ));
        if (tfbr == NULL) break;
        if (!runQPutIfRoom(proc, tfbr)) {
            fiberQueuePush(&(scheduler.runQ), tfbr);
            break;
        }
    }

    return fbr;
}

/********** Fiber management functions **********/

/* TODO - determine best size, we don't reallocate like Go */
#define STACK_SIZE (64 * 1024)

static GMPS_Fiber *allocFiber() {
    GMPS_Fiber *fbr = (GMPS_Fiber *) WXCalloc(sizeof(GMPS_Fiber));
    if (fbr == NULL) return NULL;

    /* Allocate the stack with a protected page at the bottom */
    size_t pageSize = sysconf(_SC_PAGESIZE);
    size_t totalSize = STACK_SIZE + pageSize;
    uint8_t *mem = mmap(NULL, totalSize, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) {
        WXFree(fbr);
        return NULL;
    }
    if (mprotect(mem, pageSize, PROT_NONE) < 0) {
        (void) munmap(mem, totalSize);
        WXFree(fbr);
        return NULL;
    }

    fbr->ctx.stack = mem + pageSize;
    fbr->ctx.stackSize = STACK_SIZE;
#ifdef HAVE_VALGRIND_VALGRIND_H
    fbr->valgrindStackId =
        VALGRIND_STACK_REGISTER(fbr->ctx.stack,
                                fbr->ctx.stack + fbr->ctx.stackSize);
#endif

    return fbr;
}

/* Should really call this method poop()... */
static void freeFiber(GMPS_Fiber *fbr) {
    if (fbr->ctx.stack != NULL) {
#ifdef HAVE_VALGRIND_VALGRIND_H
        VALGRIND_STACK_DEREGISTER(fbr->valgrindStackId);
#endif
        size_t pageSize = sysconf(_SC_PAGESIZE);
        (void) munmap(fbr->ctx.stack - pageSize, fbr->ctx.stackSize + pageSize);
    }
    WXFree(fbr);
}

/* Get a fiber from the free cache or create a new one */
static GMPS_Fiber *getFiber(GMPS_Processor *proc) {
    GMPS_Fiber *fbr;

    /* Try local cache first */
    fbr = proc->freeFiberList;
    if (fbr != NULL) {
        proc->freeFiberList = atomic_load(&(fbr->nextFiber));
        proc->freeFiberCount--;
        atomic_store(&(fbr->nextFiber), NULL);
        return fbr;
    }

    /* Try global cache */
    (void) WXThread_MutexLock(&(scheduler.freeFiberLock));
    fbr = scheduler.freeFiberList;
    if (fbr != NULL) {
        scheduler.freeFiberList = atomic_load(&(fbr->nextFiber));
        scheduler.freeFiberCount--;
    }
    (void) WXThread_MutexUnlock(&(scheduler.freeFiberLock));
    if (fbr != NULL) {
        atomic_store(&(fbr->nextFiber), NULL);
        return fbr;
    }

    /* No luck finding one, make a new one */
    return allocFiber();
}

/* Push the fiber back into the free cache */
static void releaseFiber(GMPS_Processor *proc, GMPS_Fiber *fbr) {
    uint32_t key, keyCount;
    GMPS_FlsDestructor destr;
    void *value;

    /* Note: fiber exit no longer touches polling, registration tied to desc */

    /* Clean up any fiber-local storage values if destructor is registered */
    keyCount = atomic_load(&(flsRegistry.keyCount));
    for (key = 0; key < keyCount; key++) {
        destr = flsRegistry.destructors[key];
        value = fbr->flsData[key];
        if ((destr != NULL) && (value != NULL)) {
            destr(value);
        }
    }
    (void) memset(fbr->flsData, 0, sizeof(fbr->flsData));

    atomic_store(&(fbr->status), SFBR_DEAD);
    fbr->startFn = NULL;
    fbr->fnArg = NULL;
    gmps_ctx_reset(&(fbr->ctx));

    /* Add to local cache, with limits */
    if (proc->freeFiberCount < 64) {
        atomic_store(&(fbr->nextFiber), proc->freeFiberList);
        proc->freeFiberList = fbr;
        proc->freeFiberCount++;
        return;
    }

    /* Add to global cache */
    (void) WXThread_MutexLock(&(scheduler.freeFiberLock));
    atomic_store(&(fbr->nextFiber), scheduler.freeFiberList);
    scheduler.freeFiberList = fbr;
    scheduler.freeFiberCount++;
    (void) WXThread_MutexUnlock(&(scheduler.freeFiberLock));
}

/* Entry point for a fiber, launches the caller provided function/arg */
static void fiberStartFn() {
    GMPS_Thread *thr = _tlsThread;
    GMPS_Processor *proc = thr->currProcessor;
    GMPS_Fiber *fbr = thr->currFiber;

#ifdef SCHEDULER_DEBUG
    (void) fprintf(stderr, "--> Running start function for fiber %lu\n",
                   (long unsigned) fbr->id);
#endif
    if (fbr->startFn != NULL) {
        fbr->startFn(fbr->fnArg);
    }
#ifdef SCHEDULER_DEBUG
    (void) fprintf(stderr, "--> Exit of start function for fiber %lu\n",
                   (long unsigned) fbr->id);
#endif

    /* Note that the user function may have done waits, etc. so stale */
    thr = _tlsThread;
    proc = thr->currProcessor;
    fbr = thr->currFiber;

    /* Nothing to do if this is the g0 scheduling fiber */
    if ((fbr == NULL) || (fbr == thr->g0)) return;

    /* Clear the park callback so schedule() sees completion, not yield */
    thr->parkFn = NULL;
    thr->parkArg = NULL;
    thr->parkFiber = NULL;

    /* Disassociate and defer release to g0 (still on this stack) */
    thr->currFiber = NULL;
    fbr->thread = NULL;
    thr->exitFiber = fbr;

    /* Jump to g0 context without save (we're done here) */
    _gmps_ctx_jump(&(thr->g0->ctx));
}

/********** Processor management functions **********/

/* NOTE: idleProcPut/Get/Remove must be called under scheduler lock! */
static void idleProcPut(GMPS_Processor *proc) {
    atomic_store(&(proc->status), SPRC_IDLE);
    proc->nextProc = atomic_load(&(scheduler.idleProcList));
    atomic_store(&(scheduler.idleProcList), proc);
    (void) atomic_fetch_add(&(scheduler.idleProcCount), 1);
}

static GMPS_Processor *idleProcGet() {
    GMPS_Processor *next, *proc = atomic_load(&(scheduler.idleProcList));
    while (proc != NULL) {
        next = proc->nextProc;
        if (atomic_compare_exchange_weak(&(scheduler.idleProcList),
                                         &proc, next)) {
            atomic_fetch_sub(&(scheduler.idleProcCount), 1);
            proc->nextProc = NULL;
            return proc;
        }

        proc = atomic_load(&(scheduler.idleProcList));
    }

    return NULL;
}

/* Remove the given processor from the scheduler idle list, TRUE if taken */
static int idleProcRemove(GMPS_Processor *proc) {
    GMPS_Processor *prev = NULL, *prc = atomic_load(&(scheduler.idleProcList));

    while (prc != NULL) {
        if (prc == proc) {
            if (prev == NULL) {
                atomic_store(&(scheduler.idleProcList), prc->nextProc);
            } else {
                prev->nextProc = prc->nextProc;
            }
            prc->nextProc = NULL;
            (void) atomic_fetch_sub(&(scheduler.idleProcCount), 1);
            return TRUE;
        }

        prev = prc;
        prc = prc->nextProc;
    }

    return FALSE;
}

/* This could use _tlsThread (always current) but callers have thread */
static void acquireProc(GMPS_Thread *me, GMPS_Processor *proc) {
    atomic_store(&(proc->thread), me);
    me->currProcessor = proc;
    atomic_store(&(proc->status), SPRC_RUNNING);
}

static GMPS_Processor *releaseProc(GMPS_Thread *me) {
    GMPS_Processor *proc = me->currProcessor;

    if (proc == NULL) return NULL;

    atomic_store(&(proc->thread), NULL);
    me->currProcessor = NULL;
    atomic_store(&(proc->status), SPRC_IDLE);

    return proc;
}

/* Multiple routines to work with the processor run queue */
static int runQPutSlow(GMPS_Processor *proc, GMPS_Fiber *fbr,
                       uint32_t hd, uint32_t tl) {
    GMPS_Fiber *tmp, *batch[LOCAL_RUNQ_SIZE / 2 + 1];
    uint32_t idx, idy, cnt = (tl - hd) / 2;

    /* Steal leading half from the run queue, add incoming */
    if (cnt != (LOCAL_RUNQ_SIZE / 2)) return FALSE;
    for (idx = 0; idx < cnt; idx++) {
        batch[idx] = proc->runQ[(hd + idx) % LOCAL_RUNQ_SIZE];
    }
    if (!atomic_compare_exchange_strong(&(proc->runQHead),
                                        &hd, hd + cnt)) return FALSE;
    batch[cnt] = fbr;

#ifdef SCHEDULER_DEBUG
    (void) fprintf(stderr, "--> Prc-%lu, half to global, now %lu -> %lu?\n",
                   (long unsigned) proc->id, (long unsigned) hd + cnt,
                   (long unsigned) tl);
#endif

    /* Shuffle for fairness */
    for (idx = 1; idx <= cnt; idx++) {
        idy = fastRandN(idx + 1);
        tmp = batch[idx];
        batch[idx] = batch[idy];
        batch[idy] = tmp;
    }

    /* Put on global queue */
    (void) WXThread_MutexLock(&(scheduler.lock));
    for (idx = 0; idx <= cnt; idx++) {
        fiberQueuePush(&(scheduler.runQ), batch[idx]);
    }
    (void) WXThread_MutexUnlock(&(scheduler.lock));

#ifdef SCHEDULER_DEBUG
    (void) fprintf(stderr, "--> Half to global queue, total %lu\n",
                   (long unsigned) scheduler.runQ.size);
#endif

    return TRUE;
}

static void runQPut(GMPS_Processor *proc, GMPS_Fiber *fbr, int next) {
    /* If so indicated, try to swap into the priority slot */
    while (next) {
        GMPS_Fiber *oldNext = atomic_load(&(proc->runNext));
        if (atomic_compare_exchange_strong(&(proc->runNext),
                                           &oldNext, fbr)) {
            /* If there wasn't one, we're done, otherwise bounced... */
#ifdef SCHEDULER_DEBUG
            (void) fprintf(stderr, "--> Fbr-%lu on next prc-%lu, %s\n",
                           (long unsigned) fbr->id, (long unsigned) proc->id,
                           ((oldNext == NULL) ? "all done" :
                                                "bumped existing"));
#endif
            if (oldNext == NULL) return;
            fbr = oldNext;
            break;
        }
    }

    /* Push onto the runqueue, bumping on overflow */
    while (TRUE) {
        uint32_t hd = atomic_load_explicit(&(proc->runQHead),
                                           memory_order_acquire);
        uint32_t tl = atomic_load(&(proc->runQTail));

        if ((tl - hd) < LOCAL_RUNQ_SIZE) {
            proc->runQ[tl % LOCAL_RUNQ_SIZE] = fbr;
            atomic_store_explicit(&(proc->runQTail), tl + 1,
                                  memory_order_release);
#ifdef SCHEDULER_DEBUG
            (void) fprintf(stderr, "--> Fbr-%lu on runq prc-%lu, %lu -> %lu\n",
                           (long unsigned) fbr->id, (long unsigned) proc->id,
                           (long unsigned) hd, (long unsigned) tl + 1);
#endif
            return;
        }

        /* Queue is full, take some with it to the global queue */
        if (runQPutSlow(proc, fbr, hd, tl)) return;
    }
}

/* Non-spill version of above (have lock), return FALSE if local queue full */
static int runQPutIfRoom(GMPS_Processor *proc, GMPS_Fiber *fbr) {
    uint32_t hd = atomic_load_explicit(&(proc->runQHead),
                                       memory_order_acquire);
    uint32_t tl = atomic_load(&(proc->runQTail));

    if ((tl - hd) >= LOCAL_RUNQ_SIZE) return FALSE;

    proc->runQ[tl % LOCAL_RUNQ_SIZE] = fbr;
    atomic_store_explicit(&(proc->runQTail), tl + 1, memory_order_release);

    return TRUE;
}

static GMPS_Fiber *runQGet(GMPS_Processor *proc, int *fromQueue) {
    /* Grab the priority entry first, if there */
    GMPS_Fiber *next = atomic_load(&(proc->runNext));
    while (next != NULL) {
        if (atomic_compare_exchange_strong(&(proc->runNext), &next, NULL)) {
            *fromQueue = FALSE;
            return next;
        }
        next = atomic_load(&(proc->runNext));
    }

    /* Get from regular queue */
    while (TRUE) {
        uint32_t hd = atomic_load_explicit(&(proc->runQHead),
                                           memory_order_acquire);
        uint32_t tl = atomic_load(&(proc->runQTail));

        if (tl == hd) {
            *fromQueue = TRUE;
            return NULL;
        }

        GMPS_Fiber *fbr = proc->runQ[hd % LOCAL_RUNQ_SIZE];
        if (atomic_compare_exchange_strong(&(proc->runQHead), &hd, hd + 1)) {
            *fromQueue = TRUE;
            return fbr;
        }
    }
}

static int runQIsEmpty(GMPS_Processor *proc) {
    uint32_t hd = atomic_load(&(proc->runQHead));
    uint32_t tl = atomic_load(&(proc->runQTail));
    GMPS_Fiber *next = atomic_load(&(proc->runNext));
    return (tl == hd) && (next == NULL);
}

/* Grab a half of fibers from the processor, including next if indicated */
static uint32_t runQGrab(GMPS_Processor *proc, GMPS_Fiber **batch,
                         uint32_t batchHead, int stealRunNext) {
    GMPS_Fiber *fbr;
    uint32_t idx;

    while (1) {
        uint32_t hd = atomic_load_explicit(&(proc->runQHead),
                                           memory_order_acquire);
        uint32_t tl = atomic_load_explicit(&(proc->runQTail),
                                           memory_order_acquire);
        uint32_t cnt = tl - hd;
        cnt = cnt - cnt / 2;

        /* If empty (and permitted) try to steal the next entry */
        if (cnt == 0) {
            if (stealRunNext) {
                fbr = atomic_load(&(proc->runNext));
                if (fbr != NULL) {
                    if (!atomic_compare_exchange_strong(&(proc->runNext),
                                                        &fbr, NULL)) {
                        /* Try, try again */
                        continue;
                    }
                    batch[batchHead % LOCAL_RUNQ_SIZE] = fbr;
                    return 1;
                }
            }
            return 0;
        }

        if (cnt > (LOCAL_RUNQ_SIZE / 2)) {
            /* Someone else is adjusting the queue, try again */
            continue;
        }

        /* Copy selection and sneak unopposed */
        for (idx = 0; idx < cnt; idx++) {
            fbr = proc->runQ[(hd + idx) % LOCAL_RUNQ_SIZE];
            batch[(batchHead + idx) % LOCAL_RUNQ_SIZE] = fbr;
        }
        if (atomic_compare_exchange_strong(&(proc->runQHead), &hd, hd + cnt)) {
            return cnt;
        }
    }
}

/* Steal from procFrom to fill procTo, returning last stolen (get) */
static GMPS_Fiber *runQSteal(GMPS_Processor *procTo, GMPS_Processor *procFrom,
                             int stealRunNext) {
    uint32_t hd, tl = atomic_load(&(procTo->runQTail));
    uint32_t cnt = runQGrab(procFrom, procTo->runQ, tl, stealRunNext);
    if (cnt == 0) return NULL;

    /* Grab last one, if that was it then tail doesn't change */
    GMPS_Fiber *fbr = procTo->runQ[(tl + (--cnt)) % LOCAL_RUNQ_SIZE];
    if (cnt == 0) return fbr;

    /* Otherwise need to update tail, note we are filling ourselves - no race */
    hd = atomic_load_explicit(&(procTo->runQHead), memory_order_acquire);
    if (tl - hd + cnt >= LOCAL_RUNQ_SIZE) {
        (void) fprintf(stderr, "runQSteal: runQ overflow\n");
        /* Ugh, this is less than ideal */
        abort();
    }
    atomic_store_explicit(&(procTo->runQTail), tl + cnt, memory_order_release);
    return fbr;
}

/* How many times to attempt stealing work */
#define STEAL_TRIES 4

static GMPS_Fiber *stealWork(GMPS_Processor *proc) {
    uint32_t start, idy, procCount = scheduler.procCount;
    int idx, stealRunNext;
    GMPS_Fiber *fbr;

    for (idx = 0; idx < STEAL_TRIES; idx++) {
        stealRunNext = (idx == STEAL_TRIES - 1);

        /* Random starting point for fairness */
        start = fastRandN(procCount);

        for (idy = 0; idy < procCount; idy++) {
            GMPS_Processor *targ =
                     scheduler.processors[(start + idy) % procCount];

            /* Skip if invalid, myself or twiddling its thumbs */
            if ((targ == proc) || (targ == NULL)) continue;
            if (atomic_load(&(targ->status)) == SPRC_IDLE) continue;

            fbr = runQSteal(proc, targ, stealRunNext);
            if (fbr != NULL) return fbr;
        }
    }

    return NULL;
}

static void wakeProc(void) {
    GMPS_Processor *proc;
    int32_t exp = 0;

    /* Be conservative about spinning threads */
    if (atomic_load(&(scheduler.spinningCount)) != 0) return;

    /* Only wake if no threads are spinning, will be one now */
    if (!atomic_compare_exchange_strong(&(scheduler.spinningCount),
                                        &exp, 1)) {
        return;
    }

    /* Grab an idle processor */
    (void) WXThread_MutexLock(&(scheduler.lock));
    proc = idleProcGet();
    if (proc == NULL) {
        /* Processor no longer idle, revert spinning marker and proceed */
        atomic_fetch_sub(&(scheduler.spinningCount), 1);
        (void) WXThread_MutexUnlock(&(scheduler.lock));
        return;
    }
    (void) WXThread_MutexUnlock(&(scheduler.lock));

    /* Launch a spinning thread with the processor */
    startThread(proc, TRUE);
}

static void handoff(GMPS_Processor *proc) {
    /* If local/global queue has work, hand off to another thread */
    if ((!runQIsEmpty(proc)) || (!fiberQueueIsEmpty(&(scheduler.runQ)))) {
        startThread(proc, FALSE);
        return;
    }

    /* If no spinning threads and idle procs, hand off to a spinner */
    if ((atomic_load(&(scheduler.spinningCount)) == 0) &&
            (atomic_load(&(scheduler.idleProcCount)) > 0)) {
        /* Same as wakeProc, increment before start to keep count correct */
        (void) atomic_fetch_add(&(scheduler.spinningCount), 1);
        startThread(proc, TRUE);
        return;
    }

    /* No work to do, just put the processor on the idle list */
    (void) WXThread_MutexLock(&(scheduler.lock));
    idleProcPut(proc);
    (void) WXThread_MutexUnlock(&(scheduler.lock));
}

/********** Thread management functions **********/

static GMPS_Thread *allocThread() {
    GMPS_Thread *thr = (GMPS_Thread *) WXCalloc(sizeof(GMPS_Thread));
    if (thr == NULL) return NULL;

    /* Caller will set the osThread instance */
    thr->id = atomic_fetch_add(&(scheduler.tIdGen), 1);

    if (WXThread_MutexInit(&(thr->idleLock), FALSE) != WXTRC_OK) {
        WXFree(thr);
        return NULL;
    }
    if (WXThread_CondInit(&(thr->idleCond)) != WXTRC_OK) {
        (void) WXThread_MutexDestroy(&(thr->idleLock));
        WXFree(thr);
        return NULL;
    }
    atomic_store(&(thr->idle), FALSE);
    atomic_store(&(thr->spinning), FALSE);

    /* Create the g0/scheduling fiber */
    thr->g0 = allocFiber();
    if (thr->g0 == NULL) {
        (void) WXThread_CondDestroy(&(thr->idleCond));
        (void) WXThread_MutexDestroy(&(thr->idleLock));
        WXFree(thr);
        return NULL;
    }
    thr->g0->id = 0;
    atomic_store(&(thr->g0->status), SFBR_RUNNING);

    return thr;
}

static void freeThread(GMPS_Thread *thr) {
    (void) WXThread_MutexDestroy(&(thr->idleLock));
    (void) WXThread_CondDestroy(&(thr->idleCond));
    if (thr->g0 != NULL) {
        freeFiber(thr->g0);
    }
    WXFree(thr);
}

/* Find a runnable fiber instance, from backlog, stealing or waiting */
static GMPS_Fiber *findRunnable(int *fromQueue) {
    GMPS_Thread *thr = _tlsThread;
    GMPS_FiberQueue netList;
    GMPS_Processor *proc;
    GMPS_Fiber *fbr;
    int32_t idx;

top:
    /* Waits and retries below may alter the current processor, start fresh */
    proc = thr->currProcessor;

    /* Periodically check the global queue for fairness */
    /* Note: do not combine, because global queue might empty while looking */
    *fromQueue = FALSE;
    if (((proc->schedTick % 61) == 0) &&
            (!fiberQueueIsEmpty(&(scheduler.runQ)))) {
        (void) WXThread_MutexLock(&(scheduler.lock));
        fbr = globRunQGet(proc, 0);
        (void) WXThread_MutexUnlock(&(scheduler.lock));
        if (fbr != NULL) {
#ifdef SCHEDULER_DEBUG
            (void) fprintf(stderr, "--> findRun: got fbr-%lu from global\n",
                           (long unsigned) fbr->id);
#endif
            return fbr;
        }
    }

    /* Target the local queue first */
    fbr = runQGet(proc, fromQueue);
    if (fbr != NULL) {
#ifdef SCHEDULER_DEBUG
            (void) fprintf(stderr, "--> findRun: got fbr-%lu from local %lu\n",
                           (long unsigned) fbr->id, (long unsigned) proc->id);
#endif
        return fbr;
    }

    /* Look to global queue next */
    if (!fiberQueueIsEmpty(&(scheduler.runQ))) {
        (void) WXThread_MutexLock(&(scheduler.lock));
        fbr = globRunQGet(proc, 0);
        (void) WXThread_MutexUnlock(&(scheduler.lock));
        if (fbr != NULL) {
#ifdef SCHEDULER_DEBUG
            (void) fprintf(stderr, "--> findRun: got fbr-%lu from global\n",
                           (long unsigned) fbr->id);
#endif
            return fbr;
        }
    }

    /* Poll network (non-blocking) */
    if (netpoll(0, &netList)) {
        /* Take the first one for ourselves */
        fbr = fiberQueuePop(&netList);

        /* Put rest on global queue */
        (void) WXThread_MutexLock(&(scheduler.lock));
        while (!fiberQueueIsEmpty(&netList)) {
            GMPS_Fiber *nf = fiberQueuePop(&netList);
            fiberQueuePush(&(scheduler.runQ), nf);
        }
        (void) WXThread_MutexUnlock(&(scheduler.lock));

        return fbr;
    }

    /* Try to steal work, if spinning or less than half busy spinning */
    uint32_t runCount = scheduler.procCount -
                              atomic_load(&(scheduler.idleProcCount));
    if (atomic_load(&(thr->spinning)) ||
            (2 * atomic_load(&(scheduler.spinningCount)) < runCount)) {
        /* Well, we're spinning now */
        if (!atomic_load(&(thr->spinning))) {
            atomic_store(&(thr->spinning), TRUE);
            atomic_fetch_add(&(scheduler.spinningCount), 1);
        }

        fbr = stealWork(proc);
        if (fbr != NULL) return fbr;
    }

    /* Nothing left to do - release processor and park thread */

    /* First check global queue one more time with lock held */
    (void) WXThread_MutexLock(&(scheduler.lock));
    if (!fiberQueueIsEmpty(&(scheduler.runQ))) {
        fbr = globRunQGet(proc, 0);
        if (fbr != NULL) {
            (void) WXThread_MutexUnlock(&(scheduler.lock));
            return fbr;
        }
    }

    /* Release processor */
    GMPS_Processor *oldp = releaseProc(thr);
    idleProcPut(oldp);
    (void) WXThread_MutexUnlock(&(scheduler.lock));

    /* Stop spinning if we were */
    if (atomic_load(&(thr->spinning))) {
        atomic_store(&(thr->spinning), FALSE);
        atomic_fetch_sub(&(scheduler.spinningCount), 1);

        /* First double-check the global queue before parking to avoid stall */
        if (!fiberQueueIsEmpty(&(scheduler.runQ))) {
            (void) WXThread_MutexLock(&(scheduler.lock));
            proc = idleProcGet();
            (void) WXThread_MutexUnlock(&(scheduler.lock));
            if (proc != NULL) {
                acquireProc(thr, proc);
                atomic_store(&(thr->spinning), TRUE);
                atomic_fetch_add(&(scheduler.spinningCount), 1);
                goto top;
            }
        }

        /* Double-check for local work before parking */
        for (idx = 0; idx < scheduler.procCount; idx++) {
            GMPS_Processor *targ = scheduler.processors[idx];
            if ((targ != NULL) && (!runQIsEmpty(targ))) {
                (void) WXThread_MutexLock(&(scheduler.lock));
                targ = idleProcGet();
                (void) WXThread_MutexUnlock(&(scheduler.lock));
                if (targ != NULL) {
                    acquireProc(thr, targ);
                    atomic_store(&(thr->spinning), TRUE);
                    atomic_fetch_add(&(scheduler.spinningCount), 1);
                    goto top;
                }
                break;
            }
        }
    }

    /*
     * If all threads park while fibers are waiting on sockets,
     * an external thread must call GMPS_NetPoll() to deliver
     * events and restart scheduling.
     */

    /* Wait for something to do and start again */
    parkThread(thr);
    goto top;
}

/* Post general yield, safely set status and push back onto queue */
/* Avoids race where thread grabs fiber before context switch completes */
static int yieldParkFn(GMPS_Fiber *fbr, void *arg) {
    GMPS_Thread *thr = _tlsThread;
    GMPS_Processor *proc = thr->currProcessor;

    atomic_store(&(fbr->status), SFBR_RUNNABLE);
    runQPut(proc, fbr, FALSE);

    return TRUE;
}

/********** Poll descriptor management **********/

/*
 * Polldesc table (indexed by descriptor) along with lock to manage it.  Lock
 * must not be held with scheduler, transitions are handled by atomic read and
 * sequence tracking so no lock needed for dispatch.  Size is driven by ulimit,
 * sparsely populated so most of table is virtual.
 */
static GMPS_PollDesc *pdTable = NULL;
static uint32_t pdTableSize = 0;
static WXThread_Mutex pdLock = WXTHREAD_MUTEX_STATIC_INIT;

/* Sequencer to mark descriptor revisions and avoid stale notifications */
static _Atomic(uint64_t) pdSeqGen = 1;

/* Acquire/register a polldesc instance for the socket, returning sequence */
static GMPS_PollDesc *pdAcquire(WXSocket sock, uint64_t *seqRef) {
    struct epoll_event ev;
    GMPS_PollDesc *pd;
    uint64_t seq;
    int rc;

    /* Actually, acquire is easy, just grab the main table slot */
    if ((pdTable == NULL) || (((uint32_t) sock) >= pdTableSize)) return NULL;
    pd = &(pdTable[(uint32_t) sock]);

    /* If slot already has sequence, use in existing state */
    (void) WXThread_MutexLock(&pdLock);
    seq = atomic_load(&(pd->seq));
    if (seq != 0) {
        (void) WXThread_MutexUnlock(&pdLock);
        *seqRef = seq;
        return pd;
    }

    /* Initialize zero/inactive state */
    atomic_store(&(pd->rf), GMPS_PD_NIL);
    atomic_store(&(pd->wf), GMPS_PD_NIL);
    atomic_store(&(pd->cf), GMPS_PD_NIL);
    atomic_store(&(pd->rfEvents), 0);
    atomic_store(&(pd->wfEvents), 0);

    /* Mark the sequence before poll registry, could be immediate events! */
    seq = atomic_fetch_add(&pdSeqGen, 1);
    atomic_store(&(pd->seq), seq);

    /* Always arm even without r/w bits so error and hangup are still caught */
    /*Note - now using level-triggered instead of edge (lost transitions) */
    ev.events = EPOLLONESHOT;
    ev.data.u64 = (seq << GMPS_PD_FD_BITS) | (uint64_t) sock;
    rc = epoll_ctl(scheduler.epollFd, EPOLL_CTL_ADD, (int) sock, &ev);
    if ((rc != 0) && (errno == EEXIST)) {
        /* TODO - descriptor closed without detach, abort? */
        (void) fprintf(stderr, "Socket was closed without poll detach!\n");

        /* Delete existing registration to redirect to new sequence */
        (void) epoll_ctl(scheduler.epollFd, EPOLL_CTL_DEL, (int) sock, NULL);
        rc = epoll_ctl(scheduler.epollFd, EPOLL_CTL_ADD, (int) sock, &ev);
    }

    /* Or we could really be in trouble... */
    if (rc != 0) {
        atomic_store(&(pd->seq), 0);
        (void) WXThread_MutexUnlock(&pdLock);
        return NULL;
    }

    (void) WXThread_MutexUnlock(&pdLock);

    *seqRef = seq;
    return pd;
}

/* Arm the epoll based on wait requirements for the polling descriptor */
static void pdArm(GMPS_PollDesc *pd) {
    int sock = (int) (pd - pdTable);
    struct epoll_event ev;
    uint32_t mask = 0;
    GMPS_Fiber *fbr;
    uint64_t seq;

    /* For each type, indicate desire unless pending already recorded */
    fbr = atomic_load(&(pd->rf));
    if ((fbr != GMPS_PD_NIL) && (fbr != GMPS_PD_READY)) mask |= EPOLLIN;
    fbr = atomic_load(&(pd->wf));
    if ((fbr != GMPS_PD_NIL) && (fbr != GMPS_PD_READY)) mask |= EPOLLOUT;
    fbr = atomic_load(&(pd->cf));
    if ((fbr != GMPS_PD_NIL) && (fbr != GMPS_PD_READY)) {
        mask |= EPOLLIN | EPOLLOUT;
    }

    /* No active waiters, just leave things as they are */
    if (mask == 0) return;

    /* Read includes hangup, grab poll control and pd sequence */
    if ((mask & EPOLLIN) != 0) mask |= EPOLLRDHUP;
    (void) WXThread_MutexLock(&pdLock);
    seq = atomic_load(&(pd->seq));
    if (seq == 0) {
        /* Detached on another fiber/thread, nothing left to arm */
        (void) WXThread_MutexUnlock(&pdLock);
        return;
    }

    /* Level-triggered one shot, kernel notifies if already present/missed */
    ev.events = mask | EPOLLONESHOT;
    ev.data.u64 = (seq << GMPS_PD_FD_BITS) | (uint64_t) sock;
    if ((epoll_ctl(scheduler.epollFd, EPOLL_CTL_MOD, sock, &ev) != 0) &&
            (errno == ENOENT)) {
        /* Reused socket from unregistered drop, reregister */
        (void) epoll_ctl(scheduler.epollFd, EPOLL_CTL_ADD, sock, &ev);
    }
    (void) WXThread_MutexUnlock(&pdLock);
}

/* Shared method to unblock a target polldesc fiber based on I/O state */
static int pdUnblock(GMPS_FiberQueue *q, _Atomic(GMPS_Fiber *) *pf,
                     _Atomic(uint32_t) *pevents, uint32_t events) {
    GMPS_FiberStatus wait;
    GMPS_Fiber *fbr;

    /* Handle concurrent actions through atomic swap, ignore non-ops */
    while (TRUE) {
        fbr = atomic_load(pf);

        /* No waiter or already notified, nothing to do */
        if ((fbr == GMPS_PD_NIL) || (fbr == GMPS_PD_READY)) return 0;

        /* Event in progress, attempt mark so park callback returns to queue */
        if (fbr == GMPS_PD_WAIT) {
            if (atomic_compare_exchange_strong(pf, &fbr, GMPS_PD_READY)) {
                /* Merge the new events with existing in the tracking value */
                if (events != 0) atomic_fetch_or(pevents, events);
                return 0;
            }
            continue;
        }

        /* Fiber is actively waiting, unmark and wake below */
        if (atomic_compare_exchange_strong(pf, &fbr, GMPS_PD_NIL)) break;
    }

    /* Tricky code never wins, just store return events on the waking fiber */
    atomic_store(&(fbr->pollEvents), events);

    /* Awaken the parked fiber, if not already running (concurrent events) */
    wait = SFBR_WAITING;
    if (!atomic_compare_exchange_strong(&(fbr->status), &wait,
                                        SFBR_RUNNABLE)) return 0;
    if (q != NULL) {
        fiberQueuePush(q, fbr);
    } else {
        globRunQPut(fbr);
        wakeProc();
    }

    return 1;
}

/* Based on event flags, trigger/mark waiting fiber instances (returns wakes) */
static int pdReady(GMPS_FiberQueue *q, GMPS_PollDesc *pd, uint32_t events) {
    int cnt = 0;

    /* Unblock with read/write only, merging into target events tracker */
    events &= (GMPS_EVT_IN | GMPS_EVT_OUT);
    if ((events & GMPS_EVT_IN) != 0)
        cnt += pdUnblock(q, &(pd->rf), &(pd->rfEvents), events);
    if ((events & GMPS_EVT_OUT) != 0)
        cnt += pdUnblock(q, &(pd->wf), &(pd->wfEvents), events);
    cnt += pdUnblock(q, &(pd->cf), &(pd->rfEvents), events);

    return cnt;
}

/* Reset the polldesc instance for the given socket (prior to close) */
static int pdDetach(WXSocket sock) {
    GMPS_PollDesc *pd;

    /* Same conditions as acquire */
    if ((pdTable == NULL) || (((uint32_t) sock) >= pdTableSize)) return FALSE;
    pd = &(pdTable[(uint32_t) sock]);

    /* Reset descriptor elements (including epoll) under polldesc lock */
    (void) WXThread_MutexLock(&pdLock);
    if (atomic_load(&(pd->seq)) == 0) {
        /* Already detached, move along */
        (void) WXThread_MutexUnlock(&pdLock);
        return FALSE;
    }
    atomic_store(&(pd->seq), 0);
    (void) epoll_ctl(scheduler.epollFd, EPOLL_CTL_DEL, (int) sock, NULL);
    (void) WXThread_MutexUnlock(&pdLock);

    /* Wake waiting fibers outside of polldesc lock, may trigger sched lock */
    (void) pdUnblock(NULL, &(pd->rf), &(pd->rfEvents), 0);
    (void) pdUnblock(NULL, &(pd->wf), &(pd->wfEvents), 0);
    (void) pdUnblock(NULL, &(pd->cf), &(pd->rfEvents), 0);

    return TRUE;
}

/* Post socket yield (on g0), exchange wait marker for polldesc fiber ref */
static int socketParkFn(GMPS_Fiber *fbr, void *arg) {
    _Atomic(GMPS_Fiber *) *pf = (_Atomic(GMPS_Fiber *) *) arg;
    GMPS_Fiber *wait = GMPS_PD_WAIT;

    /* Mark wait status on fiber before reference can be claimed */
    atomic_store(&(fbr->status), SFBR_WAITING);

    /* Swap completes wait transition otherwise do not park the fiber */
    if (atomic_compare_exchange_strong(pf, &wait, fbr)) return TRUE;
    return FALSE;
}

/* Heart of the event wait, yield the fiber on polldesc unless already marked */
static uint32_t pdWait(GMPS_Fiber *fbr, GMPS_PollDesc *pd, uint64_t seq,
                       uint32_t events) {
    GMPS_Fiber *of, *rslot, *wslot;
    _Atomic(GMPS_Fiber *) *pf;
    _Atomic(uint32_t) *pevt;
    uint32_t res;
    int cmb;

    /* Discard spurious event on a reused descriptor instance (wrong seq) */
    if (atomic_load(&(pd->seq)) != seq) return 0;

    /* Grab the correct polldesc fiber wait entry (track the combined/both) */
    cmb = (((events & GMPS_EVT_IN) != 0) && ((events & GMPS_EVT_OUT) != 0));
    if (cmb) {
        /* Borrows the read word, exclusion below guarantees it is free */
        pf = &(pd->cf);
        pevt = &(pd->rfEvents);
    } else if ((events & GMPS_EVT_OUT) != 0) {
        pf = &(pd->wf);
        pevt = &(pd->wfEvents);
    } else {
        pf = &(pd->rf);
        pevt = &(pd->rfEvents);
    }

    /* Check for existing waiter conflict, combined must be dual exlusive */
    if (cmb) {
        rslot = atomic_load(&(pd->rf));
        wslot = atomic_load(&(pd->wf));
        if ((rslot != GMPS_PD_NIL) || (wslot != GMPS_PD_NIL)) {
            return GMPS_EVT_BUSY;
        }
    } else if (atomic_load(&(pd->cf)) != GMPS_PD_NIL) {
        return GMPS_EVT_BUSY;
    }

    /* Transition to wait with a CAS (still must be mode exlusive) */
    of = GMPS_PD_NIL;
    if (!atomic_compare_exchange_strong(pf, &of, GMPS_PD_WAIT)) {
        return GMPS_EVT_BUSY;
    }

    /* Rearm polling based on registered wait instances */
    /* Note that level-arming will immediately mark pending kernel states */
    pdArm(pd);

    /* Zzzzzzzzzzzzzzzzzzzz */
    yieldFiber(fbr, socketParkFn, pf);

    /* On contination, could be poll event or crossover (no wait), clear */
    of = GMPS_PD_READY;
    if (atomic_compare_exchange_strong(pf, &of, GMPS_PD_NIL)) {
        res = atomic_exchange(pevt, 0);
    } else {
        res = atomic_exchange(&(fbr->pollEvents), 0);
    }
    res &= (GMPS_EVT_IN | GMPS_EVT_OUT);

    /* Return with no event if invalid (descriptor closed/reused) */
    if (atomic_load(&(pd->seq)) != seq) return 0;

    /* Unless no result, fallback to requested events */
    if (res == 0) res = events & (GMPS_EVT_IN | GMPS_EVT_OUT);

    return res;
}

/* Lots of other stuff is called but here is the heart of the routine */
void schedule() {
    GMPS_Thread *thr = _tlsThread;
    GMPS_Processor *proc;
    int fromQueue;

schedule:
#ifdef SCHEDULER_DEBUG
    (void) fprintf(stderr, "--> Entering schedule() for thread %llu\n",
                   (long long unsigned) thr->id);
#endif

    /* If we have no processor, need to wait to acquire one */
    if (thr->currProcessor == NULL) parkThread(thr);

    /* Find a runnable fiber from current processor context */
    GMPS_Fiber *fbr = findRunnable(&fromQueue);
    proc = thr->currProcessor;

    /* Reset spinning if needed */
    if (atomic_load(&(thr->spinning))) {
        atomic_store(&(thr->spinning), FALSE);
        int32_t cnt = atomic_fetch_sub(&(scheduler.spinningCount), 1) - 1;

        if (cnt < 0) {
            fprintf(stderr, "resetspinning: negative spinningCount\n");
            abort();
        }

        /* If we were the last spinner, wake a new one */
        if ((cnt == 0) && (atomic_load(&(scheduler.idleProcCount)) > 0)) {
            wakeProc();
        }
    }

    /* Execute the retrieved fiber, with tick if pulled from queue */
    thr->currFiber = fbr;
    fbr->thread = thr;
    atomic_store(&(fbr->status), SFBR_RUNNING);
    if (fromQueue) proc->schedTick++;

    /* Switch into the target fiber's context */
    _gmps_ctx_switch(&(thr->g0->ctx), &(fbr->ctx));

    /* If non-completion, call park function to handle context closure */
    if (thr->parkFn != NULL) {
        GMPS_Fiber *pf = thr->parkFiber;
        if (!thr->parkFn(pf, thr->parkArg)) {
            /* Park failed, re-queue the fiber */
            atomic_store(&(pf->status), SFBR_RUNNABLE);
            runQPut(proc, pf, TRUE);
        }
        thr->parkFn = NULL;
        thr->parkArg = NULL;
        thr->parkFiber = NULL;
    }

    /* Deferred release for completed fibers (safe now, on g0 stack) */
    if (thr->exitFiber != NULL) {
        releaseFiber(proc, thr->exitFiber);
        thr->exitFiber = NULL;
    }

    /* When it returns, start the process all over again */
    goto schedule;
}

/* Create and schedule a new OS/scheduler thread instance */
static void *threadStartFn(void *arg) {
    GMPS_Thread *thr = (GMPS_Thread *) arg;

    /* Store the thread-local reference and seed the random number generator */
    _tlsThread = thr;
    fastRandInit(thr->id);

    /* If we have a targProcessor, acquire it */
    if (thr->targProcessor != NULL) {
        acquireProc(thr, thr->targProcessor);
        thr->targProcessor = NULL;
    }

    /* Reset context, first schedule call will save current context as g0 */
    gmps_ctx_reset(&(thr->g0->ctx));
    schedule();

    return NULL;
}

static GMPS_Thread *newThread(GMPS_Processor *proc, int spinning) {
    GMPS_Thread *thr = allocThread();
    if (thr == NULL) return NULL;

    /* Set target before thread creation to avoid startup race */
    thr->targProcessor = proc;
    atomic_store(&(thr->spinning), spinning);

    /* Create the thread */
    if (WXThread_Create(&(thr->osThread), threadStartFn, thr) != WXTRC_OK) {
        freeThread(thr);
        return NULL;
    }

    /* Add to full thread list after successful creation */
    thr->allNextThread = atomic_load(&(scheduler.threadList));
    while (!atomic_compare_exchange_weak(&(scheduler.threadList),
                                         &thr->allNextThread, thr)) {}
    atomic_fetch_add(&(scheduler.threadCount), 1);

    return thr;
}

/* Start a thread to run the provided processor */
static void startThread(GMPS_Processor *proc, int spinning) {
    GMPS_Thread *thr;

    /* Grab processor if not provided */
    (void) WXThread_MutexLock(&(scheduler.lock));
    if (proc == NULL) {
        proc = idleProcGet();
        if (proc == NULL) {
            /* No idle processors, something woke up */
            (void) WXThread_MutexUnlock(&(scheduler.lock));
            if (spinning) {
                atomic_fetch_sub(&(scheduler.spinningCount), 1);
            }
            return;
        }
    }

    /* Check for idle thread, start new one if unavailable */
    thr = scheduler.idleThreadList;
    if (thr == NULL) {
        (void) WXThread_MutexUnlock(&(scheduler.lock));

        /* Create new thread instance with target already set */
        thr = newThread(proc, spinning);
        if (thr == NULL) {
            (void) WXThread_MutexLock(&(scheduler.lock));
            idleProcPut(proc);
            (void) WXThread_MutexUnlock(&(scheduler.lock));
            if (spinning) {
                atomic_fetch_sub(&(scheduler.spinningCount), 1);
            }
            return;
        }

        return;
    }

    /* Not so idle anymore */
    scheduler.idleThreadList = thr->idleNextThread;
    thr->idleNextThread = NULL;
    scheduler.idleThreadCount--;
    (void) WXThread_MutexUnlock(&(scheduler.lock));

    thr->targProcessor = proc;
    atomic_store(&(thr->spinning), spinning);

    /* Wake the idle thread instance */
    (void) WXThread_MutexLock(&(thr->idleLock));
    atomic_store(&(thr->idle), FALSE);
    (void) WXThread_CondSignal(&(thr->idleCond));
    (void) WXThread_MutexUnlock(&(thr->idleLock));
}

/* Park the thread in the idle list and wait on condition */
static void parkThread(GMPS_Thread *thr) {
    /* Mark the thread idle state before adding to list, avoid start conflict */
    (void) WXThread_MutexLock(&(thr->idleLock));
    atomic_store(&(thr->idle), TRUE);

    (void) WXThread_MutexLock(&(scheduler.lock));
    thr->idleNextThread = scheduler.idleThreadList;
    scheduler.idleThreadList = thr;
    scheduler.idleThreadCount++;
    (void) WXThread_MutexUnlock(&(scheduler.lock));

    while (atomic_load(&(thr->idle))) {
#ifdef SCHEDULER_DEBUG
        (void) fprintf(stderr, "--> thr-%lu going to sleep (idle)\n",
                           (long unsigned) thr->id);
#endif
        /* Zzzzzzzzzz */
        (void) WXThread_CondWait(&(thr->idleCond), &(thr->idleLock));
#ifdef SCHEDULER_DEBUG
        (void) fprintf(stderr, "--> thr-%lu woken (idle)\n",
                           (long unsigned) thr->id);
#endif
    }
    (void) WXThread_MutexUnlock(&(thr->idleLock));

    /* Awake!  Grab the leading processor */
    acquireProc(thr, thr->targProcessor);
    thr->targProcessor = NULL;
}

/* Park current fiber, return to g0 to schedule with park callback */
static void yieldFiber(GMPS_Fiber *fbr, GMPS_ParkFn parkFn, void *parkArg) {
    GMPS_Thread *thr = _tlsThread;

    /* Set up park callback on the thread for g0 to execute */
    thr->parkFn = parkFn;
    thr->parkArg = parkArg;
    thr->parkFiber = fbr;

    /* Disassociate fiber from thread */
    thr->currFiber = NULL;
    fbr->thread = NULL;

    /* Save current fiber context and switch to g0 */
    _gmps_ctx_switch(&(fbr->ctx), &(thr->g0->ctx));
}

/* Poll for network changes using native epoll */
static int netpoll(int32_t delay, GMPS_FiberQueue *q) {
    struct epoll_event pollEvt[64];
    uint32_t evts, events, fd;
    GMPS_PollDesc *pd;
    int cnt, rc = 0;
    uint64_t data;
    ssize_t idx;

    /* Nothing to poll before the scheduler has initialized */
    if (scheduler.epollFd < 0) return 0;

    cnt = epoll_wait(scheduler.epollFd, pollEvt, 64, delay);
    if (cnt <= 0) return 0;

    fiberQueueInit(q);
    for (idx = 0; idx < cnt; idx++) {
        /* Skip if no desired events notified */
        evts = pollEvt[idx].events;
        if (evts == 0) continue;

        /* Retrieve the associated polldesc and reject spurious by sequence */
        data = pollEvt[idx].data.u64;
        fd = (uint32_t) (data & GMPS_PD_FD_MASK);
        if ((pdTable == NULL) || (fd >= pdTableSize)) continue;
        pd = &(pdTable[fd]);
        if (atomic_load(&(pd->seq)) != (data >> GMPS_PD_FD_BITS)) {
            continue;
        }

        /* Translate to our wake markers */
        events = 0;
        if ((evts & (EPOLLIN | EPOLLRDHUP | EPOLLHUP | EPOLLERR)) != 0) {
            events |= GMPS_EVT_IN;
        }
        if ((evts & (EPOLLOUT | EPOLLHUP | EPOLLERR)) != 0) {
            events |= GMPS_EVT_OUT;
        }
        if (events == 0) continue;

        /* Counts fibers made runnable, an unwatched event contributes none */
        rc += pdReady(q, pd, events);

        /* Rearm the poll based on any remaining waiter instances (one-shot) */
        pdArm(pd);
    }

    return rc;
}

/********** Channel management functions **********/

/* Stack-allocated waiter for a fiber blocked on a channel operation */
typedef struct GMPS_Waiter {
    GMPS_Fiber *fiber;
    void **valRef;
    int success;
    struct GMPS_Waiter *nextWaiter;
} GMPS_Waiter;

/* Thought about somehow reusing the fiber queue, but atomics... */
typedef struct GMPS_WaiterQueue {
    GMPS_Waiter *head;
    GMPS_Waiter *tail;
} GMPS_WaiterQueue;

static void waiterQueueInit(GMPS_WaiterQueue *q) {
    q->head = NULL;
    q->tail = NULL;
}

static void waiterQueuePush(GMPS_WaiterQueue *q, GMPS_Waiter *w) {
    w->nextWaiter = NULL;
    if (q->tail != NULL) {
        q->tail->nextWaiter = w;
    } else {
        q->head = w;
    }
    q->tail = w;
}

/* Also a FIFO queue like the fibers */
static GMPS_Waiter *waiterQueuePop(GMPS_WaiterQueue *q) {
    GMPS_Waiter *w = q->head;
    if (w == NULL) return NULL;
    q->head = w->nextWaiter;
    if (q->head == NULL) q->tail = NULL;
    w->nextWaiter = NULL;
    return w;
}

/* The channel itself, not public because of full queue instances */
struct GMPS_Channel {
    WXThread_Mutex lock;

    /* Ring buffer for buffered channels (NULL/0 if unbuffered) */
    void **buff;
    uint32_t capacity, count;
    uint32_t sendIdx, recvIdx;

    /* Queues of blocked senders and receivers */
    GMPS_WaiterQueue sendQ, recvQ;

    /* Marker for closing of a channel */
    int closed;
};

/* Wake a fiber blocked on a channel operation */
static void chanWakeFiber(GMPS_Fiber *fbr) {
    atomic_store(&(fbr->status), SFBR_RUNNABLE);
    globRunQPut(fbr);
    wakeProc();
}

/* Stack-allocated context to pass wait information to the park callbacks */
typedef struct ChannelParkCtx {
    GMPS_Channel *ch;
    GMPS_Waiter *waiter;
} ChannelParkCtx;

/* Enqueue sender waiter and release channel lock, on g0 */
static int chanSendParkFn(GMPS_Fiber *fbr, void *arg) {
    ChannelParkCtx *ctx = (ChannelParkCtx *) arg;

    atomic_store(&(fbr->status), SFBR_WAITING);
    waiterQueuePush(&(ctx->ch->sendQ), ctx->waiter);
    (void) WXThread_MutexUnlock(&(ctx->ch->lock));

    return TRUE;
}

/* Enqueue receiver waiter and release channel lock, on g0 */
static int chanRecvParkFn(GMPS_Fiber *fbr, void *arg) {
    ChannelParkCtx *ctx = (ChannelParkCtx *) arg;

    atomic_store(&(fbr->status), SFBR_WAITING);
    waiterQueuePush(&(ctx->ch->recvQ), ctx->waiter);
    (void) WXThread_MutexUnlock(&(ctx->ch->lock));

    return TRUE;
}

/* Leave these to last, the public methods for fiber management */

/**
 * Initialize the global scheduler instance with the provided processor
 * count.  Returns TRUE if successful, FALSE on error (not anticipated but
 * just in case).  Note that this method is only to be called once during
 * process startup and does not clean up on failures.
 */
int GMPS_SchedulerInit(int procCount) {
    GMPS_Processor *lastProc = NULL, *proc;
    struct rlimit rlim;
    int idx;

    /* TODO - may need to look at these limits/defaults (with limits!) */
    if (procCount <= 0) procCount = 4;
    if (procCount > MAXPROCS) procCount = MAXPROCS;
    (void) memset(&scheduler, 0, sizeof(struct GMPS_Sched));

    /* Create the polling instance (ensure ready for activity) */
    scheduler.epollFd = -1;
    scheduler.epollFd = epoll_create1(EPOLL_CLOEXEC);
    if (scheduler.epollFd < 0) return FALSE;

    /* Registration table is based on ulimit, sparsely populated (non-res) */
    pdTableSize = 4096;
    if (getrlimit(RLIMIT_NOFILE, &rlim) == 0) {
        pdTableSize = (uint32_t) rlim.rlim_cur;
        if (pdTableSize > (1 << 20)) pdTableSize = (1 << 20);
    }
    pdTable = (GMPS_PollDesc *)
                    WXCalloc(pdTableSize * sizeof(GMPS_PollDesc));
    if (pdTable == NULL) return FALSE;
    atomic_store(&pdSeqGen, 1);

    /* Initialize the global lock and the id generators */
    if (WXThread_MutexInit(&scheduler.lock, FALSE) != WXTRC_OK) return FALSE;
    atomic_store(&(scheduler.fIdGen), 1);
    atomic_store(&(scheduler.tIdGen), 1);

    /* Build the processor array */
    scheduler.procCount = procCount;
    for (idx = 0; idx < procCount; idx++) {
        proc = scheduler.processors[idx] =
            (GMPS_Processor *) WXCalloc(sizeof(GMPS_Processor));
        if (proc == NULL) return FALSE;
        proc->id = idx + 1;
        atomic_store(&(proc->status), SPRC_IDLE);

        /* Prevent schedule() from immediately targetting global queue */
        proc->schedTick = 1;

        /* Zero'th processor will be allocated to current thread */
        if (idx != 0) {
            if (lastProc == NULL) atomic_store(&(scheduler.idleProcList), proc);
            else lastProc->nextProc = proc;
            lastProc = proc;
            scheduler.idleProcCount++;
        }
    }

    /* Initialize the global queue */
    fiberQueueInit(&(scheduler.runQ));

    /* Initialize the auxiliary locks for associated data management */
    (void) WXThread_MutexInit(&(scheduler.freeFiberLock), FALSE);

    /* Initialize the fiber-local storage registry */
    (void) WXThread_MutexInit(&(flsRegistry.lock), FALSE);
    atomic_store(&(flsRegistry.keyCount), 0);

    /* Create the primary thread instance (attached to this thread) */
    GMPS_Thread *thr = allocThread();
    if (thr == NULL) return FALSE;
    thr->osThread = WXThread_Self();
    atomic_store(&(scheduler.threadList), thr);
    atomic_store(&(scheduler.threadCount), 1);
    _tlsThread = thr;
    fastRandInit(thr->id);

    /* Attach zeroth processor to the current thread */
    acquireProc(thr, scheduler.processors[0]);

    return TRUE;
}

/**
 * Start the global scheduler.  This method does not return unless something
 * goes wrong or we implement a shutdown model.
 */
void GMPS_SchedulerStart() {
    GMPS_Thread *thr = _tlsThread;

    /* This mimics the thread start, reset the context to reinit and schedule */
    gmps_ctx_reset(&(thr->g0->ctx));
    schedule();
}

/**
 * Launch a new fiber running the provided function/arg combination.  Returns
 * the underlying fiber object for test purposes only.  In Go this is the 'go'
 * keyword.  Note that this can only be called within either the Init thread
 * or another 'go' routine.
 */
struct GMPS_Fiber *GMPS_Start(GMPS_StartFn startFn, void *arg) {
    GMPS_Thread *thr = _tlsThread;
    GMPS_Processor *proc;
    GMPS_Fiber *fbr;

    /* Nothing to schedule against from a thread the scheduler never saw */
    if (thr == NULL) return NULL;
    proc = thr->currProcessor;

    fbr = getFiber(proc);
    if (fbr == NULL) {
        /* Really not sure what we can do here, except be violent */
        abort();
    }

    fbr->id = atomic_fetch_add(&(scheduler.fIdGen), 1);
    fbr->startFn = startFn;
    fbr->fnArg = arg;
    atomic_store(&(fbr->status), SFBR_RUNNABLE);
    fbr->thread = NULL;

    /* Initialize the fiber's context */
    gmps_ctx_init(&(fbr->ctx), fiberStartFn);

    /* Put on local queue */
    runQPut(proc, fbr, TRUE);

    /* Wake up a processor if needed */
    if ((atomic_load(&(scheduler.idleProcCount)) > 0) &&
            (atomic_load(&(scheduler.spinningCount)) == 0)) {
        wakeProc();
    }

    return fbr;
}

/**
 * Determine whether the caller is currently running on a fiber.
 */
int GMPS_OnFiber() {
    GMPS_Thread *thr = _tlsThread;

    if (thr == NULL) return FALSE;
    if ((thr->currFiber == NULL) || (thr->currFiber == thr->g0)) return FALSE;

    return TRUE;
}

/**
 * Yield the current fiber back to the scheduler.
 */
void GMPS_Yield() {
    GMPS_Thread *thr = _tlsThread;
    GMPS_Fiber *fbr;

    /* Do nothing for a non-scheduled thread or on the scheduling fiber */
    if (thr == NULL) return;
    fbr = thr->currFiber;
    if ((fbr == NULL) || (fbr == thr->g0)) return;

    /* Yield with callback to manage status/queue */
    yieldFiber(fbr, yieldParkFn, NULL);
}

/**
 * Yield/park the current fiber until one of the specified events occurs on
 * the given socket.  Registers the descriptor immediately, fiber attached
 * in the park callback on g0 (once context is switched).
 */
uint32_t GMPS_YieldSocket(WXSocket sock, uint32_t events) {
    GMPS_Thread *thr = _tlsThread;
    GMPS_PollDesc *pd;
    GMPS_Fiber *fbr;
    uint64_t seq;

    /* Do nothing for a non-scheduled thread or on the scheduling fiber */
    if (thr == NULL) return 0;
    fbr = thr->currFiber;
    if ((fbr == NULL) || (fbr == thr->g0)) return 0;
    if (sock == INVALID_SOCKET_FD) return 0;

    /* Ensure a target event, default to read */
    if ((events & (GMPS_EVT_IN | GMPS_EVT_OUT)) == 0) events |= GMPS_EVT_IN;

    /* Acquire polldesc and wait on it */
    pd = pdAcquire(sock, &seq);
    if (pd == NULL) return 0;

    return pdWait(fbr, pd, seq, events);
}

/**
 * Explicitly register a socket with the network poller, for giggles.
 */
int GMPS_SocketRegister(WXSocket sock) {
    uint64_t seq;

    /* This just acquires the corresponding polldesc, does nothing with it */
    if (sock == INVALID_SOCKET_FD) return FALSE;
    if (pdAcquire(sock, &seq) == NULL) return FALSE;
    return TRUE;
}

/**
 * Unregister the specified socket from the network poller.  Any waiters will
 * receive an error condition.  This MUST be called prior to socket close to
 * clean up the polldesc relationship.
 */
int GMPS_SocketUnregister(WXSocket sock) {
    if (sock == INVALID_SOCKET_FD) return FALSE;

    return pdDetach(sock);
}

/**
 * Await network socket conditions based on the WXNRC_READ/WRITE_REQUIRED
 * flags.  Handles synchronous (non-fiber) and asynchronous (fiber) context.
 */
uint32_t GMPS_SocketWait(WXSocket sock, uint32_t flags) {
    uint32_t events = 0, ready, result = 0;
    int rc;

    if (sock == INVALID_SOCKET_FD) return 0;

    /* No associated fiber, standard synchronous wait condition */
    if (!GMPS_OnFiber()) {
        rc = WXSocket_Wait(sock, (int) flags, NULL);
        return (rc < 0) ? 0 : ((uint32_t) rc);
    }

    /* Use the fiber/netpoll asynchronous wait pattern */
    if ((flags & WXNRC_READ_REQUIRED) != 0) events |= GMPS_EVT_IN;
    if ((flags & WXNRC_WRITE_REQUIRED) != 0) events |= GMPS_EVT_OUT;
    ready = GMPS_YieldSocket(sock, events);

    /* Handle fiber conflict as a wait failure (error either way) */
    if ((ready == 0) || ((ready & GMPS_EVT_BUSY) != 0)) return 0;

    /* Translate back the conditions, errors are marked as readable */
    if ((ready & GMPS_EVT_IN) != 0) result |= WXNRC_READ_REQUIRED;
    if ((ready & GMPS_EVT_OUT) != 0) result |= WXNRC_WRITE_REQUIRED;
    if (result == 0) result = WXNRC_READ_REQUIRED;

    return result;
}

/**
 * Detach a socket from the scheduler (if applicable) when registered by the
 * previous method.
 */
void GMPS_SocketRelease(WXSocket sock) {
    if (sock == INVALID_SOCKET_FD) return;

    /* Note this is valid off a fiber, pool cleanup runs on plain threads */
    (void) pdDetach(sock);
}

/**
 * Poll for network events from an external thread and schedule any
 * fibers that are ready.  Handles processor/thread wake to run them.
 */
int GMPS_NetPoll(int32_t timeout) {
    GMPS_FiberQueue netList;
    GMPS_Fiber *fbr;
    int cnt;

    cnt = netpoll(timeout, &netList);
    if (cnt <= 0) return 0;

    /* Push all ready fibers onto the global run queue */
    (void) WXThread_MutexLock(&(scheduler.lock));
    while (!fiberQueueIsEmpty(&netList)) {
        fbr = fiberQueuePop(&netList);
        fiberQueuePush(&(scheduler.runQ), fbr);
    }
    (void) WXThread_MutexUnlock(&(scheduler.lock));

    /* Always wake, low cost if invalid but avoids lost wakeup */
    wakeProc();

    return cnt;
}

/**
 * Enter syscall state before making a blocking system call.  Detaches the
 * processor from this thread so other threads can use it to run fibers.
 * The fiber remains associated with the thread through the syscall.
 */
void GMPS_EnterSyscall(void) {
    GMPS_Thread *thr = _tlsThread;
    GMPS_Processor *proc;
    GMPS_Fiber *fbr;

    /* Do nothing if a thread, scheduling fiber or not on processor */
    if (thr == NULL) return;
    proc = thr->currProcessor;
    fbr = thr->currFiber;
    if ((fbr == NULL) || (fbr == thr->g0)) return;
    if (proc == NULL) return;

    /* Mark fiber as in syscall */
    atomic_store(&(fbr->status), SFBR_SYSCALL);

    /* Detach processor from thread, save for fast-path exit */
    atomic_store(&(proc->thread), NULL);
    thr->currProcessor = NULL;
    thr->syscallProc = proc;

    /* Hand off the processor to another thread if there's work */
    handoff(proc);
}

/* Park callback for syscall exit, queue fiber on g0 to avoid stack conflict */
static int syscallParkFn(GMPS_Fiber *fbr, void *arg) {
    atomic_store(&(fbr->status), SFBR_RUNNABLE);
    globRunQPut(fbr);

    /* Wake a processor if possible to run the queued fiber */
    wakeProc();

    return TRUE;
}

/**
 * Exit syscall state after a blocking system call returns.  Attempts to
 * reacquire a processor to continue running.
 */
void GMPS_ExitSyscall(void) {
    GMPS_Thread *thr = _tlsThread;
    GMPS_Processor *proc;
    GMPS_Fiber *fbr;
    int canReuse;

    /* Do nothing if a thread, scheduling fiber or not in syscall state */
    if (thr == NULL) return;
    fbr = thr->currFiber;
    if ((fbr == NULL) || (fbr == thr->g0)) return;
    if (atomic_load(&(fbr->status)) != SFBR_SYSCALL) return;

    /* Fast path: try to reacquire the same processor */
    proc = thr->syscallProc;
    thr->syscallProc = NULL;
    if (proc != NULL) {
        /* CAS could leave on idle list, pull from idle list under lock */
        (void) WXThread_MutexLock(&(scheduler.lock));
        canReuse = idleProcRemove(proc);
        (void) WXThread_MutexUnlock(&(scheduler.lock));
        if (canReuse) {
            /* Got it back, continue running */
            acquireProc(thr, proc);
            atomic_store(&(fbr->status), SFBR_RUNNING);
            return;
        }
    }

    /* Slow path: try to get any idle processor */
    (void) WXThread_MutexLock(&(scheduler.lock));
    proc = idleProcGet();
    (void) WXThread_MutexUnlock(&(scheduler.lock));
    if (proc != NULL) {
        acquireProc(thr, proc);
        atomic_store(&(fbr->status), SFBR_RUNNING);
        return;
    }

    /* No processor, queue fiber and park through yield (non-corrupted stack) */
    yieldFiber(fbr, syscallParkFn, NULL);
}

/********** Fiber-local storage functions **********/

/**
 * Allocate a fiber-local storage key in the global context, for storing
 * values within a fiber instance.  Provide a non-NULL destructor for value
 * cleanup on fiber exit.  Returns GMPS_FLS_INVALID_KEY on failure.
 */
GMPS_FlsKey GMPS_FlsKeyCreate(GMPS_FlsDestructor destrFn) {
    uint32_t key;

    (void) WXThread_MutexLock(&(flsRegistry.lock));

    key = atomic_load(&(flsRegistry.keyCount));
    if (key >= GMPS_FLS_MAX_KEYS) {
        (void) WXThread_MutexUnlock(&(flsRegistry.lock));
        return GMPS_FLS_INVALID_KEY;
    }

    flsRegistry.destructors[key] = destrFn;
    atomic_store(&(flsRegistry.keyCount), key + 1);

    (void) WXThread_MutexUnlock(&(flsRegistry.lock));

    return key;
}

/**
 * Set a value in the current fiber local storage for the specified key.  Will
 * overwrite existing value without cleanup.
 */
int GMPS_FlsSet(GMPS_FlsKey key, void *value) {
    GMPS_Thread *thr = _tlsThread;
    GMPS_Fiber *fbr;

    if (thr == NULL) return FALSE;
    fbr = thr->currFiber;
    if (fbr == NULL) return FALSE;
    if (key >= atomic_load(&(flsRegistry.keyCount))) return FALSE;

    fbr->flsData[key] = value;
    return TRUE;
}

/**
 * Get the value from the current fiber local storage for the specified key.
 */
void *GMPS_FlsGet(GMPS_FlsKey key) {
    GMPS_Thread *thr = _tlsThread;
    GMPS_Fiber *fbr;

    if (thr == NULL) return NULL;
    fbr = thr->currFiber;
    if (fbr == NULL) return NULL;
    if (key >= atomic_load(&(flsRegistry.keyCount))) return NULL;

    return fbr->flsData[key];
}

/**
 * Create a channel for inter-fiber communication.  Capacity of zero creates
 * an unbuffered (synchronous) channel, otherwise a buffered channel with the
 * given capacity.  Returns NULL on allocation failure.
 */
GMPS_Channel *GMPS_ChannelCreate(uint32_t capacity) {
    GMPS_Channel *ch = (GMPS_Channel *) WXCalloc(sizeof(GMPS_Channel));
    if (ch == NULL) return NULL;

    if (WXThread_MutexInit(&(ch->lock), FALSE) != WXTRC_OK) {
        WXFree(ch);
        return NULL;
    }

    /* Allocate an asynchronous buffer if requested */
    if (capacity > 0) {
        ch->buff = (void **) WXCalloc(capacity * sizeof(void *));
        if (ch->buff == NULL) {
            (void) WXThread_MutexDestroy(&(ch->lock));
            WXFree(ch);
            return NULL;
        }
    }

    ch->capacity = capacity;
    ch->count = 0;
    ch->sendIdx = ch->recvIdx = 0;
    waiterQueueInit(&(ch->sendQ));
    waiterQueueInit(&(ch->recvQ));
    ch->closed = FALSE;

    return ch;
}

/**
 * Send a value on the specified channel.  Blocks the calling fiber until a
 * receiver is available (unbuffered) or a buffer slot is available (buffered).
 * Returns TRUE on success, FALSE if the channel is closed.
 */
int GMPS_ChannelSend(GMPS_Channel *ch, void *val) {
    GMPS_Thread *thr = _tlsThread;
    GMPS_Fiber *fbr = thr->currFiber;
    GMPS_Waiter *recv, waiter;
    ChannelParkCtx ctx;

    (void) WXThread_MutexLock(&(ch->lock));

    /* Closed channel, no sending allowed */
    if (ch->closed) {
        (void) WXThread_MutexUnlock(&(ch->lock));
        return FALSE;
    }

    /* If we have a waiting receiver, pass along the value */
    recv = waiterQueuePop(&(ch->recvQ));
    if (recv != NULL) {
        if (recv->valRef != NULL) *(recv->valRef) = val;
        recv->success = TRUE;
        GMPS_Fiber *recvFbr = recv->fiber;
        (void) WXThread_MutexUnlock(&(ch->lock));
        chanWakeFiber(recvFbr);
        return TRUE;
    }

    /* If there is space in the buffer, enqueue it */
    if ((ch->buff != NULL) && (ch->count < ch->capacity)) {
        ch->buff[ch->sendIdx % ch->capacity] = val;
        ch->sendIdx++;
        ch->count++;
        (void) WXThread_MutexUnlock(&(ch->lock));
        return TRUE;
    }

    /* Alas, we need to wait for somewhere to put the message */
    waiter.fiber = fbr;
    waiter.valRef = &val;
    waiter.success = FALSE;
    waiter.nextWaiter = NULL;
    ctx.ch = ch;
    ctx.waiter = &waiter;

    /* Yield with lock held, park callback enqueues and unlocks channel */
    yieldFiber(fbr, chanSendParkFn, &ctx);
    return waiter.success;
}

/**
 * Receive a value from the channel.  Blocks the calling fiber until a sender
 * provides a message (unbuffered) or a buffered value is ready.  On success
 * stores the value in valRef and returns TRUE.  Returns FALSE if the channel
 * is closed and empty (valRef is set to NULL).
 */
int GMPS_ChannelRecv(GMPS_Channel *ch, void **valRef) {
    GMPS_Thread *thr = _tlsThread;
    GMPS_Fiber *fbr = thr->currFiber;
    GMPS_Waiter *send, waiter;
    ChannelParkCtx ctx;

    (void) WXThread_MutexLock(&(ch->lock));

    /* Handle waiting sender case (could be waiting on full buffer) */
    send = waiterQueuePop(&(ch->sendQ));
    if (send != NULL) {
        if ((ch->buff != NULL) && (ch->count > 0)) {
            /* Buffered data, pull value and push waiting sender into buff */
            if (valRef != NULL) *valRef = ch->buff[ch->recvIdx % ch->capacity];
            ch->recvIdx++;
            ch->buff[ch->sendIdx % ch->capacity] = *(send->valRef);
            ch->sendIdx++;
        } else {
            /* Unbuffered, take directly from sender */
            if (valRef != NULL) *valRef = *(send->valRef);
        }
        send->success = TRUE;
        GMPS_Fiber *sendFbr = send->fiber;
        (void) WXThread_MutexUnlock(&(ch->lock));
        chanWakeFiber(sendFbr);
        return TRUE;
    }

    /* Buffered values await, take the oldest */
    if ((ch->buff != NULL) && (ch->count > 0)) {
        if (valRef != NULL) *valRef = ch->buff[ch->recvIdx % ch->capacity];
        ch->recvIdx++;
        ch->count--;
        (void) WXThread_MutexUnlock(&(ch->lock));
        return TRUE;
    }

    /* If channel closed, there are no more values */
    if (ch->closed) {
        (void) WXThread_MutexUnlock(&(ch->lock));
        if (valRef != NULL) *valRef = NULL;
        return FALSE;
    }

    /* Alas, we need to wait for someone to reach out and touch us */
    waiter.fiber = fbr;
    waiter.valRef = valRef;
    waiter.success = FALSE;
    waiter.nextWaiter = NULL;
    ctx.ch = ch;
    ctx.waiter = &waiter;

    /* Yield with lock held, park callback enqueues and unlocks channel */
    yieldFiber(fbr, chanRecvParkFn, &ctx);
    return waiter.success;
}

/**
 * Close the channel.  Wakes all blocked senders (returning FALSE) and all
 * blocked receivers (returning FALSE with valRef set to NULL).  Subsequent
 * sends return FALSE.  Receives on a closed channel still drain any buffered
 * values before returning FALSE.
 */
void GMPS_ChannelClose(GMPS_Channel *ch) {
    GMPS_Waiter *w;

    (void) WXThread_MutexLock(&(ch->lock));
    ch->closed = TRUE;

    /* Wake all blocked receivers with failure */
    while ((w = waiterQueuePop(&(ch->recvQ))) != NULL) {
        if (w->valRef != NULL) *(w->valRef) = NULL;
        w->success = FALSE;
        chanWakeFiber(w->fiber);
    }

    /* Wake all blocked senders with failure */
    while ((w = waiterQueuePop(&(ch->sendQ))) != NULL) {
        w->success = FALSE;
        chanWakeFiber(w->fiber);
    }

    (void) WXThread_MutexUnlock(&(ch->lock));
}

/**
 * Destroy a channel and free all associated resources.  The channel must not
 * have any fibers blocked on it when destroyed.
 */
void GMPS_ChannelDestroy(GMPS_Channel *ch) {
    if (ch == NULL) return;
    (void) WXThread_MutexDestroy(&(ch->lock));
    if (ch->buff != NULL) WXFree(ch->buff);
    WXFree(ch);
}
