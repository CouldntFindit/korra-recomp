/* Frame-pacing hints, resolved at runtime.
 *
 * Two mechanisms, both optional and both present in the reference ports:
 *
 *  1. ADPF (Android Dynamic Performance Framework): a hint session that tells
 *     the platform the frame deadline and how long this frame actually took,
 *     which is what pulls the CPU governor out of its slow state. Available
 *     from API 33 (libandroid.so), so it is dlsym'd rather than linked.
 *  2. ANativeWindow_setFrameRate: API 30, tells the compositor the desired
 *     refresh rate (a 60 Hz game on a 120 Hz panel otherwise runs the panel at
 *     120 and fights the limiter).
 *
 * The deadline is the port's capped rate (debug.korra.fps, default 30, the same
 * property src/host_android/fps_cap_android.c applies to the engine), not a
 * hard-coded 60: hinting 60 while the port runs at 30 lets the panel and the
 * governor chase a frame the port never asked for.
 *
 * The work duration is reported by the *guest's* frame, not by the shell's
 * 16 ms poll: the shell loop's own body is microseconds, and reporting that
 * would tell the platform the app finishes instantly. src/host_android's frame
 * probe calls korra_perf_guest_frame() once per Present with the real frame
 * time.
 *
 * Neither mechanism is on the shell's per-tick path. The frame-rate hint is a
 * property of the *window*, so it is applied when the window is bound
 * (jni_bridge's APP_CMD_INIT_WINDOW) and only again when the window or the
 * rate changes. ADPF is the other way round: a session names the threads it
 * covers, and the platform rejects reports from a thread the session does not
 * list - this file's init runs on the shell thread while the reports come from
 * the render thread. The session is therefore created on the first call from
 * the reporting thread (once), and after a create or a report fails the
 * mechanism is switched off for the run instead of being retried per frame.
 */
#include "korra_android.h"

#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/system_properties.h>
#include <unistd.h>

typedef struct APerformanceHintManager APerformanceHintManager;
typedef struct APerformanceHintSession APerformanceHintSession;

typedef APerformanceHintManager* (*get_manager_fn)(void);
typedef APerformanceHintSession* (*create_session_fn)(APerformanceHintManager*, const int32_t*,
                                                      size_t, int64_t);
typedef int (*report_actual_fn)(APerformanceHintSession*, int64_t);
typedef int (*set_threads_fn)(APerformanceHintSession*, const int32_t*, size_t);
typedef int32_t (*set_frame_rate_fn)(void* window, float fps, int8_t compatibility);

static get_manager_fn get_manager;
static create_session_fn create_session;
static report_actual_fn report_actual;
static set_threads_fn set_threads;
static set_frame_rate_fn set_frame_rate;
static APerformanceHintManager* manager;    /* for the lazy session create */
static APerformanceHintSession* session;
static int32_t session_tid;                 /* the thread the session names */
static int session_off;                     /* create or report failed: not retried */
static int foreign_tid_logged;
static int initialised;
static long long target_ns = 33333333LL;   /* 30 fps: the port's default */
static float hinted_fps = 30.0f;
static void* applied_window;                /* last window the rate went to */
static float applied_fps;

/* The rate the port asks for and the hints follow. Property first, so a run can
 * ask for the engine's 60 (debug.korra.fps=60) or an uncapped probe (0). */
long long korra_perf_target_ns(void) {
    if (!initialised) {
        char v[PROP_VALUE_MAX] = {0};
        long fps = 30;
        __system_property_get("debug.korra.fps", v);
        if (v[0]) fps = strtol(v, NULL, 0);
        if (fps <= 0 || fps > 240) fps = 30;
        target_ns = 1000000000LL / fps;
        hinted_fps = (float)fps;
    }
    return target_ns;
}

