/*
 * wait_probe.c - KORRA_WAITPROBE=1: name the holder of a stalled frame.
 *
 * What the existing instruments cannot say, and this one can:
 *
 *   [perf]'s thread census read every thread's EIP and nothing else, so the
 *   Continue-load livelock reads as "24 threads in ntdll waits, main thread in
 *   WaitForSingleObject" - six distinct ntdll wait stubs, no object identity.
 *   oracle_probe.c's KORRA_STALLPROBE does record the object of every bridged
 *   wait, but only in a 1024-entry ring, only once, and only after the frame
 *   tick has been still for KORRA_STALLPROBE_MS. A load that still completes
 *   1-4 frames a second never gives that gate 10 uninterrupted seconds.
 *
 * So this probe keeps a per-thread slot for the wait in flight (immune to ring
 * overwrite), an object table keyed by handle (creator, signal count, who last
 * signalled it), and a signal ring; and its sampler thread prints a full
 * snapshot once a second while the frame rate has been at or below
 * KORRA_WAITPROBE_FPS frames/s for KORRA_WAITPROBE_MS (default 10 s).
 *
 * Each snapshot is one block:
 *
 *   [wp] t=248.0s state=STALL zero=10 frames/s=0 tick=.../...
 *   [wp]  th 23212 ntdll.dll+0x7837C | WAIT1 h=000000D4 to=FFFFFFFF caller=00A1B2C3 age=13200ms
 *   ...                                    one line per process thread
 *   [wp]  obj 000000D4 Event(auto-reset) signaled=0 sets=3 last tid=19580 caller=00A1B000 2500ms ago (creator 00A1B2C3)
 *   [wp]  cs  00E5A1C0 owner=19580 recursion=1 lockcount=-1 -> owner has a wait in flight: WAIT1 h=000000D8 caller=...
 *   [wp]  sig h=000000D4 SetEvent tid=19580 caller=00A1B000 -> 1 2500ms ago
 *
 * `th ... | -` is a thread with no bridged wait in flight (it is in a host
 * wait such as the sink's Sleep or a ntdll stub this probe cannot attribute).
 * For a `cs` line the owner is read out of the guest's RTL_CRITICAL_SECTION
 * (+0xC OwningThread in a 32-bit process), so it is the engine's own truth,
 * not this probe's bookkeeping.
 *
 * A heartbeat snapshot every KORRA_WAITPROBE_IDLE seconds (default 60, 0 = off)
 * gives the healthy-menu table for comparison, so "this wait is new in the
 * stall" is a diff of two blocks, not an inference.
 *
 * Why the gate is "<= FPS frames/s" and not "tick = 0": measured in the three
 * 2026-12-01 stall logs the longest run of whole 0 fps seconds is 7 s
 * (s2_def1 t=248-253), because a 300-900 ms frame still lands inside some
 * seconds. A strict 10 s zero-tick gate would never fire on this defect.
 *
 * Rules this file keeps (AGENTS.md, 2026-11-28): it is installed after
 * perf_probe and chains to the hooks it found instead of displacing them, it
 * carries a per-thread depth guard against a hook cycle, it never takes the
 * machine lock, never writes guest memory, never calls guest code, and prints
 * only from its sampler thread - one buffered fwrite per line, so a census line
 * cannot interleave with another thread's half-line.
 *
 * Off by default. Env:
 *   KORRA_WAITPROBE=1          enable (installs both hooks + the sampler)
 *   KORRA_WAITPROBE_MS=10000   seconds-at-<=fps before a stall snapshot block
 *   KORRA_WAITPROBE_FPS=2      the frame rate that counts as stalled
 *   KORRA_WAITPROBE_MAX=30     snapshots per stall block (it re-arms after)
 *   KORRA_WAITPROBE_IDLE=60    heartbeat snapshot period in seconds (0 = off)
 */
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include "native32.h"
#include "recomp_types.h"          /* g_cur_func */

#define VA_FRAME_MGR 0x00E4D060u

#define WP_T      4096
#define WP_O       512
#define WP_SIG      96
#define WP_SEC       8              /* frame-rate history for the gate */

