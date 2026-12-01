/*
 * lock_probe.c - who owns the frame's time: the machine lock's guest stretch,
 * or a host table entered with the machine released.
 *
 * Why this exists. The Stage 2 question is "which host table serializes most?",
 * and the runtime answers half of it structurally: native32.c releases the
 * machine lock at the top of native_bridge() (:367) and takes it back after the
 * callee returns (:413), so no host table reached through the bridge is under
 * the machine lock. What is left to measure is the other half: how much of each
 * thread's wall time is inside a table's code (where the table's own lock, if
 * any, is held and waited on) and how much is the machine-locked guest stretch
 * between two calls.
 *
 * Per bridged call it takes two QPC stamps:
 *
 *   pre_hook  -> post_hook   "rel"  the machine is RELEASED here: the callee
 *                                   runs and mach_enter() may wait to get back
 *                                   in. A table's own lock lives in this
 *                                   window.
 *   post_hook -> next pre    "gap"  the machine is HELD by this thread: lifted
 *                                   guest code, plus the mach_enter() wait that
 *                                   precedes the next pre_hook.
 *
 * Both are charged to the thread that paid them and, for "rel", to the table
 * class of the call (by import name, module, or - for an unnamed COM method -
 * the module the code lands in). "gap" is only a per-thread total: the guest
 * code between two calls is not a table.
 *
 * The classification is cached per target address (one VirtualQuery on first
 * sighting), so the steady-state cost is a few array reads per call.
 *
 *   KORRA_LOCKPROBE=1          on (inert otherwise)
 *   KORRA_LOCKPROBE_EVERY=N    print period, seconds (default 1)
 *   KORRA_LOCKPROBE_SECS=N     stop printing after N seconds (default 0 = all)
 *
 * It chains native32_pre_hook / native32_post_hook, keeps a per-thread depth
 * guard, takes no lock of its own, and never writes guest memory.
 */
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "native32.h"

enum { C_WAIT, C_FILE, C_D3D9, C_AUDIO, C_MEM, C_DIN, C_OTHER, C_N };
static const char *const CLS[C_N] = { "wait", "file", "d3d9", "audio", "mem", "din", "oth" };

static int      g_on;
static unsigned g_every = 1;
static unsigned g_secs;

static native32_pre_hook_t  g_prev_pre;
static native32_post_hook_t g_prev_post;

static LARGE_INTEGER g_freq;
static LARGE_INTEGER g_qpc;

/* Current second, in microseconds, accumulated with interlocked adds: several
 * guest threads bridge at once and a torn count would be worse than useless. */
static ULONG g_calls[C_N], g_rel_us[C_N];
static ULONG g_gap_us, g_all_calls;
static volatile LONG g_printing;
static DWORD g_seen_tid[3];

/* Per-thread wall split. Slots are claimed once by tid; a full table just
 * stops adding threads (the run has ~57, the interesting ones appear first). */
#define T_SLOTS 16
typedef struct { DWORD tid; ULONG calls, rel_us, gap_us; } tslot_t;
static tslot_t g_t[T_SLOTS];
static volatile LONG g_t_n;

static __declspec(thread) ULONGLONG t_pre;
static __declspec(thread) ULONGLONG t_last_post;
static __declspec(thread) int       t_cls;
static __declspec(thread) int       t_depth;
static __declspec(thread) tslot_t  *t_slot;

static ULONGLONG g_next_print;

static ULONGLONG q_us(void)
{
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    return (ULONGLONG)((q.QuadPart - g_qpc.QuadPart) * 1000000ULL
                       / (ULONGLONG)g_freq.QuadPart);
}

/* ------------------------------------------------------------- classify */

static uint32_t g_d3d9_lo, g_self_lo, g_self_hi, g_din_lo;

static void mod_range(const char *dll, uint32_t *lo, uint32_t *hi)
{
    HMODULE h = GetModuleHandleA(dll);
    IMAGE_DOS_HEADER *dos;
    IMAGE_NT_HEADERS32 *nt;
    uint32_t base = 0, end = 0;
    if (h) {
        dos = (IMAGE_DOS_HEADER *)(uintptr_t)h;
        if (dos->e_magic == IMAGE_DOS_SIGNATURE) {
            nt = (IMAGE_NT_HEADERS32 *)((uint8_t *)h + dos->e_lfanew);
            if (nt->Signature == IMAGE_NT_SIGNATURE) {
                base = (uint32_t)(uintptr_t)h;
                end = base + nt->OptionalHeader.SizeOfImage;
            }
        }
    }
    if (lo) *lo = base;
    if (hi) *hi = end;
}

static const char *bare_name(uint32_t target)
{
    const char *nm = native32_name(target);
    const char *bang;
    if (!nm) return NULL;
    bang = strchr(nm, '!');
    return bang ? bang + 1 : nm;
}

static int nm_is(const char *nm, const char *want)
{
    return nm && !strcmp(nm, want);
}
static int nm_has(const char *nm, const char *frag)
{
    return nm && strstr(nm, frag) != NULL;
}

