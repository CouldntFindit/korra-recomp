/* wait_objects.c - Windows wait-object semantics on the Android host.
 *
 * Extracted from kernel32_android.c (Stage 0, 2026-11-27) so the same state
 * machine can be driven by the selftest (wait_selftest.c) and by the guest
 * shims. The shims keep every probe line and the stdcall ABI; this file owns
 * the table and the decisions.
 *
 * Measured engine use (docs/FINDINGS.md 2026-11-27, Step 0): 24 semaphores
 * created per boot, all init=0/max=1; 120 probed waits split 91 sem / 29
 * event / 0 mutex; 60 releases all n=1; 60 SetEvent all events. The semaphore
 * count therefore matters on the hot path (the pool pump releases a slot's
 * posted semaphore and waits on its done semaphore), while mutex ownership is
 * unexercised and stays as it was.
 *
 * Stage 0 is poll-based by design. A waiter checks and consumes under
 * g_obj_lock, then sleeps through the caller's callback and re-resolves the
 * handle; a closed handle's slot can be recycled by ka_obj_new, so no pointer
 * captured before a sleep is ever used to consume.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <sys/system_properties.h>
#include <time.h>

#include "host_android.h"
#include "wait_objects.h"

static ka_obj g_obj[KA_OBJ_MAX];
static pthread_mutex_t g_obj_lock = PTHREAD_MUTEX_INITIALIZER;

/* ---- Stage 1 wake channel ---------------------------------------------- *
 * One condvar per object slot, always used with g_obj_lock. The state
 * (signaled/count) carries the signal; the condvar only removes the poll. A
 * signal issued under g_obj_lock cannot be lost: a waiter that re-tested and
 * decided to block holds g_obj_lock continuously into pthread_cond_wait, so
 * the signaler cannot interleave between the test and the block.
 *
 * `gen` invalidates a waiter when its slot is closed or recycled: the waiter
 * wakes, sees a different generation, and returns FAILED without consuming or
 * decrementing the new object's waiter count. */
typedef struct {
    pthread_cond_t cv;
    int      inited;
    unsigned waiters;
    unsigned gen;
    uint64_t sig_ns;     /* last signal, for the worst set->wake number */
} ka_wq_slot;
static ka_wq_slot g_wq[KA_OBJ_MAX];

static uint64_t q_mono_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* Caller holds g_obj_lock. */
static void wq_init_locked(unsigned i) {
    pthread_condattr_t a;
    if (g_wq[i].inited) return;
    pthread_condattr_init(&a);
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
    pthread_cond_init(&g_wq[i].cv, &a);
    pthread_condattr_destroy(&a);
    g_wq[i].inited = 1;
}

/* Cumulative queue counters, printed once a second by ka_waitq_report(). */
static unsigned q_waits, q_wakes, q_spurious, q_timeouts, q_fail;
static unsigned q_peak;
static uint64_t q_wake_max;
static uint64_t q_last_report;

int ka_waitq_on(void) {
    static int on = -1;
    if (on < 0) {
        char v[PROP_VALUE_MAX] = {0};
        __system_property_get("debug.korra.waitq", v);
        on = (v[0] == '1') ? 1 : 0;
        ka_log("[waitq] mode=%s (debug.korra.waitq=%d)",
               on ? "queue" : "1ms poll", on);
    }
    return on;
}

void ka_waitq_report(void) {
    uint64_t now = q_mono_ns();
    if (q_last_report && now - q_last_report < 1000000000ull) return;
    if (!q_last_report) { q_last_report = now; return; }
    q_last_report = now;
    ka_log("[waitq] waits=%u woke=%u spurious=%u timeouts=%u fail=%u peak=%u "
           "wake_max=%lluus", q_waits, q_wakes, q_spurious, q_timeouts, q_fail,
           q_peak, (unsigned long long)(q_wake_max / 1000ull));
}

/* Caller holds g_obj_lock. */
static ka_obj *obj_at(uint32_t h) {
    uint32_t i = h - 1;
    if (h == 0 || i >= KA_OBJ_MAX || !g_obj[i].used) return NULL;
    return &g_obj[i];
}