enum {
    K_NONE = 0, K_WAIT1, K_WAITN, K_SET, K_RESET, K_PULSE, K_REL, K_RELMUTEX,
    K_SIGWAIT, K_CREV, K_CRSEM, K_CRMUTEX, K_CRTHREAD, K_ENTERCS, K_LEAVECS
};

typedef struct {
    uint32_t tid;
    /* wait in flight; kind == 0 means none */
    uint32_t kind;
    uint32_t h;          /* handle, CS address, or wait-multiple array VA */
    uint32_t hcount;     /* wait-multiple count */
    uint32_t waitall;
    uint32_t to;
    uint32_t caller;
    uint64_t ms;
    /* the last completed one, kept so a thread that timed out is not "lost" */
    uint32_t last_kind;
    uint32_t last_h;
    uint32_t last_caller;
    uint32_t last_ret;
    uint64_t last_ms;
} wp_t;

typedef struct {
    uint32_t h;
    uint32_t kind;
    uint32_t creator;
    uint32_t flags;
    uint32_t nset;
    uint32_t last_tid;
    uint32_t last_caller;
    uint32_t last_kind;
    uint32_t last_ret;
    uint64_t last_ms;
} wp_o;

typedef struct {
    uint32_t tid, kind, h, count, caller, ret;
    uint64_t ms;
} wp_sig;

static wp_t   g_t[WP_T];
static wp_o   g_o[WP_O];
static wp_sig g_sig[WP_SIG];
static volatile uint32_t g_sig_seq;
static volatile LONG g_wait_entries;
static volatile LONG g_distinct_obj;

static int      g_on;
static uint32_t g_stall_ms = 10000;
static uint32_t g_stall_fps = 2;
static uint32_t g_max_snap = 30;
static uint32_t g_idle_s = 60;

static uint64_t g_t0;

static native32_pre_hook_t  g_prev_pre;
static native32_post_hook_t g_prev_post;

static __declspec(thread) int t_pend;      /* 1 while this thread is in wp_pre */
static __declspec(thread) int t_depth;

/* ------------------------------------------------------------------ utils */
static uint64_t now_ms(void)
{
    LARGE_INTEGER f, t;
    if (!g_t0) {
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&t);
        g_t0 = (uint64_t)t.QuadPart;
        return 0;
    }
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    if (!f.QuadPart) return 0;
    return (uint64_t)((t.QuadPart - (LONGLONG)g_t0) * 1000 / f.QuadPart);
}

/* One line, one write: the census lines used to interleave with their own
 * prefix when a probe printed in several calls (AGENTS 2026-11-21). */
static void pline(const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    int n;
    va_start(ap, fmt);
    n = _vsnprintf(buf, sizeof buf - 2, fmt, ap);
    va_end(ap);
    if (n < 0) n = (int)strlen(buf);
    if (n > (int)sizeof buf - 2) n = (int)sizeof buf - 2;
    buf[n++] = '\n';
    buf[n] = 0;
    fwrite(buf, 1, (size_t)n, stderr);
    fflush(stderr);
}

