/* spine_android.c - register file, machine lock, dispatch, shims, threads.
 *
 * The lifted guest's register file (g_eax..g_ebp, g_st, g_xmm, ...) is
 * per-host-thread TLS (RECOMP_TLS, Korra-0015): each guest thread runs on one
 * pthread and owns its own copy. The machine lock still serialises guest
 * execution for now: mach_enter() takes a recursive process-wide lock, and
 * mach_leave() releases it. A blocked host call inside a shim (sleep, file
 * read) therefore still blocks the guest, which is what the Windows host does
 * too and what the engine's own single-machine-lock assumption expects.
 *
 * Per-thread state lives in host TLS; the guest-visible TIB is a 4 KiB block
 * inside the guest window, because g_fs_base is a 32-bit VA.
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/system_properties.h>
#include <time.h>

#include "host_android.h"

/* ------------------------------------------------------------ register file */
/* Definitions must carry the same RECOMP_TLS as the extern declarations in
 * recomp_types.h / recomp_simd.h (Korra-0015). */
RECOMP_TLS uint32_t  g_eax, g_ecx, g_edx, g_esp, g_ebx, g_esi, g_edi, g_ebp;
RECOMP_TLS double    g_st[8];
RECOMP_TLS int       g_fp_top;
RECOMP_TLS uint16_t  g_fpu_cw = 0x027F;
RECOMP_TLS uint16_t  g_seg_cs, g_seg_ds, g_seg_es, g_seg_fs, g_seg_gs, g_seg_ss;
RECOMP_TLS uint64_t  g_mm[8];
RECOMP_TLS uint32_t  g_fs_base, g_gs_base;
/* Host-global: the 4 GiB guest window mapping is shared by every thread. */
ptrdiff_t g_mem_base;
RECOMP_TLS uint32_t  g_cur_func;
/* Diagnostic name of the current import. Left non-TLS because recomp_trace.h
 * (not owned by this patch) declares it without RECOMP_TLS and it is unused
 * on Android; it is not guest CPU state. */
const char *g_cur_import;
/* Per-thread ICALL rings: the crash handler runs on the faulting thread. */
RECOMP_TLS uint32_t  g_icall_trace[ICALL_TRACE_SIZE], g_icall_from[ICALL_TRACE_SIZE];
RECOMP_TLS uint32_t  g_icall_trace_idx, g_icall_count;
static uint32_t g_trace_left = 12000;
/* Every so many import dispatches, hand the machine to another guest thread.
 * The engine's spin-waits call InterlockedExchange in a loop that has no
 * instrumented lift back edge, so recomp_yield_hook never fires there. */
/* Atomic: written by the machine holder on import dispatch, read by the
 * watchdog thread and the frame probe on other threads. */
static uint32_t g_import_calls;
/* Read by the frame probe's calls/frame column (frame_probe_android.c). */
uint32_t ka_import_calls(void) { return __atomic_load_n(&g_import_calls, __ATOMIC_RELAXED); }
/* Set from the guest's main thread (ka_spine_note_main); lets the import trace
 * above stay silent for the main thread and log only spawned workers. */
static uint32_t g_main_fs;
/* The guest's main thread as a host pthread, so the watchdog can take a stack
 * sample of it (g_main_pt is set by ka_spine_note_main). */
static pthread_t g_main_pt;
static pid_t g_main_tid;
static int g_wtrace_left = 800;

/* SSE/MMX register file and control word (recomp_simd.h). The lifted code uses
 * them for every movaps/mulps/movd instruction. */
RECOMP_TLS V128      g_xmm[8];
RECOMP_TLS uint32_t  g_mxcsr = 0x1F80u;   /* round-to-nearest, all exceptions masked */

/* An instruction the lifter could not express. Continuing is the worst failure
 * a recompile can have (the state is already wrong), so name it and stop. */
void recomp_unimpl(uint32_t va, const char *what) {
    ka_log("[unimpl] 0x%08X: %s (guest func 0x%08X)", va,
           what ? what : "(no description)", g_cur_func);
    abort();
}

/* --------------------------------------------------------------- the lock */
static pthread_mutex_t g_mach = PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP;

/* The guest register state is TLS (g_* above), so tstate only holds the host
 * bookkeeping a guest thread owns; the old saved eax..mm mirror is gone
 * (Korra-0015). */
typedef struct {
    int      depth, inited;
    uint32_t tls[64];
    uint32_t last_error;
    /* What this guest thread owns, so its death can give it back: the stack's
     * base and size, and the TIB block. Before this, a guest thread cost 4 MiB
     * of the 256 MiB stack region for the life of the process and the process
     * aborted at sixty-five threads (docs/FINDINGS.md 2026-11-22). */
    uint32_t stk_lo, stk_size, tib_va;
} tstate;

static __thread tstate g_ts;

/* A snapshot of this thread's live TLS registers, used only by hle_call_guest()
 * to nest a guest call on the same thread (host -> guest callback while the
 * guest is already running) and restore the outer call's registers afterwards.
 * mach_enter()/mach_leave() no longer save or load the register file: each
 * guest thread's g_* lives in its own TLS for its whole life. */
typedef struct {
    uint32_t eax, ecx, edx, esp, ebx, esi, edi, ebp, fs, cur;
    double   st[8];
    int      fp_top;
    uint16_t fpu_cw;
    uint64_t mm[8];
} regstate;

static void regs_save(regstate *r) {
    r->eax=g_eax; r->ecx=g_ecx; r->edx=g_edx; r->esp=g_esp;
    r->ebx=g_ebx; r->esi=g_esi; r->edi=g_edi; r->ebp=g_ebp;
    r->fs=g_fs_base; r->cur=g_cur_func;
    memcpy(r->st, g_st, sizeof g_st); r->fp_top=g_fp_top; r->fpu_cw=g_fpu_cw;
    memcpy(r->mm, g_mm, sizeof g_mm);
}
static void regs_load(const regstate *r) {
    g_eax=r->eax; g_ecx=r->ecx; g_edx=r->edx; g_esp=r->esp;
    g_ebx=r->ebx; g_esi=r->esi; g_edi=r->edi; g_ebp=r->ebp;
    g_fs_base=r->fs; g_cur_func=r->cur;
    memcpy(g_st, r->st, sizeof g_st); g_fp_top=r->fp_top; g_fpu_cw=r->fpu_cw;
    memcpy(g_mm, r->mm, sizeof g_mm);
}