/* Caller holds g_obj_lock. */
static uint32_t obj_create_locked(int kind, int manual, int initial) {
    uint32_t i;
    for (i = 0; i < KA_OBJ_MAX; i++) {
        if (!g_obj[i].used) {
            /* Every field, including `owned`: a recycled slot must not keep
             * the previous object's ownership bit (M3, 2026-11-21). */
            g_obj[i].used = 1;
            g_obj[i].kind = kind;
            g_obj[i].manual = manual;
            g_obj[i].signaled = initial;
            g_obj[i].count = initial;
            g_obj[i].maxcount = 0;
            g_obj[i].owned = 0;
            wq_init_locked(i);
            g_wq[i].waiters = 0;
            g_wq[i].gen++;
            g_wq[i].sig_ns = 0;
            return i + 1;
        }
    }
    return 0;
}

uint32_t ka_obj_new(int kind, int manual, int initial) {
    uint32_t h;
    pthread_mutex_lock(&g_obj_lock);
    h = obj_create_locked(kind, manual, initial);
    pthread_mutex_unlock(&g_obj_lock);
    return h;
}

uint32_t ka_obj_new_sem(int initial, int maxcount) {
    uint32_t h;
    pthread_mutex_lock(&g_obj_lock);
    h = obj_create_locked(KA_OBJ_SEM, 0, initial != 0);
    if (h) {
        /* A semaphore's signal is its count, never a separate bit. */
        g_obj[h - 1].count = initial;
        g_obj[h - 1].maxcount = maxcount;
        g_obj[h - 1].signaled = initial > 0;
    }
    pthread_mutex_unlock(&g_obj_lock);
    return h;
}

int ka_obj_snapshot(uint32_t h, ka_obj *out, int *idx) {
    ka_obj *o;
    int found = 0;
    pthread_mutex_lock(&g_obj_lock);
    o = obj_at(h);
    if (o) {
        *out = *o;
        if (idx) *idx = (int)(o - g_obj);
        found = 1;
    }
    pthread_mutex_unlock(&g_obj_lock);
    return found;
}

int ka_obj_close(uint32_t h) {
    ka_obj *o;
    pthread_mutex_lock(&g_obj_lock);
    o = obj_at(h);
    if (o) {
        unsigned i = (unsigned)(o - g_obj);
        o->used = 0;
        o->owned = 0;
        /* Teardown wake: every waiter on the old object returns FAILED. The
         * generation bump keeps a waiter from touching a recycled slot's
         * waiter count. */
        g_wq[i].gen++;
        g_wq[i].waiters = 0;
        if (g_wq[i].inited) pthread_cond_broadcast(&g_wq[i].cv);
    }
    pthread_mutex_unlock(&g_obj_lock);
    return o != NULL;
}

int ka_obj_set(uint32_t h) {
    ka_obj *o;
    int ok = 0;
    pthread_mutex_lock(&g_obj_lock);
    o = obj_at(h);
    /* One bit, no accumulation: a second SetEvent while an auto-reset event is
     * already signaled is a no-op, exactly like ResetEvent before the next
     * wait. A non-event handle is not settable (Windows answers FALSE). */
    if (o && o->kind == KA_OBJ_EVENT) {
        unsigned i = (unsigned)(o - g_obj);
        int was = o->signaled;
        o->signaled = 1;
        if (g_wq[i].inited) {
            if (o->manual) {
                /* The only broadcast object class. */
                g_wq[i].sig_ns = q_mono_ns();
                pthread_cond_broadcast(&g_wq[i].cv);
            } else if (!was && g_wq[i].waiters) {
                /* Auto-reset: one set enables exactly one wait, never a
                 * counting semaphore; a set that changes nothing wakes no
                 * one (the state is already there for the next wait). */
                g_wq[i].sig_ns = q_mono_ns();
                pthread_cond_signal(&g_wq[i].cv);
            }
        }
        ok = 1;
    }
    pthread_mutex_unlock(&g_obj_lock);
    return ok;
}

int ka_obj_reset(uint32_t h) {
    ka_obj *o;
    int ok = 0;
    pthread_mutex_lock(&g_obj_lock);
    o = obj_at(h);
    if (o && o->kind == KA_OBJ_EVENT) {
        o->signaled = 0;
        ok = 1;
    }
    pthread_mutex_unlock(&g_obj_lock);
    return ok;
}