static int readable(uint32_t va, size_t n)
{
    MEMORY_BASIC_INFORMATION mbi;
    if (!va || va + n < va) return 0;
    if (!VirtualQuery((const void *)(uintptr_t)va, &mbi, sizeof mbi)) return 0;
    if (mbi.State != MEM_COMMIT) return 0;
    if ((DWORD)mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return 0;
    return (uint32_t)(uintptr_t)mbi.BaseAddress + mbi.RegionSize >= va + n;
}

static uint32_t rd32(uint32_t va)
{
    return readable(va, 4) ? *(const volatile uint32_t *)(uintptr_t)va : 0;
}

/* "ntdll.dll+0x7837C", "host+0x1A2B3", or "00000000" when unmapped.
 *
 * The host exe is linked at 0x60000000, but the wow64 system DLLs are mapped
 * above 0x70000000 too (measured: ntdll at 0x77680000), so a range test is not
 * enough: compare the containing module with the process's own module. */
static const char *addr_label(uint32_t va, char *buf, size_t cap)
{
    MEMORY_BASIC_INFORMATION mbi;
    char path[MAX_PATH];
    const char *slash;
    if (!va) {
        _snprintf(buf, cap, "-");
        buf[cap - 1] = 0;
        return buf;
    }
    if (!VirtualQuery((const void *)(uintptr_t)va, &mbi, sizeof mbi) || !mbi.AllocationBase) {
        _snprintf(buf, cap, "%08X", va);
        buf[cap - 1] = 0;
        return buf;
    }
    if ((HMODULE)mbi.AllocationBase == GetModuleHandleA(NULL)) {
        _snprintf(buf, cap, "host+0x%X", (unsigned)(va - (uint32_t)(uintptr_t)mbi.AllocationBase));
        buf[cap - 1] = 0;
        return buf;
    }
    if (!GetModuleFileNameA((HMODULE)mbi.AllocationBase, path, MAX_PATH)) {
        _snprintf(buf, cap, "%08X", va);
        buf[cap - 1] = 0;
        return buf;
    }
    slash = strrchr(path, '\\');
    slash = slash ? slash + 1 : path;
    _snprintf(buf, cap, "%s+0x%X", slash,
              (unsigned)(va - (uint32_t)(uintptr_t)mbi.AllocationBase));
    buf[cap - 1] = 0;
    return buf;
}

/* ------------------------------------------------------------- classify */
static const char *name_of(uint32_t target)
{
    const char *nm = native32_name(target);
    const char *bang;
    if (!nm) return NULL;
    bang = strchr(nm, '!');
    return bang ? bang + 1 : nm;
}

/* Direct-mapped: the hook runs on every bridged call (~2,000 a frame), so after
 * the first sighting this is one array read. */
static uint32_t kind_of(uint32_t target)
{
    static uint32_t tag[8192], kind[8192];
    uint32_t idx = (target >> 2) & 8191u;
    const char *nm;
    uint32_t k = 0;
    if (tag[idx] == target && target) return kind[idx];
    nm = name_of(target);
    if (nm) {
        if (!strcmp(nm, "WaitForSingleObject") || !strcmp(nm, "WaitForSingleObjectEx")) k = K_WAIT1;
        else if (!strcmp(nm, "WaitForMultipleObjects") || !strcmp(nm, "WaitForMultipleObjectsEx")) k = K_WAITN;
        else if (!strcmp(nm, "SetEvent"))            k = K_SET;
        else if (!strcmp(nm, "ResetEvent"))          k = K_RESET;
        else if (!strcmp(nm, "PulseEvent"))          k = K_PULSE;
        else if (!strcmp(nm, "ReleaseSemaphore"))    k = K_REL;
        else if (!strcmp(nm, "ReleaseMutex"))        k = K_RELMUTEX;
        else if (!strcmp(nm, "SignalObjectAndWait")) k = K_SIGWAIT;
        else if (!strcmp(nm, "CreateEventA") || !strcmp(nm, "CreateEventW")) k = K_CREV;
        else if (!strcmp(nm, "CreateSemaphoreA") || !strcmp(nm, "CreateSemaphoreW")) k = K_CRSEM;
        else if (!strcmp(nm, "CreateMutexA") || !strcmp(nm, "CreateMutexW")) k = K_CRMUTEX;
        else if (!strcmp(nm, "CreateThread"))        k = K_CRTHREAD;
        else if (!strcmp(nm, "EnterCriticalSection")) k = K_ENTERCS;
        else if (!strcmp(nm, "LeaveCriticalSection")) k = K_LEAVECS;
    }
    tag[idx] = target;
    kind[idx] = k;
    return k;
}

static const char *kind_name(uint32_t k)
{
    switch (k) {
    case K_WAIT1:     return "WaitForSingleObject";
    case K_WAITN:     return "WaitForMultipleObjects";
    case K_SET:       return "SetEvent";
    case K_RESET:     return "ResetEvent";
    case K_PULSE:     return "PulseEvent";
    case K_REL:       return "ReleaseSemaphore";
    case K_RELMUTEX:  return "ReleaseMutex";
    case K_SIGWAIT:   return "SignalObjectAndWait";
    case K_CREV:      return "CreateEvent";
    case K_CRSEM:     return "CreateSemaphore";
    case K_CRMUTEX:   return "CreateMutex";
    case K_CRTHREAD:  return "CreateThread";
    case K_ENTERCS:   return "EnterCriticalSection";
    case K_LEAVECS:   return "LeaveCriticalSection";
    default:          return "?";
    }
}

static int is_wait(uint32_t k)
{
    return k == K_WAIT1 || k == K_WAITN || k == K_SIGWAIT || k == K_ENTERCS;
}
static int is_signal(uint32_t k)
{
    return k == K_SET || k == K_RESET || k == K_PULSE || k == K_REL ||
           k == K_RELMUTEX;
}
static int is_create(uint32_t k)
{
    return k == K_CREV || k == K_CRSEM || k == K_CRMUTEX || k == K_CRTHREAD;
}

/* ---------------------------------------------------------------- tables */
static wp_t *th_slot(uint32_t tid)
{
    wp_t *s = &g_t[tid & (WP_T - 1)];
    if (s->tid != tid) {
        memset(s, 0, sizeof *s);
        s->tid = tid;
    }
    return s;
}

static wp_t *th_find(uint32_t tid)
{
    wp_t *s = &g_t[tid & (WP_T - 1)];
    return s->tid == tid ? s : NULL;
}

static wp_o *obj_slot(uint32_t h, int create)
{
    int i, free_i = -1;
    if (!h) return NULL;
    for (i = 0; i < WP_O; i++) {
        if (g_o[i].h == h) return &g_o[i];
        if (!g_o[i].h && free_i < 0) free_i = i;
    }
    if (!create || free_i < 0) return NULL;
    memset(&g_o[free_i], 0, sizeof g_o[free_i]);
    g_o[free_i].h = h;
    InterlockedIncrement(&g_distinct_obj);
    return &g_o[free_i];
}

/* ---------------------------------------------------------------- hooks */
static void wp_pre(uint32_t target, uint32_t *args)
{
    uint32_t k, tid;
    wp_t *s;

    if (t_depth) return;              /* a hook cycle: run once */
    t_depth++;
    t_pend = 0;
    if (g_prev_pre) g_prev_pre(target, args);

    if (!g_on) { t_depth--; return; }
    k = kind_of(target);
    if (!k) { t_depth--; return; }

    tid = GetCurrentThreadId();
    s = th_slot(tid);
    s->kind = k;
    s->caller = g_cur_func;
    s->ms = now_ms();
    s->h = 0;
    s->hcount = 0;
    s->waitall = 0;
    s->to = 0;

    if (k == K_WAIT1) {
        s->h = args[0];
        s->to = args[1];
    } else if (k == K_WAITN) {
        s->hcount = args[0];
        s->h = args[1];               /* guest handle array */
        s->waitall = args[2];
        s->to = args[3];
    } else if (k == K_SIGWAIT) {
        s->h = args[2];               /* the object it waits on */
        s->to = args[3];
    } else if (k == K_ENTERCS) {
        s->h = args[0];               /* the RTL_CRITICAL_SECTION */
    } else if (is_signal(k) || is_create(k) || k == K_LEAVECS) {
        s->h = args[0];
        if (k == K_REL) s->to = args[1];    /* release count */
    }
    if (is_wait(k)) InterlockedIncrement((volatile LONG *)&g_wait_entries);
    t_pend = 1;
    t_depth--;
}

static void wp_post(uint32_t target, const uint32_t *args, uint32_t ret)
{
    uint32_t k;
    wp_t *s;
    wp_o *o;

    if (t_depth) return;
    t_depth++;
    if (g_prev_post) g_prev_post(target, args, ret);

    if (!g_on) { t_depth--; return; }
    if (!t_pend) { t_depth--; return; }
    t_pend = 0;

    s = th_find(GetCurrentThreadId());
    if (!s || !s->kind) { t_depth--; return; }
    k = s->kind;

    if (is_create(k)) {
        if (ret) {
            o = obj_slot(ret, 1);
            if (o) {
                o->kind = k;
                o->creator = s->caller;
                o->flags = s->h;      /* CreateEvent flags / initial count */
            }
        }
    } else if (is_signal(k)) {
        o = obj_slot(s->h, 0);
        if (o) {
            uint32_t i;
            o->nset++;
            o->last_tid = s->tid;
            o->last_caller = s->caller;
            o->last_kind = k;
            o->last_ret = ret;
            o->last_ms = now_ms();
            i = (uint32_t)InterlockedIncrement((volatile LONG *)&g_sig_seq) - 1;
            g_sig[i % WP_SIG].tid = s->tid;
            g_sig[i % WP_SIG].kind = k;
            g_sig[i % WP_SIG].h = s->h;
            g_sig[i % WP_SIG].count = s->to;
            g_sig[i % WP_SIG].caller = s->caller;
            g_sig[i % WP_SIG].ret = ret;
            g_sig[i % WP_SIG].ms = now_ms();
        }
    }

    s->last_kind = k;
    s->last_h = s->h;
    s->last_caller = s->caller;
    s->last_ret = ret;
    s->last_ms = now_ms();
    s->kind = 0;
    t_depth--;
}

/* ------------------------------------------------------- object identity */
typedef long wp_ntstatus;
typedef struct { USHORT Length, MaximumLength; PWSTR Buffer; } wp_ustr;
typedef struct { wp_ustr TypeName; ULONG a, b, c, d, e, f; } wp_objtype;
typedef struct { LONG EventType, EventState; } wp_evt;
typedef struct { LONG Count, Max; } wp_sem;
typedef struct { LONG Count; BOOLEAN OwnedByCaller, Abandoned; } wp_mut;

static wp_ntstatus (WINAPI *pNtQueryObject)(HANDLE, ULONG, PVOID, ULONG, PULONG);
static wp_ntstatus (WINAPI *pNtQueryEvent)(HANDLE, ULONG, PVOID, ULONG, PULONG);
static wp_ntstatus (WINAPI *pNtQuerySemaphore)(HANDLE, ULONG, PVOID, ULONG, PULONG);
static wp_ntstatus (WINAPI *pNtQueryMutant)(HANDLE, ULONG, PVOID, ULONG, PULONG);

static void load_nt(void)
{
    HMODULE n = GetModuleHandleA("ntdll.dll");
    if (!n) return;
    pNtQueryObject = (wp_ntstatus (WINAPI *)(HANDLE, ULONG, PVOID, ULONG, PULONG))
        GetProcAddress(n, "NtQueryObject");
    pNtQueryEvent = (wp_ntstatus (WINAPI *)(HANDLE, ULONG, PVOID, ULONG, PULONG))
        GetProcAddress(n, "NtQueryEvent");
    pNtQuerySemaphore = (wp_ntstatus (WINAPI *)(HANDLE, ULONG, PVOID, ULONG, PULONG))
        GetProcAddress(n, "NtQuerySemaphore");
    pNtQueryMutant = (wp_ntstatus (WINAPI *)(HANDLE, ULONG, PVOID, ULONG, PULONG))
        GetProcAddress(n, "NtQueryMutant");
}

/* "Event(auto-reset,signaled)" / "Semaphore(count=0,max=4)" / "?", after the
 * handle's real type - the object's *kind* is what says whether a missing post
 * is a lost SetEvent (auto-reset event), an exhausted count (semaphore) or a
 * never-released owner (mutant). */
static const char *obj_state(uint32_t h, char *buf, size_t cap)
{
    char type[48];
    ULONG need = 0;
    const char *nm = NULL;

    type[0] = 0;
    if (!h) { _snprintf(buf, cap, "-"); buf[cap - 1] = 0; return buf; }
    if (pNtQueryObject) {
        unsigned char raw[256];
        wp_objtype *ot = (wp_objtype *)raw;
        memset(raw, 0, sizeof raw);
        if (pNtQueryObject((HANDLE)(uintptr_t)h, 2 /*ObjectTypeInformation*/,
                           raw, sizeof raw, &need) == 0 && ot->TypeName.Buffer) {
            size_t n = ot->TypeName.Length / sizeof(WCHAR);
            size_t i;
            if (n > sizeof type - 1) n = sizeof type - 1;
            for (i = 0; i < n; i++) type[i] = (char)ot->TypeName.Buffer[i];
            type[n] = 0;
            nm = type;
        }
    }
    if (nm && !_stricmp(nm, "Event") && pNtQueryEvent) {
        wp_evt e;
        memset(&e, 0, sizeof e);
        if (pNtQueryEvent((HANDLE)(uintptr_t)h, 0, &e, sizeof e, &need) == 0) {
            _snprintf(buf, cap, "Event(%s,%s)", e.EventType ? "auto-reset" : "manual-reset",
                      e.EventState ? "SIGNALED" : "not-signaled");
            buf[cap - 1] = 0;
            return buf;
        }
    }
    if (nm && !_stricmp(nm, "Semaphore") && pNtQuerySemaphore) {
        wp_sem s;
        memset(&s, 0, sizeof s);
        if (pNtQuerySemaphore((HANDLE)(uintptr_t)h, 0, &s, sizeof s, &need) == 0) {
            _snprintf(buf, cap, "Semaphore(count=%ld,max=%ld)", s.Count, s.Max);
            buf[cap - 1] = 0;
            return buf;
        }
    }
    if (nm && !_stricmp(nm, "Mutant") && pNtQueryMutant) {
        wp_mut m;
        memset(&m, 0, sizeof m);
        if (pNtQueryMutant((HANDLE)(uintptr_t)h, 0, &m, sizeof m, &need) == 0) {
            _snprintf(buf, cap, "Mutant(count=%ld,owned=%d)", m.Count, (int)m.OwnedByCaller);
            buf[cap - 1] = 0;
            return buf;
        }
    }
    if (nm) {
        _snprintf(buf, cap, "%s", nm);
        buf[cap - 1] = 0;
        return buf;
    }
    _snprintf(buf, cap, "h=%08X", h);
    buf[cap - 1] = 0;
    return buf;
}

/* ---------------------------------------------------------------- census */
static uint32_t thread_eip(HANDLE h, DWORD tid)
{
    CONTEXT ctx;
    DWORD eip = 0;
    if (!h || tid == GetCurrentThreadId()) return 0;
    if (SuspendThread(h) == (DWORD)-1) return 0;
    memset(&ctx, 0, sizeof ctx);
    ctx.ContextFlags = CONTEXT_CONTROL;
    if (GetThreadContext(h, &ctx)) eip = (DWORD)ctx.Eip;
    ResumeThread(h);
    return (uint32_t)eip;
}

/* The RTL_CRITICAL_SECTION's own words: DebugInfo, LockCount, RecursionCount,
 * OwningThread, LockSemaphore, SpinCount (32-bit layout). OwningThread is the
 * engine's answer to "who holds this section". */
static uint32_t cs_owner(uint32_t cs, uint32_t *recursion, int32_t *lockcount)
{
    if (recursion) *recursion = rd32(cs + 0x8);
    if (lockcount) *lockcount = (int32_t)rd32(cs + 0x4);
    return rd32(cs + 0xC);
}

static void describe_wait(const wp_t *s, char *buf, size_t cap)
{
    char lab[96];
    if (!s || !s->kind) {
        _snprintf(buf, cap, "-");
        buf[cap - 1] = 0;
        return;
    }
    if (s->kind == K_WAITN) {
        uint32_t i, n = s->hcount;
        int off;
        if (n > 6) n = 6;
        off = _snprintf(buf, cap, "%s n=%u%s to=%08X caller=%08X age=%llums [",
                        kind_name(s->kind), s->hcount, s->waitall ? " all" : "",
                        s->to, s->caller, (unsigned long long)(now_ms() - s->ms));
        for (i = 0; i < n && off > 0 && off < (int)cap - 12; i++) {
            uint32_t hv = readable(s->h + 4 * i, 4) ?
                          *(const uint32_t *)(uintptr_t)(s->h + 4 * i) : 0xFFFFFFFFu;
            off += _snprintf(buf + off, cap - off, "%s%08X", i ? " " : "", hv);
        }
        if (off > 0 && off < (int)cap - 2) {
            _snprintf(buf + off, cap - off, "]");
            buf[cap - 1] = 0;
        }
        return;
    }
    _snprintf(buf, cap, "%s h=%08X to=%08X caller=%08X age=%llums",
              kind_name(s->kind), s->h, s->to, s->caller,
              (unsigned long long)(now_ms() - s->ms));
    buf[cap - 1] = 0;
    (void)lab;
}

static void snapshot(const char *why, uint32_t zero_run, uint32_t fps_last,
                     uint32_t t58, uint32_t t5c)
{
    HANDLE snap;
    THREADENTRY32 te;
    DWORD me = GetCurrentThreadId();
    uint32_t printed = 0, handles[48];
    uint32_t ntids = 0;
    int i;

    pline("[wp] t=%.1fs state=%s zero=%us frames/s=%u threads=%u tick=%08X/%08X",
          now_ms() / 1000.0, why, zero_run, fps_last, printed, t58, t5c);

    /* every thread in the process, with the bridged wait it is in (if any) */
    snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        te.dwSize = sizeof te;
        if (Thread32First(snap, &te)) {
            do {
                HANDLE h;
                uint32_t eip;
                char lab[96], wbuf[192];
                wp_t *s;
                if (te.th32OwnerProcessID != GetCurrentProcessId()) continue;
                if (te.th32ThreadID == me) continue;
                h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE,
                               te.th32ThreadID);
                if (!h) continue;
                eip = thread_eip(h, te.th32ThreadID);
                CloseHandle(h);
                if (ntids < 48) handles[ntids++] = te.th32ThreadID;
                s = th_find(te.th32ThreadID);
                describe_wait(s, wbuf, sizeof wbuf);
                pline("[wp]  th %-6u %-24s | %s", (unsigned)te.th32ThreadID,
                      addr_label(eip, lab, sizeof lab), wbuf);
                printed++;
            } while (printed < 64 && Thread32Next(snap, &te));
        }
        CloseHandle(snap);
    }

    /* objects something is waiting on: type, state, creator, last post */
    for (i = 0; i < WP_O; i++) {
        char st[64];
        uint32_t j;
        int waited = 0;
        if (!g_o[i].h) continue;
        for (j = 0; j < ntids; j++) {
            wp_t *s = th_find(handles[j]);
            if (s && (s->kind == K_WAIT1 || s->kind == K_SIGWAIT) && s->h == g_o[i].h) {
                waited = 1; break;
            }
        }
        if (!waited && !g_o[i].nset) continue;
        pline("[wp]  obj %08X %-28s ops=%u last=%s tid=%u caller=%08X %llums ago"
              " (created by %08X, kind=%s flags=%08X)",
              g_o[i].h, obj_state(g_o[i].h, st, sizeof st), g_o[i].nset,
              kind_name(g_o[i].last_kind), g_o[i].last_tid, g_o[i].last_caller,
              g_o[i].last_ms ? (unsigned long long)(now_ms() - g_o[i].last_ms) : 0ULL,
              g_o[i].creator, kind_name(g_o[i].kind), g_o[i].flags);
    }

    /* critical sections a thread is blocked entering, and their real owner */
    for (i = 0; i < (int)ntids; i++) {
        wp_t *s = th_find(handles[i]);
        uint32_t owner, rec = 0;
        int32_t lockcount = 0;
        wp_t *os;
        char wbuf[192];
        if (!s || s->kind != K_ENTERCS) continue;
        owner = cs_owner(s->h, &rec, &lockcount);
        os = owner ? th_find(owner) : NULL;
        describe_wait(os, wbuf, sizeof wbuf);
        pline("[wp]  cs  %08X owner=%u recursion=%u lockcount=%d | blocked th %u"
              " caller=%08X age=%llums | owner waits: %s",
              s->h, owner, rec, (int)lockcount, s->tid, s->caller,
              (unsigned long long)(now_ms() - s->ms), wbuf);
    }

    /* the last few signals, newest first: a post that went nowhere is one whose
     * count went up while its waiter's age kept growing */
    {
        uint32_t n = g_sig_seq, start = (n > 10) ? n - 10 : 0, k;
        for (k = n; k > start; k--) {
            wp_sig *r = &g_sig[(k - 1) % WP_SIG];
            pline("[wp]  sig %08X %-18s tid=%u caller=%08X count=%u -> %08X %llums ago",
                  r->h, kind_name(r->kind), r->tid, r->caller, r->count, r->ret,
                  r->ms ? (unsigned long long)(now_ms() - r->ms) : 0ULL);
        }
    }
    pline("[wp]  (wait entries=%u, signals=%u, distinct objects=%u)",
          (unsigned)g_wait_entries, (unsigned)g_sig_seq, (unsigned)g_distinct_obj);
}