/* Fresh guest-thread CPU state, directly in this thread's TLS. A guest thread
 * starts with zeroed registers, fpu_cw 0x027F, mxcsr 0x1F80 and its fs: TIB
 * base; this covers the main thread and workers alike (ka_thread_attach). */
static void regs_tls_reset(uint32_t esp, uint32_t tib) {
    g_eax = g_ecx = g_edx = g_ebx = g_esi = g_edi = g_ebp = 0;
    g_esp = esp;
    memset(g_st, 0, sizeof g_st);
    g_fp_top = 0;
    g_fpu_cw = 0x027F;
    g_seg_cs = g_seg_ds = g_seg_es = g_seg_fs = g_seg_gs = g_seg_ss = 0;
    memset(g_mm, 0, sizeof g_mm);
    g_fs_base = tib;
    g_gs_base = 0;
    g_cur_func = 0;
    memset(g_xmm, 0, sizeof g_xmm);
    g_mxcsr = 0x1F80u;
#ifndef RECOMP_X87_WINDOW
    memset(g_st_i64, 0, sizeof g_st_i64);
#endif
    g_flag_k = g_flag_a = g_flag_b = g_flag_cf = 0;
    memset(g_icall_trace, 0, sizeof g_icall_trace);
    memset(g_icall_from, 0, sizeof g_icall_from);
    g_icall_trace_idx = 0;
    g_icall_count = 0;
}

/* Guest TIB: ExceptionList, StackBase, StackLimit, ..., Self. */
uint32_t ka_thread_attach(const char *why) {
    if (!g_ts.inited) {
        uint32_t limit = 0;
        uint32_t esp = ka_stack_new(KA_STACK_DEFAULT, &limit);
        uint32_t tib = ka_guest_alloc(0x1000, 16);
        uint32_t *t;
        if (!esp || !tib) {
            /* Not a host abort: on Windows CreateThread returns NULL and the
             * caller carries on. Say what ran out, then let the caller fail
             * the way it would there. */
            ka_log("thread: cannot create guest stack/TIB (%s) esp=%08X tib=%08X",
                   why ? why : "?", esp, tib);
            if (esp) ka_stack_release(limit, esp + 64u - limit);
            if (tib) ka_guest_free(tib);
            return 0;
        }
        t = (uint32_t *)ka_host(tib);
        t[0x00/4] = 0xFFFFFFFFu;     /* ExceptionList: end of chain */
        t[0x04/4] = esp + 64u;       /* StackBase */
        t[0x08/4] = limit;           /* StackLimit */
        t[0x18/4] = tib;             /* Self */
        regs_tls_reset(esp, tib);
        g_ts.inited = 1;
        g_ts.last_error = 0;
        g_ts.stk_lo = limit;
        g_ts.stk_size = esp + 64u - limit;
        g_ts.tib_va = tib;
        ka_log("thread: attach fs=%08X tib=%08X why=%s", g_fs_base, tib, why ? why : "?");
    }
    return g_fs_base;
}

/* A guest thread's stack and TIB are dead the moment the thread is. Releasing
 * them is what makes thread churn survive a level load: the 256 MiB region has
 * to hold the threads that are alive, not every thread ever created. */
void ka_thread_detach(void) {
    if (!g_ts.inited) return;
    if (g_ts.tib_va) {
        /* The guest heap free list is only touched under the machine lock. */
        mach_enter();
        ka_guest_free(g_ts.tib_va);
        mach_leave();
        g_ts.tib_va = 0;
    }
    if (g_ts.stk_lo && g_ts.stk_size) ka_stack_release(g_ts.stk_lo, g_ts.stk_size);
    g_ts.stk_lo = g_ts.stk_size = 0;
    g_ts.inited = 0;
    g_esp = 0;
    g_fs_base = 0;
}

static volatile uint32_t g_wd_fs, g_wd_depth;
/* The machine holder's pthread, so the stall probe interrupts the thread that
 * is actually spinning instead of the idle main thread (a probe that sampled
 * main reported 20 frames of a blocked waiter and named nothing). */
static volatile uintptr_t g_wd_pt;
static __thread uintptr_t g_my_pt;

void mach_enter(void) {
    /* With the frame probe on, time the acquire when it actually blocks: the
     * render thread waiting behind a worker is the single-machine-lock cost,
     * and "how much of the frame is that" is the question the fix layer hangs
     * on. trylock keeps the uncontended path a single CAS. */
    if (ka_fp_lock_timing()) {
        if (pthread_mutex_trylock(&g_mach) != 0) {
            uint64_t t0 = ka_fp_now();
            pthread_mutex_lock(&g_mach);
            ka_fp_lock_waited(ka_fp_now() - t0);
        }
    } else {
        pthread_mutex_lock(&g_mach);
    }
    if (!g_ts.inited) {
        pthread_mutex_unlock(&g_mach);
        ka_thread_attach("mach_enter");
        pthread_mutex_lock(&g_mach);
    }
    if (g_ts.depth++ == 0) {
        /* Mirror for the stall watchdog (see below): it cannot read this
         * thread's TLS, and a diagnostic read of a word only the machine holder
         * writes is harmless. */
        g_wd_fs = g_fs_base;
        g_wd_depth = g_ts.depth;
        if (!g_my_pt) g_my_pt = (uintptr_t)pthread_self();
        g_wd_pt = g_my_pt;
        /* One line per host thread the first time it gets the machine: with
         * five workers parked in mach_enter and the main thread spinning, this
         * says whether the hand-over never happens (no worker line) or the
         * workers do run and then block somewhere else. */
        {
            static __thread int logged;
            if (!logged) {
                logged = 1;
                ka_log("mach: first acquire fs=%08X", g_fs_base);
            }
        }
    }
}