static int classify_by_name(const char *nm)
{
    if (!nm) return -1;
    /* the engine's own wait objects and critical sections */
    if (nm_has(nm, "WaitForSingleObject") || nm_has(nm, "WaitForMultipleObjects") ||
        nm_is(nm, "SetEvent") || nm_is(nm, "ResetEvent") || nm_is(nm, "PulseEvent") ||
        nm_is(nm, "ReleaseSemaphore") || nm_is(nm, "ReleaseMutex") ||
        nm_has(nm, "CreateEvent") || nm_has(nm, "CreateSemaphore") ||
        nm_has(nm, "CreateMutex") || nm_has(nm, "CriticalSection") ||
        nm_is(nm, "Sleep") || nm_is(nm, "SleepEx") || nm_is(nm, "SignalObjectAndWait"))
        return C_WAIT;
    /* files, directories, enumerations - and the save device, same APIs */
    if (nm_has(nm, "CreateFile") || nm_has(nm, "ReadFile") || nm_has(nm, "WriteFile") ||
        nm_has(nm, "SetFilePointer") || nm_is(nm, "SetEndOfFile") ||
        nm_has(nm, "FlushFileBuffers") || nm_has(nm, "GetFileAttributes") ||
        nm_has(nm, "FindFirstFile") || nm_has(nm, "FindNextFile") ||
        nm_has(nm, "FindClose") || nm_has(nm, "CreateDirectory") ||
        nm_has(nm, "DeleteFile") || nm_has(nm, "GetFileSize") ||
        nm_has(nm, "MoveFile") || nm_has(nm, "CopyFile") || nm_is(nm, "CloseHandle"))
        return C_FILE;
    if (nm_is(nm, "VirtualAlloc") || nm_is(nm, "VirtualFree") ||
        nm_is(nm, "VirtualProtect") || nm_has(nm, "HeapAlloc") ||
        nm_has(nm, "HeapFree") || nm_is(nm, "HeapCreate") ||
        nm_is(nm, "GetProcessHeap") || nm_has(nm, "RtlAllocateHeap") ||
        nm_has(nm, "RtlFreeHeap"))
        return C_MEM;
    if (nm_has(nm, "CoCreateInstance") || nm_has(nm, "CoInitialize"))
        return C_AUDIO;
    return -1;                              /* the module test decides */
}

static uint32_t g_tag[8192];
static int      g_kind[8192];

static int classify(uint32_t target)
{
    uint32_t idx = (target >> 2) & 8191u;
    const char *nm;
    int k;
    if (g_tag[idx] == target && target) return g_kind[idx];
    /* d3d9.dll and dinput8.dll are loaded by native32_bind, i.e. after this
     * probe's init; resolve their range on first sighting, once. */
    if (!g_d3d9_lo || !g_din_lo) {
        uint32_t lo, hi;
        if (!g_d3d9_lo) { mod_range("d3d9.dll", &lo, &hi); g_d3d9_lo = lo; }
        if (!g_din_lo)  { mod_range("dinput8.dll", &lo, &hi); g_din_lo = lo; }
    }
    nm = bare_name(target);
    k = classify_by_name(nm);
    if (k < 0) {
        /* Unnamed = a COM method: judge by where its code lives. d3d9's device
         * vtable is a heap thunk table but its entries are d3d9 code; the
         * XAudio2 stub's methods are code in this exe. */
        MEMORY_BASIC_INFORMATION mbi;
        uint32_t base = 0;
        if (VirtualQuery((const void *)(uintptr_t)target, &mbi, sizeof mbi))
            base = (uint32_t)(uintptr_t)mbi.AllocationBase;
        if (base && base == g_d3d9_lo)                                  k = C_D3D9;
        else if (base && base == g_din_lo)                              k = C_DIN;
        else if (base && base == g_self_lo && target < g_self_hi)        k = C_AUDIO;
        else                                                            k = C_OTHER;
    }
    g_tag[idx] = target;
    g_kind[idx] = k;
    return k;
}

/* ---------------------------------------------------------------- hooks */

static tslot_t *slot_of(DWORD tid)
{
    LONG n;
    int i;
    for (i = 0; i < g_t_n; i++) if (g_t[i].tid == tid) return &g_t[i];
    n = InterlockedCompareExchange(&g_t_n, 0, 0);
    if (n >= T_SLOTS) return NULL;
    if (InterlockedCompareExchange(&g_t_n, n + 1, n) == n) {
        g_t[n].tid = tid;
        return &g_t[n];
    }
    return NULL;
}

static void lp_pre(uint32_t target, uint32_t *args)
{
    if (g_on && t_depth++ == 0) {
        t_pre = q_us();
        t_cls = classify(target);
    }
    if (g_prev_pre) g_prev_pre(target, args);
}

/* A line per second, built whole and written once (the two-fprintf interleave
 * trap from the ledger). */