/* ---------------------------------------------------------------- sampler */
static DWORD WINAPI wp_thread(LPVOID param)
{
    uint32_t tick_prev = 0, have_prev = 0;
    uint64_t win_start = now_ms();
    uint32_t win_frames = 0;
    uint32_t zero_run = 0, in_block = 0, block_snaps = 0;
    uint64_t next_idle = now_ms() + (uint64_t)g_idle_s * 1000;

    (void)param;
    load_nt();
    for (;;) {
        uint32_t mgr, t58, t5c, tick = 0;
        uint64_t now;
        Sleep(100);
        now = now_ms();
        mgr = rd32(VA_FRAME_MGR);
        t58 = mgr ? rd32(mgr + 0x58) : 0;
        t5c = mgr ? rd32(mgr + 0x5C) : 0;
        if (mgr && mgr != 0xFFFFFFFFu && readable(mgr, 0x60)) tick = t5c;
        /* count *changes*, the way thread_probe does: the word is a frame
         * counter whose step is not guaranteed to be 1 (and may wrap). */
        if (have_prev && tick != tick_prev) win_frames++;
        tick_prev = tick;
        have_prev = 1;
        if (now - win_start < 1000) continue;

        /* one-second window closed */
        win_start += 1000;
        {
            uint32_t fps = win_frames;
            win_frames = 0;
            if (fps <= g_stall_fps) zero_run++;
            else zero_run = 0;

            if (zero_run * 1000u >= g_stall_ms) {
                if (!in_block) { in_block = 1; block_snaps = 0; }
                if (block_snaps < g_max_snap) {
                    block_snaps++;
                    snapshot("STALL", zero_run, fps, t58, t5c);
                } else if (block_snaps == g_max_snap) {
                    block_snaps++;
                    pline("[wp] t=%.1fs STALL block printed %u snapshots; re-arms when"
                          " the frame rate recovers", now_ms() / 1000.0, g_max_snap);
                }
            } else {
                if (in_block) {
                    pline("[wp] t=%.1fs stall block ended (frames/s=%u)",
                          now_ms() / 1000.0, fps);
                    in_block = 0;
                }
                if (g_idle_s && now >= next_idle) {
                    next_idle = now + (uint64_t)g_idle_s * 1000;
                    snapshot("heartbeat", 0, fps, t58, t5c);
                }
            }
        }
    }
    return 0;
}