void mach_leave(void) {
    --g_ts.depth;
    g_wd_depth = g_ts.depth;
    pthread_mutex_unlock(&g_mach);
}

/* The guest's main thread identifies itself once, after its first mach_enter,
 * so the import trace can log only the spawned workers (which are the ones a
 * stuck boot needs to name). */
void ka_spine_note_main(void) {
    g_main_fs = g_fs_base;
    g_main_pt = pthread_self();
    g_main_tid = (pid_t)syscall(SYS_gettid);
}
uint32_t ka_spine_main_fs(void) { return g_main_fs; }

/* ---- stall watchdog -----------------------------------------------------
 * A boot that goes silent is either lifted code that calls no import (so no
 * shim line appears) or a thread parked inside a shim. Nothing in the guest can
 * say which, so a host thread reports the machine holder once a second while
 * the import count does not move: depth 0 means the holder is inside a shim,
 * depth > 0 with a steady func means a lifted loop. Bounded, then silent. */
static void ka_stall_probe_fire(void);

/* Filled by the stack-probe handler (ka_stall_handler) and printed afterwards by
 * the watchdog, so nothing logs from a signal context. */
static void *g_stall_pc[40];
static volatile int g_stall_n;
static volatile uint32_t g_stall_esp, g_stall_func;

static void *watchdog_thread(void *arg) {
    static int n;
    int stalled = 0;
    uint32_t last = 0;
    uint32_t last_bsrz = 0;
    int bsrz_logged = 0;
    (void)arg;
    for (;;) {
        struct timespec ts;
        ts.tv_sec = 1;
        ts.tv_nsec = 0;
        nanosleep(&ts, NULL);
        /* Bounded proof that the guarded zero-source bit scans are reached,
         * and how often: first 20 changes only. */
        {
            uint32_t z = recomp_bsf_zero_hits + recomp_bsr_zero_hits;
            if (z != last_bsrz && bsrz_logged < 20) {
                last_bsrz = z;
                bsrz_logged++;
                ka_log("bsrz: total=%u bsf=%u bsr=%u", z,
                       recomp_bsf_zero_hits, recomp_bsr_zero_hits);
            }
        }
        /* g_cur_func/g_esp/g_backedges are TLS of the machine holder, not this
         * watchdog thread; read only the shared mirrors here. The SIGURG
         * handler runs on the holder and captures its func/esp into
         * g_stall_func/g_stall_esp for the probe line. */
        {
            uint32_t imports_now = __atomic_load_n(&g_import_calls, __ATOMIC_RELAXED);
            if (last == imports_now) {
                stalled++;
                if (n < 40) {
                    n++;
                    ka_log("wd: stalled fs=%08X depth=%u imports=%u",
                           g_wd_fs, g_wd_depth, imports_now);
                }
                /* Two silent seconds with no imports means the machine holder
                 * is parked in host code; its own stack is the only thing that
                 * can name where. Interrupt that thread so it samples itself. */
                if (stalled == 2 || stalled == 6 || stalled == 12)
                    ka_stall_probe_fire();
            } else {
                n = 0;
                stalled = 0;
            }
            last = imports_now;
        }
    }
    return NULL;
}

/* ---- stack sample of a stalled guest thread -------------------------
 * A guest stall inside host code has no guest stack worth walking (the
 * recompiled call pushes only RECOMP_RETADDR), so the machine holder is
 * interrupted with a signal and unwinds its own host stack, which does name
 * the shim or driver call it is parked in. Offsets are relative to the module
 * base: llvm-addr2line -f -C -e libkorra.so on them names the frames.
 *
 * The signal is SIGURG, not SIGUSR1: the app's threads inherit ART's mask,
 * which blocks SIGUSR1 (ART suspends threads for a GC with it) as well as
 * SIGQUIT, SIGPIPE and SIGRTMIN. A SIGUSR1 probe was accepted by
 * pthread_kill, stayed pending forever (procfs SigPnd bit 9) and captured
 * nothing - including when the watchdog signalled itself. Nothing in the
 * process claims SIGURG, so it is delivered. */
#include <signal.h>
#include <unwind.h>
#include <dlfcn.h>

typedef struct { void **pc; int n, max; } ka_bt;
static _Unwind_Reason_Code ka_bt_cb(struct _Unwind_Context *ctx, void *arg) {
    ka_bt *b = (ka_bt *)arg;
    uintptr_t ip = (uintptr_t)_Unwind_GetIP(ctx);
    if (ip && b->n < b->max) b->pc[b->n++] = (void *)ip;
    return b->n < b->max ? _URC_NO_REASON : _URC_END_OF_STACK;
}
static int ka_host_bt(void **pc, int max) {
    ka_bt b;
    b.pc = pc; b.n = 0; b.max = max;
    _Unwind_Backtrace(ka_bt_cb, &b);
    return b.n;
}
static void ka_stall_handler(int sig, siginfo_t *si, void *uc) {
    (void)sig; (void)si; (void)uc;
    /* No logging here: ka_log takes a lock and a FILE, neither is safe from a
     * signal context. Capture the frames and let the watchdog print them. */
    g_stall_n = ka_host_bt(g_stall_pc, 40);
    /* This runs on the target thread, so its TLS g_* is the sampled guest
     * thread's state. A non-guest host thread has inited == 0 and reads 0. */
    if (g_ts.inited) {
        g_stall_esp = g_esp;
        g_stall_func = g_cur_func;
    } else {
        g_stall_esp = 0;
        g_stall_func = 0;
    }
}
/* Does the signal machinery work at all? Kill ourselves and see whether the
 * handler captured a stack; if this is zero the delivery is the problem, not
 * the target thread. */
static int ka_stall_selftest(void) {
    g_stall_n = 0;
    pthread_kill(pthread_self(), SIGURG);
    {
        struct timespec ts = { 0, 20 * 1000 * 1000 };
        nanosleep(&ts, NULL);
    }
    return g_stall_n;
}

/* The signal mask of a thread, from procfs: a pending bit or a blocked bit
 * explains a probe that reports rc=0 and captures nothing. */
