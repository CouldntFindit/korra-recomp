/* wait_objects.h - the Android host's kernel wait objects as a state machine.
 *
 * The shims in kernel32_android.c stay the guest-facing ABI (stdcall argument
 * pops, probes, thread/file fallbacks); everything that is a *decision* about
 * an object's state lives here. The shipping path keeps the Stage 0 1 ms poll:
 * a waiter re-resolves its handle and checks the object under g_obj_lock once
 * per poll, and the poll is supplied by the caller as a sleep callback. With
 * debug.korra.waitq=1 (diagnostic, default off) the same state machine waits
 * on a per-object condvar instead (ka_obj_wait_ev): signal-one for an
 * auto-reset set, broadcast only for a manual-reset event, min(count,waiters)
 * for a semaphore, and a re-test under the object lock before every block.
 * The recorded 77 s frame was a broadcast waking every waiter of an auto-reset
 * event; the queue's wake rules are written to make that class impossible.
 *
 * Why the sleep is a parameter: the shim's sleep is guest_sleep_ms(), which
 * unwinds the full machine-lock recursion before sleeping and re-enters after
 * it. That is only legal on a guest thread. The selftest runs on host pthreads
 * and passes plain nanosleep, which must never be replaced by guest_sleep_ms.
 * The queue takes explicit gate hooks for the same reason.
 *
 * Locking: every state change (create, close, set, reset, release, and the
 * consume inside a successful wait) happens under g_obj_lock; the lock is
 * never held across a sleep and never held while taking the machine lock.
 * ka_obj_check() stays a lock-free read-only integrity probe (it runs from
 * every import dispatch and must not serialise the machine).
 */
#ifndef KORRA_WAIT_OBJECTS_H
#define KORRA_WAIT_OBJECTS_H

#include <stdint.h>

/* Handle tokens are slot + 1 (1..256); thread ids start above this range. */
#define KA_OBJ_MAX 256

enum { KA_OBJ_EVENT = 1, KA_OBJ_MUTEX = 2, KA_OBJ_SEM = 3 };

/* Field order is load-bearing: the "wait: raw" probe prints these seven ints
 * and ka_obj_check() validates `kind` in place. Do not reorder. */
typedef struct {
    int used, kind, manual, signaled, count, maxcount, owned;
} ka_obj;

/* WAIT_* return values the guest sees (winbase.h). */
#define KA_WAIT_OBJECT_0 0u
#define KA_WAIT_TIMEOUT  258u
#define KA_WAIT_FAILED   0xFFFFFFFFu
#define KA_WAIT_INFINITE 0xFFFFFFFFu

/* ERROR_TOO_MANY_POSTS / ERROR_INVALID_HANDLE / ERROR_INVALID_PARAMETER. */
#define KA_ERROR_TOO_MANY_POSTS      298u
#define KA_ERROR_INVALID_HANDLE      6u
#define KA_ERROR_INVALID_PARAMETER   87u

typedef void (*ka_wait_sleep_fn)(uint32_t ms);
/* Called once per 1 ms sleep, with the count so far (the shim's "a main
 * thread has been waiting 2000 ms" probe). May be NULL. */
typedef void (*ka_wait_poll_fn)(uint32_t polls, void *ctx);

/* The event-driven (Stage 1 queue) wait's host hooks. All may be NULL, which
 * is what the selftest uses: these run on plain host threads that hold no
 * machine lock.
 *
 *   gate_unlock / gate_relock  release and re-enter the full machine-lock
 *                              recursion the way guest_sleep_ms does. The
 *                              queue never holds the object lock while calling
 *                              them (plan 5.2 lock order).
 *   pre_block                  TEST ONLY: called with no lock held after the
 *                              gate is released and before the re-test that
 *                              precedes the block. Q1 uses it to land a
 *                              SetEvent in exactly that window; the re-test
 *                              must consume it (no lost wake).
 */
typedef struct {
    void (*gate_unlock)(void);
    void (*gate_relock)(void);
    void (*pre_block)(uint32_t h);
} ka_wait_qhooks;

typedef struct {
    uint32_t result;   /* KA_WAIT_OBJECT_0, KA_WAIT_TIMEOUT, KA_WAIT_FAILED */
    uint32_t polls;    /* 1 ms sleeps performed */
    int consumed;      /* a signal was consumed by this wait */
} ka_wait_result;

uint32_t ka_obj_new(int kind, int manual, int initial);
uint32_t ka_obj_new_sem(int initial, int maxcount);
/* Locked copy of a handle's record: 1 found (out written), 0 not an object. */
int ka_obj_snapshot(uint32_t h, ka_obj *out, int *idx);
int ka_obj_close(uint32_t h);          /* 1 closed, 0 unknown handle */
int ka_obj_set(uint32_t h);            /* SetEvent: 1 if an event was set */
int ka_obj_reset(uint32_t h);          /* ResetEvent: 1 if an event was reset */
/* ReleaseSemaphore: 1 released (count + n <= maxcount), 0 failed with the
 * Windows last error set (298 over max, 6 wrong kind, 87 bad count). The
 * count is unchanged on failure. */
int ka_obj_release_sem(uint32_t h, uint32_t count, uint32_t *previous);
ka_wait_result ka_obj_wait(uint32_t h, uint32_t ms, ka_wait_sleep_fn sleep);
ka_wait_result ka_obj_wait_ex(uint32_t h, uint32_t ms, ka_wait_sleep_fn sleep,
                              ka_wait_poll_fn poll, void *poll_ctx);
/* Event-driven wait (Stage 1 queue): signal-one per auto-reset set,
 * broadcast only for a manual-reset event, min(count,waiters) per semaphore,
 * a re-test under the object lock immediately before blocking, and INFINITE
 * as a 1 s slice loop so the 2 s main-wait probe keeps its trigger. The state
 * machine and cross-thread wake rules are the same as the poll path; only the
 * waiting mechanism changes. */
ka_wait_result ka_obj_wait_ev(uint32_t h, uint32_t ms,
                              const ka_wait_qhooks *hooks,
                              ka_wait_poll_fn poll, void *poll_ctx);
/* 1 when debug.korra.waitq=1 (the queue is opt-in; shipping stays on the
 * Stage 0 1 ms poll). Cached after the first read. */
int ka_waitq_on(void);
/* At most one cumulative [waitq] line a second, from the wait path. */
void ka_waitq_report(void);
/* wait_all: return only when every object is signaled, then consume one from
 * each. wait_any: return WAIT_OBJECT_0 + the lowest signaled index and
 * consume only that one. */
ka_wait_result ka_obj_wait_multi(const uint32_t *handles, uint32_t count,
                                 int wait_all, uint32_t ms,
                                 ka_wait_sleep_fn sleep);

/* Integrity probe kept for the import dispatch (spine_android.c). */
void ka_obj_check(void);

#endif