/* ---------------------------------------------------------------- init */
void korra_wait_probe_init(void)
{
    const char *s;
    if (!getenv("KORRA_WAITPROBE")) return;
    g_on = 1;
    s = getenv("KORRA_WAITPROBE_MS");   if (s) g_stall_ms = (uint32_t)strtoul(s, NULL, 0);
    s = getenv("KORRA_WAITPROBE_FPS");  if (s) g_stall_fps = (uint32_t)strtoul(s, NULL, 0);
    s = getenv("KORRA_WAITPROBE_MAX");  if (s) g_max_snap = (uint32_t)strtoul(s, NULL, 0);
    s = getenv("KORRA_WAITPROBE_IDLE"); if (s) g_idle_s = (uint32_t)strtoul(s, NULL, 0);
    if (g_max_snap == 0) g_max_snap = 1;

    now_ms();
    g_prev_pre = native32_pre_hook;
    g_prev_post = native32_post_hook;
    native32_pre_hook = wp_pre;
    native32_post_hook = wp_post;
    pline("[wp] wait probe on (stall %ums at <=%u frames/s, max %u snapshots,"
          " heartbeat %us; chained over %s/%s)", g_stall_ms, g_stall_fps,
          g_max_snap, g_idle_s, g_prev_pre ? "pre" : "none",
          g_prev_post ? "post" : "none");
    if (!CreateThread(NULL, 0, wp_thread, NULL, 0, NULL))
        pline("[wp] sampler thread failed");
}