static void ka_stall_mask_log(const char *what, pid_t tid) {
    char path[64], buf[512];
    FILE *f;
    snprintf(path, sizeof path, "/proc/self/task/%d/status", (int)tid);
    f = fopen(path, "r");
    if (!f) { ka_log("stall: %s tid=%d status unreadable", what, (int)tid); return; }
    while (fgets(buf, sizeof buf, f)) {
        if (!strncmp(buf, "SigBlk:", 7) || !strncmp(buf, "SigPnd:", 7) ||
            !strncmp(buf, "ShdPnd:", 7))
            ka_log("stall: %s tid=%d %s", what, (int)tid, buf);
    }
    fclose(f);
}

static void ka_stall_probe_fire(void) {
    int r;
    pthread_t target;
    target = g_wd_pt ? (pthread_t)g_wd_pt : g_main_pt;
    if (!target) { ka_log("stall: probe has no thread"); return; }
    ka_log("stall: probe target=%s", g_wd_pt ? "holder" : "main");
    g_stall_n = 0;
    r = pthread_kill(target, SIGURG);
    {
        struct timespec ts = { 0, 20 * 1000 * 1000 };
        nanosleep(&ts, NULL);
    }
    /* Read the guest stack the holder is sitting on, using the holder's own
     * esp captured by the SIGURG handler on that thread (g_esp is TLS, so the
     * watchdog cannot read it directly). The lifted frame tick sub_00867E90
     * pushes ebx/esi/edi and its critical-section argument, so at loop level
     * [esp]=0x00CA2034, [esp+4]=saved edi, [esp+8]=saved esi, [esp+0xC]=saved
     * ebx (iterations still to run), [esp+0x10]=return VA. g_stall_esp is a
     * GUEST VA: the read must go through MEM32 (guest window), never through
     * the number as a host pointer. Doing that once took a signal 11 in the
     * watchdog, addr == esp (see the 2026-11-21 ledger entry). */
    {
        uint32_t esp = g_stall_esp, i;
        if (esp >= 0xC0000000u && esp <= 0xD0000000u) {
            ka_log("stk: esp=%08X [0]=%08X [1]=%08X [2]=%08X [3]=%08X [4]=%08X",
                   esp, MEM32(esp), MEM32(esp + 4), MEM32(esp + 8),
                   MEM32(esp + 12), MEM32(esp + 16));
            if (MEM32(esp) == 0x00CA2034u) {
                ka_log("stk: frame-tick level ebx(left)=%u edi(this)=%08X ret=%08X",
                       MEM32(esp + 12), MEM32(esp + 4), MEM32(esp + 16));
                for (i = 5; i < 13; i++)
                    ka_log("stk: +%02X = %08X", i * 4, MEM32(esp + i * 4));
            }
        } else {
            ka_log("stk: esp=%08X not a guest stack", esp);
        }
    }
    ka_log("stall: probe rc=%d frames=%d esp=%08X func=%08X",
           r, g_stall_n, g_stall_esp, g_stall_func);
    if (g_stall_n == 0 && g_main_tid > 0)
        ka_stall_mask_log("main", g_main_tid);
    if (g_stall_n > 0) {
        Dl_info di;
        uintptr_t base = 0;
        int i;
        if (dladdr((void *)&ka_stall_handler, &di) && di.dli_fbase)
            base = (uintptr_t)di.dli_fbase;
        ka_log("stall: base=%08lX", (unsigned long)base);
        for (i = 0; i < g_stall_n; i++)
            ka_log("stall: off=0x%lX", (unsigned long)((uintptr_t)g_stall_pc[i] - base));
    }
}

void ka_spine_watchdog_start(void) {
    pthread_t t;
    pthread_attr_t attr;
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = ka_stall_handler;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigaction(SIGURG, &sa, NULL);
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&t, &attr, watchdog_thread, NULL) == 0) {
        /* Run the probe once against ourselves before relying on it. */
        ka_log("wd: started");
        ka_log("wd: selftest frames=%d", ka_stall_selftest());
    }
    pthread_attr_destroy(&attr);
}

/* Hand the machine to another guest thread at a lifted loop's back edge.
 *
 * The engine's own spin-waits are plain guest loops that call
 * InterlockedExchange; the thread holding the lock they wait for is parked in
 * mach_enter() and would never run, because a guest thread otherwise keeps
 * g_mach from hle_call_guest() to the end of its entry function. The runtime's
 * RECOMP_BACKEDGE calls recomp_yield_hook every 0x10000 backward branches and
 * saves/restores the register file around it, so leaving here is safe. */
void ka_machine_yield(void) {
    extern int ka_spine_depth(void);
    int depth = 0;
    static uint32_t n;
    if (n < 3 || (n % 1000u) == 0)
        ka_log("yield: n=%u depth=%u from=%08X", n, g_ts.depth, g_cur_func);
    n++;
    /* Unwind the WHOLE recursive depth: the guest runs at depth 2 (guest_thread
     * enters, then hle_call_guest enters), and mach_leave() only unlocks at
     * depth 0 - so a single leave/sleep/enter slept while still holding the
     * machine and the waiting workers never ran. guest_sleep_ms unwinds the
     * same way; this must too. */
    while (ka_spine_depth() > 0) { mach_leave(); depth++; }
    {
        struct timespec ts;
        ts.tv_sec = 0;
        ts.tv_nsec = 100000L;   /* 100 us: long enough for a waiter to run */
        nanosleep(&ts, NULL);
    }
    while (depth-- > 0) mach_enter();
}

uint32_t ka_last_error_get(void) { return g_ts.last_error; }
void     ka_last_error_set(uint32_t e) { g_ts.last_error = e; }
uint32_t ka_tls_alloc(void) {
    for (int i = 0; i < 64; i++)
        if (!g_ts.tls[i]) { g_ts.tls[i] = 1; return (uint32_t)i; }
    return 0xFFFFFFFFu;
}
void ka_tls_free(uint32_t idx) { if (idx < 64) g_ts.tls[idx] = 0; }
uint32_t ka_tls_get(uint32_t idx) { return idx < 64 ? g_ts.tls[idx] : 0; }
void ka_tls_set(uint32_t idx, uint32_t v) { if (idx < 64) g_ts.tls[idx] = v ? v : 1; }