int ka_obj_release_sem(uint32_t h, uint32_t count, uint32_t *previous) {
    ka_obj *o;
    int ok = 0;
    pthread_mutex_lock(&g_obj_lock);
    o = obj_at(h);
    if (!o) {
        ka_last_error_set(KA_ERROR_INVALID_HANDLE);
    } else if (o->kind != KA_OBJ_SEM) {
        ka_last_error_set(KA_ERROR_INVALID_HANDLE);
    } else if ((int32_t)count < 0) {
        ka_last_error_set(KA_ERROR_INVALID_PARAMETER);
    } else if ((int64_t)o->count + (int64_t)(int32_t)count > (int64_t)o->maxcount) {
        /* Windows: no state change, ERROR_TOO_MANY_POSTS 298, and
         * lpPreviousCount is untouched because the call failed. */
        ka_last_error_set(KA_ERROR_TOO_MANY_POSTS);
    } else {
        if (previous) *previous = (uint32_t)o->count;
        o->count += (int)count;
        o->signaled = o->count > 0;
        /* Wake one waiter per available count, never more: a release of 3
         * with 2 waiters wakes both and leaves count 1. */
        {
            unsigned i = (unsigned)(o - g_obj);
            unsigned wake = (unsigned)o->count < g_wq[i].waiters
                          ? (unsigned)o->count : g_wq[i].waiters;
            if (wake && g_wq[i].inited) {
                unsigned k;
                g_wq[i].sig_ns = q_mono_ns();
                for (k = 0; k < wake; k++)
                    pthread_cond_signal(&g_wq[i].cv);
            }
        }
        ok = 1;
    }
    pthread_mutex_unlock(&g_obj_lock);
    return ok;
}

/* Caller holds g_obj_lock. Returns 1 and consumes one signal when the object
 * is ready for this wait.
 *
 * Semaphores count: every successful wait takes exactly one from `count` and
 * the signal is derived from the remainder. The old host consumed the signal
 * bit and left the count, so a release of two with one waiter behaved like an
 * event and a second wait on a count of two timed out (S5 in the selftest).
 * The engine's pool pump releases a slot's posted semaphore and waits on its
 * done semaphore, so this is the hot path, not a corner case. */
static int consume_ready(ka_obj *o) {
    if (!o->signaled) return 0;
    if (o->kind == KA_OBJ_SEM) {
        if (o->count <= 0) {          /* defensively: signal without a count */
            o->signaled = 0;
            return 0;
        }
        o->count--;
        o->signaled = o->count > 0;
        return 1;
    }
    /* Mutex ownership is unexercised (Step 0: 0 mutex waits) and stays the
     * behaviour it had: a wait consumes the signal, ReleaseMutex does not
     * restore it. Do not build ownership/recursion here without a call site. */
    if (!o->manual) o->signaled = 0;
    return 1;
}

ka_wait_result ka_obj_wait_ex(uint32_t h, uint32_t ms, ka_wait_sleep_fn sleep,
                              ka_wait_poll_fn poll, void *poll_ctx) {
    ka_wait_result r;
    uint32_t waited = 0;
    r.result = KA_WAIT_TIMEOUT;
    r.polls = 0;
    r.consumed = 0;
    if (!sleep) { r.result = KA_WAIT_FAILED; return r; }
    for (;;) {
        ka_obj *o;
        int found, ready = 0;
        pthread_mutex_lock(&g_obj_lock);
        o = obj_at(h);
        found = o != NULL;
        if (found) ready = consume_ready(o);
        pthread_mutex_unlock(&g_obj_lock);
        if (!found) {
            /* Closed or recycled while we polled. The shim answers 258 for a
             * handle it can no longer resolve, as it did before. */
            r.result = KA_WAIT_FAILED;
            r.polls = waited;
            return r;
        }
        if (ready) {
            r.result = KA_WAIT_OBJECT_0;
            r.consumed = 1;
            r.polls = waited;
            return r;
        }
        /* ms == 0 is a state poll: the check above already ran, so answer
         * WAIT_TIMEOUT without sleeping. */
        if (ms != KA_WAIT_INFINITE && waited >= ms) {
            r.result = KA_WAIT_TIMEOUT;
            r.polls = waited;
            return r;
        }
        sleep(1);
        waited++;
        if (poll) poll(waited, poll_ctx);
    }
}

/* ---- event-driven wait (Stage 1 queue) --------------------------------- */