void korra_perf_init(void) {
    if (initialised) {
        return;
    }
    initialised = 1;
    korra_perf_target_ns();

    void* lib = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
    if (lib) {
        get_manager = (get_manager_fn)dlsym(lib, "APerformanceHint_getManager");
        create_session = (create_session_fn)dlsym(lib, "APerformanceHint_createSession");
        report_actual = (report_actual_fn)dlsym(lib, "APerformanceHint_reportActualWorkDuration");
        set_threads = (set_threads_fn)dlsym(lib, "APerformanceHint_setThreads");
        set_frame_rate = (set_frame_rate_fn)dlsym(lib, "ANativeWindow_setFrameRate");
    }

    if (get_manager && create_session) {
        /* The manager is fetched here; the session deliberately is not. A
         * session names the threads it covers, and the thread whose work is
         * worth reporting is the guest's render thread (see
         * korra_perf_guest_frame), which does not exist yet: this runs on the
         * shell thread. A session created here would name the shell thread and
         * reject every report from the render thread - which is what the old
         * code did, once per Present. */
        manager = get_manager();
    }
    korra_logv("perf: adpf=%s setFrameRate=%s session=%s target=%.1fms (%.0ffps)",
               get_manager && create_session ? "yes" : "no",
               set_frame_rate ? "yes" : "no",
               manager && report_actual ? "lazy" : "no",
               (double)target_ns / 1e6, (double)hinted_fps);
}

/* Applies the compositor's frame-rate hint to a window. Called from the shell
 * when the window is bound (jni_bridge.cpp, APP_CMD_INIT_WINDOW) and with NULL
 * when it goes away (APP_CMD_TERM_WINDOW), never per frame: setFrameRate sets
 * state on the window's producer, so repeating it every 16 ms only adds a
 * binder-side no-op. work_ns is accepted for the historical signature and is
 * not used - the shell tick's body is microseconds and is not a frame. */
void korra_perf_frame(void* native_window, long long work_ns, long long target) {
    (void)work_ns;
    if (!native_window) {
        /* The window is gone: forget what it was told so the next bind applies
         * the rate again even if the same ANativeWindow comes back. */
        applied_window = NULL;
        applied_fps = 0.0f;
        return;
    }
    /* The caller passes the port's deadline (korra_perf_target_ns), so a rate
     * change re-applies; the same 1..240 range korra_perf_target_ns accepts. */
    if (target > 0) {
        float fps = 1000000000.0f / (float)target;
        if (fps >= 1.0f && fps <= 240.0f) hinted_fps = fps;
    }
    if (!set_frame_rate) return;
    if (native_window == applied_window && hinted_fps == applied_fps) return;
    if (set_frame_rate(native_window, hinted_fps, 0 /* ADAPTIVE */) == 0) {
        applied_window = native_window;
        applied_fps = hinted_fps;
        korra_logv("perf: window frame rate %.2ffps (adaptive) on %p",
                   (double)hinted_fps, native_window);
    }
}

/* Called once per guest Present (src/host_android/frame_probe_android.c) with
 * the frame's wall time: the only number worth reporting, because it is the one
 * the player sees. Runs on the rendering thread, which is the thread the ADPF
 * session must name, so the session is created here on its first call. */
void korra_perf_guest_frame(long long work_ns) {
    if (session_off || work_ns <= 0) return;

    int32_t tid = (int32_t)gettid();
    if (!session) {
        if (!create_session || !report_actual || !manager) {
            session_off = 1;
            return;
        }
        session = create_session(manager, &tid, 1, target_ns);
        if (!session) {
            session_off = 1;   /* one attempt per run, never per frame */
            korra_logv("perf: adpf createSession failed on tid %d, hints off", (int)tid);
            return;
        }
        session_tid = tid;
        korra_logv("perf: adpf session on render tid %d (target %.1fms)",
                   (int)tid, (double)target_ns / 1e6);
    } else if (tid != session_tid) {
        /* A session covers the threads it was created with. Reports from any
         * other thread answer an error, so say it once instead of per frame. */
        if (!foreign_tid_logged) {
            foreign_tid_logged = 1;
            korra_logv("perf: adpf report from tid %d skipped (session binds %d)",
                       (int)tid, (int)session_tid);
        }
        return;
    }

    if (report_actual(session, (int64_t)work_ns) < 0) {
        session_off = 1;   /* the platform refused this session: stop calling */
        korra_logv("perf: adpf reportActualWorkDuration rejected on tid %d, hints off",
                   (int)tid);
    }
}