/* --------------------------------------------------------------- dispatch */
/* Name the caller of one vtable-dispatched function.
 *
 * `adb shell setprop debug.korra.icall 72EED0` (hex, no 0x) makes every
 * indirect transfer to that VA report the lifted function that performed it.
 * A method reached only through a vtable has no static caller in the generated
 * tree, and the crash report names the callee, not the dispatcher -- this is
 * the one place in the runtime that sees both. Off (one property read, then a
 * single compare) unless the property is set. */
static uint32_t g_watch_icall_va, g_watch_icall_hits;
static uint32_t g_watch_icallfrom_va, g_watch_from_hits;
static int      g_watch_icall_read;

static void watch_icall(uint32_t va) {
    if (!g_watch_icall_read) {
        char buf[PROP_VALUE_MAX] = {0};
        __system_property_get("debug.korra.icall", buf);
        g_watch_icall_va = (uint32_t)strtoul(buf, NULL, 16);
        __system_property_get("debug.korra.icallfrom", buf);
        g_watch_icallfrom_va = (uint32_t)strtoul(buf, NULL, 16);
        g_watch_icall_read = 1;
        if (g_watch_icall_va)
            ka_log("[icall] watching %08X", g_watch_icall_va);
        if (g_watch_icallfrom_va)
            ka_log("[icall] watching calls from %08X", g_watch_icallfrom_va);
    }
    if (g_watch_icallfrom_va && g_cur_func == g_watch_icallfrom_va
        && ++g_watch_from_hits <= 24)
        ka_log("[icall] from=%08X target=%08X", g_cur_func, va);
    if (!g_watch_icall_va || va != g_watch_icall_va) return;
    if (++g_watch_icall_hits > 8) return;
    {
        /* The first three stack words are the callee's arguments, already
         * pushed: an indirect call has no symbol at the site, so this is the
         * only place they can be read. */
        uint32_t *st = (uint32_t *)((char *)g_mem_base + g_esp);
        ka_log("[icall] target=%08X from=%08X esp=%08X ebp=%08X"
               " args=%08X %08X %08X",
               va, g_cur_func, g_esp, g_ebp, st[0], st[1], st[2]);
    }
}

/* "debug.korra.watchlog <hex>": sample eight dwords at that guest address on
 * every indirect transfer and log each change with the lifted function that
 * was running when it first appeared. A field reached only through a base
 * register has no literal address in the generated tree, so the writer cannot
 * be found by grep -- this names the function that stored it. Off (one
 * property read, then one load and compare) unless the property is set. */
static uint32_t g_watchlog_va, g_watchlog_hits;
static uint32_t g_watchlog_last[8];
static int      g_watchlog_read;

/* 400 was not enough twice: the Task-2 slot churn alone spends 400 lines in
 * the first 30 s, and the line that mattered (a cache being zeroed before the
 * pass that reads it) lands after level load. The host probe has used 3000
 * since 2026-11-21 for the same reason. */
#define KA_WATCHLOG_CAP 3000

static void watch_log(void) {
    if (!g_watchlog_read) {
        char buf[PROP_VALUE_MAX] = {0};
        __system_property_get("debug.korra.watchlog", buf);
        g_watchlog_va = (uint32_t)strtoul(buf, NULL, 16);
        g_watchlog_read = 1;
        if (g_watchlog_va) {
            uint32_t *w = (uint32_t *)((char *)g_mem_base + g_watchlog_va);
            for (int i = 0; i < 8; i++) g_watchlog_last[i] = w[i];
            ka_log("[wlog] watching %08X start=%08X %08X %08X %08X",
                   g_watchlog_va, w[0], w[1], w[2], w[3]);
        }
    }
    if (!g_watchlog_va) return;
    uint32_t *w = (uint32_t *)((char *)g_mem_base + g_watchlog_va);
    for (int i = 0; i < 8; i++) {
        if (w[i] == g_watchlog_last[i]) continue;
        if (++g_watchlog_hits <= KA_WATCHLOG_CAP)
            ka_log("[wlog] +%02X = %08X (was %08X) from=%08X", i * 4, w[i],
                   g_watchlog_last[i], g_cur_func);
        g_watchlog_last[i] = w[i];
    }
}

extern void ka_gate_tick(void);   /* gate_probe_android.c: debug.korra.gate */

recomp_func_t recomp_lookup(uint32_t va) {
    watch_icall(va);
    watch_log();
    ka_gate_tick();
    uint32_t lo = 0, hi = recomp_dispatch_count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2, m = recomp_dispatch_table[mid].address;
        if (m == va) return recomp_dispatch_table[mid].func;
        if (m < va) lo = mid + 1; else hi = mid;
    }
    return NULL;
}
recomp_func_t recomp_lookup_manual(uint32_t va) { (void)va; return NULL; }

/* ---------------------------------------------------------- shim registry */
static struct { const char *name; recomp_func_t fn; uint32_t va; } g_shim[KA_SHIM_MAX];
static int g_shim_n;
static uint32_t g_last_import_va;

static uint32_t shim_add(const char *name, recomp_func_t fn) {
    if (g_shim_n >= KA_SHIM_MAX) { ka_log("FATAL: too many shims"); abort(); }
    /* Names arrive in caller stack buffers (vtable builders, ordinal names) and
     * the registry outlives them, so take a copy. */
    g_shim[g_shim_n].name = strdup(name ? name : "");
    g_shim[g_shim_n].fn   = fn;
    g_shim[g_shim_n].va   = KA_SHIM_BASE + KA_SHIM_STEP * (uint32_t)g_shim_n;
    return g_shim[g_shim_n++].va;
}

int ka_shim_register(const ka_shim *shims) {
    int added = 0;
    for (; shims->name; shims++) { shim_add(shims->name, shims->fn); added++; }
    return added;
}

uint32_t ka_shim_va(const char *name) {
    for (int i = 0; i < g_shim_n; i++)
        if (!strcmp(g_shim[i].name, name)) return g_shim[i].va;
    return 0;
}