ka_wait_result ka_obj_wait_ev(uint32_t h, uint32_t ms,
                              const ka_wait_qhooks *hooks,
                              ka_wait_poll_fn poll, void *poll_ctx) {
    ka_wait_result r;
    ka_obj *o;
    unsigned idx = 0, gen = 0, slices = 0;
    uint64_t t0, deadline = 0, gate_t0 = 0;
    int gate = 0, hook_done = 0, woke = 0;

    r.result = KA_WAIT_TIMEOUT;
    r.polls = 0;
    r.consumed = 0;
    t0 = q_mono_ns();
    if (ms != KA_WAIT_INFINITE) deadline = t0 + (uint64_t)ms * 1000000ull;

    /* First test while the caller still holds the machine lock: a ready
     * object costs no lock hand-over at all. */
    pthread_mutex_lock(&g_obj_lock);
    o = obj_at(h);
    if (!o) {
        pthread_mutex_unlock(&g_obj_lock);
        r.result = KA_WAIT_FAILED;
        q_fail++;
        return r;
    }
    if (consume_ready(o)) {
        pthread_mutex_unlock(&g_obj_lock);
        r.result = KA_WAIT_OBJECT_0;
        r.consumed = 1;
        q_waits++;
        return r;
    }
    idx = (unsigned)(o - g_obj);
    gen = g_wq[idx].gen;
    wq_init_locked(idx);
    g_wq[idx].waiters++;
    if (g_wq[idx].waiters > q_peak) q_peak = g_wq[idx].waiters;
    pthread_mutex_unlock(&g_obj_lock);

    /* Lock order (plan 5.2): the object lock is not held while the machine
     * lock is released or re-taken, and the machine lock is not held while
     * blocked. The gate is released once for the whole wait. */
    if (hooks && hooks->gate_unlock) {
        gate = 1;
        gate_t0 = q_mono_ns();
        hooks->gate_unlock();
    }
    if (hooks && hooks->pre_block && !hook_done) {
        hook_done = 1;
        hooks->pre_block(h);   /* no lock held: Q1 lands a SetEvent here */
    }

    for (;;) {
        int rc;
        uint64_t now, target;
        struct timespec ts;

        pthread_mutex_lock(&g_obj_lock);
        if (g_wq[idx].gen != gen) {
            pthread_mutex_unlock(&g_obj_lock);
            r.result = KA_WAIT_FAILED;
            q_fail++;
            goto out;
        }
        o = obj_at(h);
        if (!o) {
            g_wq[idx].waiters--;
            pthread_mutex_unlock(&g_obj_lock);
            r.result = KA_WAIT_FAILED;
            q_fail++;
            goto out;
        }
        /* Re-test under the object lock immediately before blocking (and on
         * every wake). The state carries the signal, so a set that landed in
         * any window is consumed here instead of being lost. */
        if (consume_ready(o)) {
            g_wq[idx].waiters--;
            pthread_mutex_unlock(&g_obj_lock);
            r.result = KA_WAIT_OBJECT_0;
            r.consumed = 1;
            q_waits++;
            goto out;
        }
        now = q_mono_ns();
        if (deadline && now >= deadline) {
            g_wq[idx].waiters--;
            pthread_mutex_unlock(&g_obj_lock);
            r.result = KA_WAIT_TIMEOUT;
            q_timeouts++;
            goto out;
        }
        if (woke) {
            /* A condvar wake that found neither a signal nor a timeout: the
             * count was taken by a fast-path waiter. Count it; never treat it
             * as a signal. */
            q_spurious++;
            woke = 0;
        }
        /* INFINITE is a 1 s slice loop, not a poll: the shim's 2000 ms
         * main-thread probe keeps its trigger, and the re-test above makes a
         * slice boundary harmless. */
        target = now + 1000000000ull;
        if (deadline && deadline < target) target = deadline;
        ts.tv_sec = (time_t)(target / 1000000000ull);
        ts.tv_nsec = (long)(target % 1000000000ull);
        rc = pthread_cond_timedwait(&g_wq[idx].cv, &g_obj_lock, &ts);
        pthread_mutex_unlock(&g_obj_lock);

        if (rc == 0) {
            uint64_t lat = q_mono_ns();
            q_wakes++;
            if (g_wq[idx].sig_ns && lat > g_wq[idx].sig_ns) {
                lat -= g_wq[idx].sig_ns;
                if (lat > q_wake_max) q_wake_max = lat;
            }
            woke = 1;
        } else if (rc != ETIMEDOUT) {
            /* EINVAL etc. must not spin; the re-test and deadline decide. */
            struct timespec y = { 0, 1000000L };
            nanosleep(&y, NULL);
        }
        now = q_mono_ns();
        if (rc == ETIMEDOUT) {
            unsigned whole = (unsigned)((now - t0) / 1000000000ull);
            if (whole > slices) {
                slices = whole;
                r.polls = slices;
                if (poll) poll(slices * 1000u, poll_ctx);
            }
        }
    }

out:
    if (gate) {
        if (hooks && hooks->gate_relock) hooks->gate_relock();
    }
    ka_waitq_report();
    return r;
}

