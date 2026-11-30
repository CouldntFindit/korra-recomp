/*
 * thread_probe.c - the main thread's own CPU per frame, which [perf] cannot see.
 *
 * [perf] reports the frame's wall time, the *process* CPU total and the wall
 * time inside bridged Win32 calls. It cannot separate "the frame's main thread
 * was on-CPU running lifted code" from "it was parked waiting for another guest
 * thread": the machine lock is not a bridged call, so no pre/post hook sees it,
 * and GetProcessTimes adds every thread together.
 *
 * This probe answers only that. QueryThreadCycleTime on the main thread (and
 * QueryProcessCycleTime for the whole process) is sampled once per frame tick,
 * the same [frameMgr+0x5c] clock perf_probe uses, and printed once a second:
 *
 *   [thr] t=..s n=.. dt=..ms main=..ms(..%) user=..ms proc=..ms(..cores)
 *
 * How to read it:
 *   main ~= dt                    the frame is that thread's own work
 *   main << dt, proc ~= dt         parked on the workers / the machine lock
 *   proc >> dt (several cores)     guest threads overlap outside the lock
 *
 * `user` is the same thread's GetThreadTimes user+kernel delta, kept as a
 * cross-check on the cycle counter (its resolution is the scheduler's, about
 * 1 ms here, so it is coarse but independent).
 *
 * Knobs:
 *   KORRA_TPROBE=1          on (inert otherwise)
 *   KORRA_TPROBE_FRAMES=N   one line per frame for the first N frames (0 = none)
 *   KORRA_TPROBE_MS=N       frame-tick poll period, default 1
 *
 * It installs no hooks on purpose: perf_probe owns the bridged-call hooks and
 * does not chain, and a second post-hook probe is known to displace it
 * (AGENTS.md ledger, 2026-11-28). It never takes the machine lock and only
 * reads the tick through VirtualQuery, like perf_probe.
 */
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>

#define VA_FRAME_MGR 0x00E4D060u   /* app / frame-manager singleton pointer */

static int      g_on;
static DWORD    g_main_tid;
static HANDLE   g_main_thread;
static double   g_cycles_per_ms = 1.0;   /* main-thread cycles per millisecond */
static LARGE_INTEGER g_freq;
static unsigned g_poll_ms = 1;
static unsigned g_frame_lines;