const char *ka_shim_name(uint32_t va) {
    for (int i = 0; i < g_shim_n; i++) if (g_shim[i].va == va) return g_shim[i].name;
    return NULL;
}

uint32_t ka_shim_count(void) { return (uint32_t)g_shim_n; }

static void shim_unimplemented(void) {
    const char *nm = ka_shim_name(g_last_import_va);
    ka_log("FATAL: unimplemented import %s (0x%08X) called from guest 0x%08X",
           nm ? nm : "?", g_last_import_va, g_cur_func);
    abort();
}

uint32_t ka_shim_stub(const char *name) {
    uint32_t va = ka_shim_va(name);
    if (va) return va;
    return shim_add(name, shim_unimplemented);
}

/* Bounded import trace. A boot makes tens of thousands of import calls, and an
 * unbounded trace buries the interesting lines; the tail of the trace is what
 * failures need, so keep the first N cold calls and say when it stops. The
 * allocator and lock traffic inside CRT init is tens of thousands of lines on
 * its own and tells nothing, so those names never spend budget. */
static int trace_is_hot(const char *name) {
    static const char *const hot[] = {
        "EnterCriticalSection", "LeaveCriticalSection", "DecodePointer",
        "EncodePointer", "HeapSize", "HeapAlloc", "HeapFree", "HeapReAlloc",
        "GetLastError", "SetLastError", "GetTickCount", "Sleep",
        "QueryPerformanceCounter", "InterlockedIncrement",
        "InterlockedDecrement", "TlsGetValue", "TlsSetValue",
        "InterlockedCompareExchange", "InterlockedExchange", "GetCurrentThreadId",
        "InterlockedExchangeAdd",
    };
    for (unsigned k = 0; k < sizeof hot / sizeof hot[0]; k++)
        if (!strcmp(name, hot[k])) return 1;
    return 0;
}

/* ---- object-table corruption probe (M3, 2026-11-21) ---------------------
 * Two pool workers spin at 730k waits/s because their semaphore entries in
 * g_obj (kernel32_android.c) come back with `signaled = 1` and a garbage
 * kind: a 16-byte write lands at &g_obj[9]+4 and stays there. This keeps the
 * last imports that are not wait/semaphore traffic, so the moment the
 * corruption is noticed can name what ran just before it. */
#define KA_RING 8
static struct { const char *name; uint32_t f, fs; } g_ring[KA_RING];
static int g_ring_i;

static void ka_ring_note(const char *n) {
    if (!n) return;
    /* Waits, releases and events dominate; letting them in would flush the
     * ring to eight copies of the spin itself. */
    if ((n[0] == 'W' && n[1] == 'a') || (n[0] == 'R' && n[1] == 'e') ||
        (n[0] == 'S' && n[1] == 'e'))
        return;
    g_ring[g_ring_i].name = n;
    g_ring[g_ring_i].f = g_cur_func;
    g_ring[g_ring_i].fs = g_fs_base;
    g_ring_i = (g_ring_i + 1) % KA_RING;
}

void ka_ring_dump(const char *why) {
    int k;
    ka_log("ring: %s", why);
    for (k = 0; k < KA_RING; k++) {
        int j = (g_ring_i + k) % KA_RING;
        ka_log("ring: %d %s f=0x%08X fs=%08X", k,
               g_ring[j].name ? g_ring[j].name : "-", g_ring[j].f, g_ring[j].fs);
    }
}

static int s_hr_left = 120;
static int s_hr_depth;
static recomp_func_t s_hr_fn[8];
static const char *s_hr_name[8];

static void hr_tramp(void) {
    int d = s_hr_depth;
    if (d >= 8) { s_hr_fn[7](); return; }
    s_hr_depth = d + 1;
    s_hr_fn[d]();
    s_hr_depth = d;
    if ((int32_t)g_eax < 0 && s_hr_left > 0) {
        s_hr_left--;
        ka_log("[hr] %s -> %08X at %08X", s_hr_name[d] ? s_hr_name[d] : "?", g_eax,
               g_cur_func);
    }
}

recomp_func_t recomp_lookup_import(uint32_t va) {
    if (va < KA_SHIM_BASE || va >= KA_SHIM_BASE + KA_SHIM_STEP * (uint32_t)g_shim_n)
        return NULL;
    uint32_t i = (va - KA_SHIM_BASE) / KA_SHIM_STEP;
    if (i < (uint32_t)g_shim_n && g_shim[i].va == va) {
        g_last_import_va = va;
        ka_ring_note(g_shim[i].name);
        ka_obj_check();
        /* A synthetic COM slot ("D3D9:5", "DInput:3", ...) may carry `this` in
         * ECX or as the first stack argument; the bridge decides per call. */
        ka_vtable_note_import(g_shim[i].name);
        if (ka_trace_imports && g_trace_left > 0 && !trace_is_hot(g_shim[i].name)) {
            /* esp/ebp on the line: a shim that pops the wrong count shifts esp,
             * and the guest's next `pop ebp` turns into garbage. Seeing the
             * stack pair walk tells that apart from a real guest bug. */
            if (--g_trace_left == 0)
                ka_log("[import] %s esp=0x%08X ebp=0x%08X f=0x%08X (trace limit; set KORRA_TRACE_IMPORTS=0 to silence)",
                       g_shim[i].name, g_esp, g_ebp, g_cur_func);
            else
                ka_log("[import] %s esp=0x%08X ebp=0x%08X f=0x%08X", g_shim[i].name, g_esp, g_ebp,
                       g_cur_func);
        }
        if ((__atomic_add_fetch(&g_import_calls, 1, __ATOMIC_RELAXED) & 0xFFFu) == 0)
            ka_machine_yield();
        /* Worker-only trace: the main thread's spin floods the shared budget,
         * so a stuck worker is invisible in the normal import log. This names
         * the sequence each spawned thread runs after its entry point. */
        if (g_wtrace_left > 0 && g_main_fs && g_fs_base != g_main_fs) {
            --g_wtrace_left;
            ka_log("[w%08X] %s esp=0x%08X", g_fs_base, g_shim[i].name, g_esp);
        }
        /* A negative answer from a synthetic COM slot is the only trace a host
         * shim leaves; the engine treats it as a failed step and moves on with
         * an empty handle (measured: [shader+0x30]+4 is 0 on the device and a
         * live D3D interface on Windows). Census them with a trampoline. */
        if (s_hr_left > 0 && g_shim[i].name && strchr(g_shim[i].name, ':')) {
            if (s_hr_depth < 8) {
                s_hr_fn[s_hr_depth] = g_shim[i].fn;
                s_hr_name[s_hr_depth] = g_shim[i].name;
            }
            return hr_tramp;
        }
        return g_shim[i].fn;
    }
    return NULL;
}