static void report(ULONGLONG now)
{
    char buf[1500];
    int n = 0, i, rank;
    ULONG rel_all = 0;
    for (i = 0; i < C_N; i++) rel_all += g_rel_us[i];
    n += _snprintf(buf + n, sizeof buf - n,
                   "[lock] t=%.0fs calls=%lu rel=%.1f gap=%.1f ms/s",
                   (double)now / 1e6, (unsigned long)g_all_calls,
                   (double)rel_all / 1000.0, (double)g_gap_us / 1000.0);
    for (i = 0; i < C_N && n < (int)sizeof buf - 80; i++) {
        if (!g_calls[i]) continue;
        n += _snprintf(buf + n, sizeof buf - n, " | %s c=%lu r=%.1f",
                       CLS[i], (unsigned long)g_calls[i], (double)g_rel_us[i] / 1000.0);
    }
    /* the busiest threads: the render/frame thread is the one bridging most */
    for (rank = 0; rank < 3 && n < (int)sizeof buf - 120; rank++) {
        tslot_t *best = NULL;
        int r2, seen;
        for (i = 0; i < g_t_n; i++) {
            if (!g_t[i].calls) continue;
            seen = 0;
            for (r2 = 0; r2 < rank; r2++) if (g_seen_tid[r2] == g_t[i].tid) seen = 1;
            if (seen) continue;
            if (!best || g_t[i].calls > best->calls) best = &g_t[i];
        }
        if (!best) break;
        g_seen_tid[rank] = best->tid;
        n += _snprintf(buf + n, sizeof buf - n, " | th%lu c=%lu r=%.1f g=%.1f",
                       (unsigned long)best->tid, (unsigned long)best->calls,
                       (double)best->rel_us / 1000.0, (double)best->gap_us / 1000.0);
    }
    n += _snprintf(buf + n, sizeof buf - n, "\n");
    if (n > 0) fwrite(buf, 1, (size_t)n < sizeof buf ? (size_t)n : sizeof buf - 1, stderr);
    fflush(stderr);
}

static void lp_post(uint32_t target, const uint32_t *args, uint32_t ret)
{
    ULONGLONG now;
    int cls = t_cls;
    int outer = (g_on && t_depth == 1);

    if (outer) {
        now = q_us();
        if (cls >= 0 && cls < C_N) {
            ULONG us = (ULONG)(now - t_pre);
            InterlockedExchangeAdd((volatile LONG *)&g_rel_us[cls], (LONG)us);
            InterlockedIncrement((volatile LONG *)&g_calls[cls]);
            InterlockedIncrement((volatile LONG *)&g_all_calls);
            if (!t_slot) t_slot = slot_of(GetCurrentThreadId());
            if (t_slot) {
                InterlockedExchangeAdd((volatile LONG *)&t_slot->rel_us, (LONG)us);
                InterlockedIncrement((volatile LONG *)&t_slot->calls);
            }
        }
        /* guest stretch since this thread's previous call */
        if (t_last_post) {
            ULONG g = (ULONG)((t_pre > t_last_post) ? (t_pre - t_last_post) : 0);
            if (g < 5000000u) {          /* a parked thread's idle time is not guest */
                InterlockedExchangeAdd((volatile LONG *)&g_gap_us, (LONG)g);
                if (!t_slot) t_slot = slot_of(GetCurrentThreadId());
                if (t_slot) InterlockedExchangeAdd((volatile LONG *)&t_slot->gap_us, (LONG)g);
            }
        }
        t_last_post = now;

        if (InterlockedExchange(&g_printing, 1) == 0) {
            if (now >= g_next_print) {
                unsigned sec = (unsigned)(now / 1000000ULL);
                int c;
                g_next_print = now + (ULONGLONG)g_every * 1000000ULL;
                if (!g_secs || sec <= g_secs) report(now);
                for (c = 0; c < C_N; c++) { g_calls[c] = 0; g_rel_us[c] = 0; }
                for (c = 0; c < g_t_n; c++) { g_t[c].calls = 0; g_t[c].rel_us = 0; g_t[c].gap_us = 0; }
                for (c = 0; c < 3; c++) g_seen_tid[c] = 0;
                g_gap_us = 0;
                g_all_calls = 0;
            }
            InterlockedExchange(&g_printing, 0);
        }
    }
    if (t_depth > 0) --t_depth;
    if (g_prev_post) g_prev_post(target, args, ret);
}

void korra_lock_probe_init(void)
{
    const char *v;
    if (!getenv("KORRA_LOCKPROBE")) return;
    if ((v = getenv("KORRA_LOCKPROBE_EVERY")) != NULL) g_every = v[0] ? (unsigned)atoi(v) : 1;
    if (!g_every) g_every = 1;
    if ((v = getenv("KORRA_LOCKPROBE_SECS")) != NULL) g_secs = (unsigned)atoi(v);

    QueryPerformanceFrequency(&g_freq);
    QueryPerformanceCounter(&g_qpc);
    g_next_print = (ULONGLONG)g_every * 1000000ULL;
    mod_range(NULL, &g_self_lo, &g_self_hi);

    g_prev_pre = native32_pre_hook;
    g_prev_post = native32_post_hook;
    native32_pre_hook = lp_pre;
    native32_post_hook = lp_post;
    g_on = 1;
    fprintf(stderr, "[lock] probe on (every %us, self=%08X-%08X, d3d9/din on first call)\n",
            g_every, g_self_lo, g_self_hi);
    fflush(stderr);
}