/* ------------------------------------------------------------ guest memory */
static int readable(uint32_t va, size_t n) {
    MEMORY_BASIC_INFORMATION mbi;
    if (!va || va + n < va) return 0;
    if (!VirtualQuery((const void *)(uintptr_t)va, &mbi, sizeof mbi)) return 0;
    if (mbi.State != MEM_COMMIT) return 0;
    if ((DWORD)mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return 0;
    return (uint32_t)(uintptr_t)mbi.BaseAddress + mbi.RegionSize >= va + n;
}

static uint32_t rd32(uint32_t va) {
    return readable(va, 4) ? *(const volatile uint32_t *)(uintptr_t)va : 0xFFFFFFFFu;
}

static double qpc_ms(ULONGLONG ticks) {
    return (double)ticks * 1000.0 / (double)g_freq.QuadPart;
}

/* ------------------------------------------------------------- counters */
static ULONGLONG main_cycles(void) {
    ULONGLONG c = 0;
    if (!g_main_thread || !QueryThreadCycleTime(g_main_thread, &c)) return 0;
    return c;
}

static ULONGLONG proc_cycles(void) {
    ULONGLONG c = 0;
    if (!QueryProcessCycleTime(GetCurrentProcess(), &c)) return 0;
    return c;
}

/* The main thread's kernel+user time in 100 ns units (GetThreadTimes). Coarse,
 * independent of QueryThreadCycleTime; printed as a cross-check. */
static ULONGLONG main_cpu_100ns(void) {
    FILETIME ct, et, kt, ut;
    if (!g_main_thread || !GetThreadTimes(g_main_thread, &ct, &et, &kt, &ut))
        return 0;
    return ((ULONGLONG)ut.dwHighDateTime << 32 | ut.dwLowDateTime) +
           ((ULONGLONG)kt.dwHighDateTime << 32 | kt.dwLowDateTime);
}

/* QueryThreadCycleTime counts cycles the thread actually executed, so the rate
 * has to be measured while this (main) thread is running. A 25 ms spin at boot
 * is the cheapest honest calibration; a failure leaves the ratio at 1 and the
 * line then reads the raw proportion, not milliseconds. */
static void calibrate(void) {
    LARGE_INTEGER a, b;
    ULONGLONG c0, c1;
    double ms;
    volatile unsigned long sink = 0;
    QueryPerformanceCounter(&a);
    c0 = main_cycles();
    do {
        for (int i = 0; i < 4096; i++) sink += (unsigned long)i;
        QueryPerformanceCounter(&b);
        ms = qpc_ms((ULONGLONG)b.QuadPart - (ULONGLONG)a.QuadPart);
    } while (ms < 25.0);
    c1 = main_cycles();
    (void)sink;
    if (c1 > c0 && ms > 1.0) g_cycles_per_ms = (double)(c1 - c0) / ms;
}

static DWORD WINAPI thr_thread(LPVOID unused) {
    LARGE_INTEGER now;
    ULONGLONG prev_qpc, prev_main, prev_proc, prev_cpu100, period_qpc, t0_qpc;
    uint32_t last_tick = 0;
    int have = 0;
    unsigned frames = 0, total = 0;
    double sum_dt = 0.0, sum_main = 0.0, sum_proc = 0.0, sum_user = 0.0;
    (void)unused;

    QueryPerformanceCounter(&now);
    t0_qpc = period_qpc = prev_qpc = (ULONGLONG)now.QuadPart;
    prev_main = main_cycles();
    prev_proc = proc_cycles();
    prev_cpu100 = main_cpu_100ns();

    for (;;) {
        uint32_t mgr, tick = 0;
        ULONGLONG cur_main, cur_proc, cur_cpu100;

        Sleep(g_poll_ms);
        QueryPerformanceCounter(&now);
        mgr = rd32(VA_FRAME_MGR);
        if (mgr && mgr != 0xFFFFFFFFu && readable(mgr, 0x60))
            tick = *(const volatile uint32_t *)(uintptr_t)(mgr + 0x5C);

        cur_main = main_cycles();
        cur_proc = proc_cycles();
        cur_cpu100 = main_cpu_100ns();

        if (!have) {
            have = 1;
            last_tick = tick;
            prev_qpc = (ULONGLONG)now.QuadPart;
            prev_main = cur_main;
            prev_proc = cur_proc;
            prev_cpu100 = cur_cpu100;
            continue;
        }

        if (tick != last_tick) {
            double dt = qpc_ms((ULONGLONG)now.QuadPart - prev_qpc);
            double main_ms = (double)(cur_main - prev_main) / g_cycles_per_ms;
            double proc_ms = (double)(cur_proc - prev_proc) / g_cycles_per_ms;
            double user_ms = (double)(cur_cpu100 - prev_cpu100) / 10000.0;

            total++;
            frames++;
            sum_dt += dt;
            sum_main += main_ms;
            sum_proc += proc_ms;
            sum_user += user_ms;

            /* First frames get a line each: that is how the instrument is
             * checked against [perf]'s own dt on the same frame. */
            if (total <= g_frame_lines)
                fprintf(stderr,
                        "[thr] f=%u dt=%.1fms main=%.1fms user=%.1fms proc=%.1fms\n",
                        total, dt, main_ms, user_ms, proc_ms);

            last_tick = tick;
            prev_qpc = (ULONGLONG)now.QuadPart;
            prev_main = cur_main;
            prev_proc = cur_proc;
            prev_cpu100 = cur_cpu100;
        }

        if (qpc_ms((ULONGLONG)now.QuadPart - period_qpc) >= 1000.0) {
            if (frames) {
                double dt = sum_dt / frames, main_ms = sum_main / frames;
                double proc_ms = sum_proc / frames, user_ms = sum_user / frames;
                fprintf(stderr,
                        "[thr] t=%.0fs n=%u dt=%.1fms main=%.1fms(%.0f%%) user=%.1fms "
                        "proc=%.1fms(%.2fc)\n",
                        qpc_ms((ULONGLONG)now.QuadPart - t0_qpc) / 1000.0,
                        frames, dt, main_ms, dt > 0.01 ? 100.0 * main_ms / dt : 0.0, user_ms,
                        proc_ms, dt > 0.01 ? proc_ms / dt : 0.0);
            }
            fflush(stderr);
            frames = 0;
            sum_dt = sum_main = sum_proc = sum_user = 0.0;
            period_qpc = (ULONGLONG)now.QuadPart;
        }
    }
    return 0;
}

void korra_thread_probe_init(void) {
    const char *v;
    if (!getenv("KORRA_TPROBE")) return;
    if ((v = getenv("KORRA_TPROBE_FRAMES")) != NULL) {
        long n = strtol(v, NULL, 0);
        if (n > 0) g_frame_lines = (unsigned)n;
    }
    if ((v = getenv("KORRA_TPROBE_MS")) != NULL) {
        long n = strtol(v, NULL, 0);
        if (n > 0 && n < 1000) g_poll_ms = (unsigned)n;
    }

    QueryPerformanceFrequency(&g_freq);
    g_main_tid = GetCurrentThreadId();
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(),
                         &g_main_thread,
                         THREAD_QUERY_INFORMATION | THREAD_QUERY_LIMITED_INFORMATION,
                         FALSE, 0))
        fprintf(stderr, "[thr] cannot duplicate the main thread handle; probe off\n");
    else
        calibrate();
    g_on = 1;

    if (!CreateThread(NULL, 0, thr_thread, NULL, 0, NULL))
        fprintf(stderr, "[thr] sampler thread failed; probe off\n");
    fprintf(stderr, "[thr] probe on (%.0f Mcycles/s, poll %ums, %u frame lines)\n",
            g_cycles_per_ms / 1000.0, g_poll_ms, g_frame_lines);
    fflush(stderr);
}