/* --------------------------------------------------------- native -> guest */
uint32_t hle_call_guest(uint32_t va, int nargs, const uint32_t *args) {
    recomp_func_t f = recomp_lookup(va);
    if (!f) f = recomp_lookup_import(va);
    if (!f) {
        ka_log("fatal: no lifted function at 0x%08X (called from 0x%08X)", va, g_cur_func);
        abort();
    }
    mach_enter();
    regstate saved;
    regs_save(&saved);
    for (int i = nargs - 1; i >= 0; i--) PUSH32(g_esp, args ? args[i] : 0);
    PUSH32(g_esp, RECOMP_RETADDR);
    f();
    uint32_t eax = g_eax;
    regs_load(&saved);
    mach_leave();
    return eax;
}

/* ------------------------------------------------------------- LdrGetProc */
uint32_t ka_proc_address(const char *dll, const char *name);

/* ---------------------------------------------------------------- threads */
/* Records are small and must outlive the thread (the engine waits on ids and
 * reads exit codes), so the table is a capacity, not a queue: 256 records is
 * 16 KiB and stops the table being the limit before the stack region is. */
#define MAX_THREADS 256
typedef struct {
    uint32_t token, used, done, exit_code, start_va, param;
    uint32_t suspended, resumed;   /* CREATE_SUSPENDED gate, see ka_thread_resume */
    uint32_t closed;               /* CloseHandle ran; free the slot once done */
    pthread_t th;
} ka_thread;
static ka_thread g_threads[MAX_THREADS];
static pthread_mutex_t g_threads_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t ka_thread_stats_live(void);
/* CREATE_SUSPENDED parks the thread at its entry point until ResumeThread. */
static pthread_cond_t g_resume_cond = PTHREAD_COND_INITIALIZER;
/* Thread ids start above the object-handle range (obj_new hands out 1..256)
 * so a thread id can never be mistaken for a kernel-object handle. */
static uint32_t g_next_token = 0x1000;

typedef struct { uint32_t start_va, param, token; uint32_t *gate; } thread_start_t;

/* The id GetCurrentThreadId() must report inside a guest thread. On Windows
 * CreateThread's lpThreadId IS that id: the engine stores the lpThreadId it was
 * given in its own thread record and later looks the record up by
 * GetCurrentThreadId() (sub_00741A90). Our CreateThread hands out a token, so
 * the two must agree or the lookup returns NULL and the caller dereferences it
 * (the pool pump wrote to guest VA 0x14 and died). */
static __thread uint32_t g_guest_tid;
uint32_t ka_guest_tid(void) { return g_guest_tid; }

static void *thread_trampoline(void *p) {
    thread_start_t *t = (thread_start_t *)p;
    uint32_t args[1];
    uint32_t ret;
    if (!ka_thread_attach("CreateThread")) {
        /* The stack/TIB allocation failed; finish the thread record the way an
         * immediately-returning thread would, and leave the host alive. */
        pthread_mutex_lock(&g_threads_lock);
        for (int i = 0; i < MAX_THREADS; i++)
            if (g_threads[i].token == t->token) {
                g_threads[i].done = 1;
                if (g_threads[i].closed) g_threads[i].used = 0;
            }
        pthread_mutex_unlock(&g_threads_lock);
        free(t);
        return NULL;
    }
    g_guest_tid = t->token;
    /* CREATE_SUSPENDED: the engine's spawner passes the start routine, then
     * fills the parameter block (its function pointer, its event) only after
     * CreateThread returns. A thread that starts early reads those slots as
     * zero and calls NULL in a loop. Windows holds it at the entry point. */
    ka_log("thread: enter va=%08X param=%08X tok=%u waiting=%d",
           t->start_va, t->param, t->token, (t->gate && !*t->gate) ? 1 : 0);
    pthread_mutex_lock(&g_threads_lock);
    while (t->gate && !*t->gate)
        pthread_cond_wait(&g_resume_cond, &g_threads_lock);
    pthread_mutex_unlock(&g_threads_lock);
    args[0] = t->param;
    ret = hle_call_guest(t->start_va, 1, args);   /* DWORD WINAPI fn(LPVOID) */
    pthread_mutex_lock(&g_threads_lock);
    for (int i = 0; i < MAX_THREADS; i++)
        if (g_threads[i].token == t->token) {
            g_threads[i].done = 1;
            g_threads[i].exit_code = ret;
            /* Closed before the thread ended: the handle is gone, so the id is
             * no longer valid (Windows drops it the same way). */
            if (g_threads[i].closed) g_threads[i].used = 0;
        }
    pthread_mutex_unlock(&g_threads_lock);
    ka_log("thread: exit tok=%u code=0x%08X", t->token, ret);
    free(t);
    /* The guest function has returned: this thread's guest stack is dead. */
    ka_thread_detach();
    return NULL;
}