ka_wait_result ka_obj_wait(uint32_t h, uint32_t ms, ka_wait_sleep_fn sleep) {
    if (ka_waitq_on()) return ka_obj_wait_ev(h, ms, NULL, NULL, NULL);
    return ka_obj_wait_ex(h, ms, sleep, NULL, NULL);
}

ka_wait_result ka_obj_wait_multi(const uint32_t *handles, uint32_t count,
                                 int wait_all, uint32_t ms,
                                 ka_wait_sleep_fn sleep) {
    ka_wait_result r;
    uint32_t waited = 0;
    r.result = KA_WAIT_TIMEOUT;
    r.polls = 0;
    r.consumed = 0;
    if (!sleep) { r.result = KA_WAIT_FAILED; return r; }
    if (count == 0) {
        ka_last_error_set(KA_ERROR_INVALID_PARAMETER);
        r.result = KA_WAIT_FAILED;
        return r;
    }
    for (;;) {
        uint32_t i;
        int ready = 0, first = -1;
        pthread_mutex_lock(&g_obj_lock);
        for (i = 0; i < count; i++) {
            ka_obj *o = obj_at(handles[i]);
            if (o && o->signaled) {
                if (!wait_all) { first = (int)i; break; }
                ready++;
            }
        }
        if (!wait_all && first >= 0) {
            /* Consume only the object that is returned. */
            consume_ready(obj_at(handles[first]));
            pthread_mutex_unlock(&g_obj_lock);
            r.result = KA_WAIT_OBJECT_0 + (uint32_t)first;
            r.consumed = 1;
            r.polls = waited;
            return r;
        }
        if (wait_all && ready == (int)count) {
            /* Check-then-consume in one critical section: a signaled object
             * is never consumed by a wait-all that does not return. */
            for (i = 0; i < count; i++) consume_ready(obj_at(handles[i]));
            pthread_mutex_unlock(&g_obj_lock);
            r.result = KA_WAIT_OBJECT_0;
            r.consumed = 1;
            r.polls = waited;
            return r;
        }
        pthread_mutex_unlock(&g_obj_lock);
        if (ms != KA_WAIT_INFINITE && waited >= ms) {
            r.result = KA_WAIT_TIMEOUT;
            r.polls = waited;
            return r;
        }
        sleep(1);
        waited++;
    }
}

/* Integrity check (M3, 2026-11-21). g_obj[9]'s fields at +4..+16 are found
 * overwritten with host-pointer halves during the render burst, which turns a
 * worker's blocking wait into a 730k/s spin and freezes the frame loop. The
 * wait that first notices it belongs to a different thread than the writer, so
 * the ring of recent imports has to be captured as soon as the table goes bad:
 * this runs from every import dispatch, covering the 256 entries in 32
 * imports. Diagnostics only; a read-only probe, so it takes no lock. */
void ka_obj_check(void) {
    static unsigned rot;
    static int bad;
    unsigned k;
    if (bad) return;
    for (k = 0; k < 8; k++) {
        unsigned i = (rot + k) & (KA_OBJ_MAX - 1);
        ka_obj *e = &g_obj[i];
        if (e->used && (e->kind < KA_OBJ_EVENT || e->kind > KA_OBJ_SEM)) {
            bad = 1;
            ka_log("obj: entry %u corrupt: %d %d %d %d %d %d %d (fs=%08X f=0x%08X)", i,
                   e->used, e->kind, e->manual, e->signaled, e->count,
                   e->maxcount, e->owned, g_fs_base, g_cur_func);
            ka_ring_dump("imports just before the object table went bad");
            return;
        }
    }
    rot = (rot + 8) & (KA_OBJ_MAX - 1);
}