uint32_t ka_thread_create(uint32_t start_va, uint32_t param, int suspended) {
    pthread_mutex_lock(&g_threads_lock);
    for (int i = 0; i < MAX_THREADS; i++) {
        if (!g_threads[i].used) {
            thread_start_t *ts = (thread_start_t *)calloc(1, sizeof *ts);
            pthread_attr_t attr;
            g_threads[i].used = 1;
            g_threads[i].done = 0;
            g_threads[i].closed = 0;
            g_threads[i].exit_code = 0;
            g_threads[i].token = g_next_token++;
            g_threads[i].start_va = start_va;
            g_threads[i].param = param;
            ts->start_va = start_va; ts->param = param; ts->token = g_threads[i].token;
            g_threads[i].suspended = suspended ? 1u : 0u;
            g_threads[i].resumed = suspended ? 0u : 1u;
            ts->gate = &g_threads[i].resumed;
            pthread_attr_init(&attr);
            pthread_attr_setstacksize(&attr, 1u << 20);
            pthread_create(&g_threads[i].th, &attr, thread_trampoline, ts);
            pthread_attr_destroy(&attr);
            uint32_t tok = g_threads[i].token;
            ka_log("thread: create va=%08X param=%08X tok=%u suspended=%d",
                   start_va, param, tok, suspended);
            pthread_mutex_unlock(&g_threads_lock);
            return tok;
        }
    }
    pthread_mutex_unlock(&g_threads_lock);
    ka_log("thread: table full (%u records, %u live) - CreateThread fails as it "
           "would on Windows", MAX_THREADS, ka_thread_stats_live());
    return 0;
}

static uint32_t ka_thread_stats_live(void) {
    uint32_t l = 0;
    for (int i = 0; i < MAX_THREADS; i++)
        if (g_threads[i].used && !g_threads[i].done) l++;
    return l;
}

ka_thread *ka_thread_find(uint32_t token) {
    for (int i = 0; i < MAX_THREADS; i++)
        if (g_threads[i].used && g_threads[i].token == token) return &g_threads[i];
    return NULL;
}

/* Lets a kernel32 shim recognise a thread id (as OpenThread's caller holds it)
 * without exposing the thread table's type. */
int ka_thread_exists(uint32_t token) { return ka_thread_find(token) != NULL; }

/* CloseHandle on a thread id. Windows keeps the thread object alive until the
 * thread ends; the record is therefore kept while it runs and the slot is only
 * freed once it is both closed and done. Never recycling it is what put the
 * 64-slot table out of reach of a long session. */
int ka_thread_close(uint32_t token) {
    int found = 0;
    pthread_mutex_lock(&g_threads_lock);
    for (int i = 0; i < MAX_THREADS; i++) {
        if (!g_threads[i].used || g_threads[i].token != token) continue;
        found = 1;
        g_threads[i].closed = 1;
        if (g_threads[i].done) g_threads[i].used = 0;
        break;
    }
    pthread_mutex_unlock(&g_threads_lock);
    return found;
}

/* ResumeThread returns the previous suspend count; 0xFFFFFFFF means "not a
 * thread of ours", which the shim turns into WAIT_FAILED/ERROR_INVALID_HANDLE. */
uint32_t ka_thread_resume(uint32_t token) {
    ka_thread *t = ka_thread_find(token);
    if (!t) return 0xFFFFFFFFu;
    pthread_mutex_lock(&g_threads_lock);
    uint32_t prev = t->suspended;
    t->suspended = 0;
    t->resumed = 1;
    pthread_cond_broadcast(&g_resume_cond);
    pthread_mutex_unlock(&g_threads_lock);
    ka_log("thread: resume tok=%u prev=%u", token, prev);
    return prev;
}

uint32_t ka_thread_wait(uint32_t token, uint32_t timeout_ms) {
    ka_thread *t = ka_thread_find(token);
    if (!t) return 0xFFFFFFFFu;   /* WAIT_FAILED */
    /* The thread we wait for needs the machine lock, and the lock nests: the
     * guest runs at depth 2 (guest_thread enters, then hle_call_guest). The
     * timed path below used to release ONE level, which keeps the mutex held -
     * a main thread waiting for a worker therefore blocked it forever, and the
     * watchdog saw exactly that (main stalled at depth=1). Unwind the whole
     * recursion, the way guest_sleep_ms does. */
    int depth = g_ts.depth;
    for (int i = 0; i < depth; i++) mach_leave();
    if (timeout_ms == 0xFFFFFFFFu) {
        /* Already finished: joining again would be undefined (and the engine
         * may open the same worker id more than once). */
        if (!t->done) pthread_join(t->th, NULL);
        for (int i = 0; i < depth; i++) mach_enter();
        return 0;
    }
    {
        /* Timed wait: poll the done flag. */
        struct timespec ts = { 0, 2 * 1000 * 1000 };
        uint32_t waited = 0;
        while (!t->done && waited < timeout_ms) {
            nanosleep(&ts, NULL);
            waited += 2;
        }
        for (int i = 0; i < depth; i++) mach_enter();
        return t->done ? 0 : 258u;   /* WAIT_OBJECT_0 / WAIT_TIMEOUT */
    }
}

int ka_spine_depth(void) { return g_ts.depth; }

/* Census for the 1 Hz sampler: `created` is the live table's occupancy, which
 * plateaus when closed+done slots are retired (ka_thread_close); `live` is the
 * threads still running, and the peak is what the stack region has to hold. */
void ka_thread_stats(uint32_t *live, uint32_t *created, uint32_t *peak) {
    static uint32_t s_peak;
    uint32_t l = 0, c = 0;
    pthread_mutex_lock(&g_threads_lock);
    for (int i = 0; i < MAX_THREADS; i++) {
        if (!g_threads[i].used) continue;
        c++;
        if (!g_threads[i].done) l++;
    }
    if (l > s_peak) s_peak = l;
    pthread_mutex_unlock(&g_threads_lock);
    if (live) *live = l;
    if (created) *created = c;
    if (peak) *peak = s_peak;
}

uint32_t ka_thread_exit_code(uint32_t token) {
    ka_thread *t = ka_thread_find(token);
    return t ? t->exit_code : 0;
}

/* The parameter block this host thread was started with, 0 when it is not one
 * of ours. The asset-load pool gives each worker one block (sub_007414E0 reads
 * [+8] posted semaphore, [+0xc] done semaphore, [+0x10] job function, [+0x14]
 * job argument), so naming the block from a shim turns "a worker woke" into
 * "slot N of pool P woke". */
uint32_t ka_thread_self_param(void) {
    pthread_t me = pthread_self();
    for (int i = 0; i < MAX_THREADS; i++)
        if (g_threads[i].used && pthread_equal(g_threads[i].th, me))
            return g_threads[i].param;
    return 0;
}
