# The Legend of Korra — native recompilation (PC → Windows / Android ARM64)

Static recompilation of the 2014 PC release of **The Legend of Korra**
(PlatinumGames / Activision, `LoK.exe`, x86-32, Direct3D 9) into portable C.

```
LoK.exe ──pcrecomp lift32──▶ generated C ──▶ Win32 compatibility runtime
        ──▶ Direct3D 9 (DXVK-Native / Vulkan) ──▶ Windows x86 and Android arm64
```

No emulator, no interpreter for the game's own code: every function of the
original binary is translated ahead of time, and this project supplies the host
side (Win32, D3D9 surface, XInput, XAudio2, CRI/Wwise audio, Steam stubs).

> **Work in progress.** The Windows path now boots, renders and plays: no Steam,
> text renders, and the first area runs at 39-58 fps (30 fps cap is the Android
> default). On Android, the S24 (Xclipse 940, stock driver) now reaches the
> title screen, main menu, intro cutscene and the tutorial area with working
> touch input, and the save path works. The first-area campaign measured 9.4 fps
> at the shipping 1 ms poll. A 2026-12-14 matched A/B on the S24 measured
> 15.30 fps (65.73 ms) on the opt-in wait queue against 9.98 fps (100.23 ms)
> on the shipping poll, but the queue arm crashed in 1 of 4 runs, so the queue
> stays out and the shipping defaults (`waitq=0`, `poolguard=0`, `fps=30`) are
> unchanged. 30 fps is not met and is deferred to M5 by owner decision. The
> milestone table and timeline below are the source of truth.

> **This repository contains no game content.** You must own and supply your own
> copy of the PC game. Builds are produced locally by each builder from their own
> files; nothing derived from the game binary is published here.

## Status

*Last updated 2026-12-14. Current focus: the performance block remains a staged, stability-gated program. The M3 gate was ticked on 28.11.2026 at the measured shipping rate; 30 fps is a target, not a promise, and is not met. The shipping defaults are unchanged: the 1 ms poll (`waitq=0`), `poolguard=0`, `fps=30`. On 2026-12-14 a matched HUD-window A/B on the S24 at `d49f21d` (window t=HUD+2..HUD+71, `perf=1 fps=30`, pool probes off) measured the shipping poll at 100.23 ms dt (9.98 fps) and the queue arm (`waitq=1` + `poolguard=1`) at 66.57 / 59.19 / 71.44 ms on three clean runs (mean 65.73 ms, 15.30 fps, 34.4 % lower dt, sleep 2.755, lock 2.82, blk 53.61, residual 5.568) - but a fourth queue run crashed about 62 s after the HUD with SIGSEGV in coalesce at `0x00829880` (args `2241B7F0 3F800000 3F800000`, same site and shape as the 2026-12-04 q5 crash), which `poolguard=1` did not prevent. Verdict: 3 clean + 1 crash at N=4 is a regime veto - the queue stays out and the measured win is not a shipping claim. Host-side fixes landed 2026-12-13 (`b3b950d` zero-hand-out denominators, `3b600ad` O(1) `obj_of`, `ede39a7` + `d49f21d` LockRect staging reuse with a hard 128 MiB bound and one-shot fallback, `91b9d70` + `13f4f2c` audio RT hygiene and atomic counters, `67f254f` waitdiag gate, `77b6e1b` + `836a105` ADPF render-tid bind and fps property ordering); none was measured, and every host table together remains only 2.7-2.9 % of bridged time. The owner also reports performance was "pretty good at some points" with "occasional graphical bugs"; that is an open report under investigation, not attributed to a cause. The Stage 2 spike is closed (no bridged host table under the machine lock, engine waits 97 % of bridged time); TLS step 1 was rejected (+6.5 ms, reverted); step 1b + bridge-dispatch + atomics (Korra-0012 + Korra-0013) are PASS on both hosts with the ticket held. The pool-header guard is on `main` default-off and proven on an injected fault only (natural qualification incomplete: 2 valid launches of an agreed 8, no natural `GUARD`), so it is not a fix. The lifecycle work is closed: HOME no longer kills the process, the WSI keeps one stable app window plus a bind generation, the D3D9 bridge answers the engine's device-lost/reset contract, and six runs resume with the pause menu (one early flake recorded). M4 is closed out for the host: the fill count is block-granular, the 6 ch huge finite values are committed engine hand-off, and the 6x2 downmix is destination-major; open: the stale-word origin, the CRI decode/submit ordering, the deferred movie-window underruns, and §9.4 4-6. All M3 rungs are recorded closed and the M3 gate was ticked by the owner on 28.11.2026.*

| Milestone | What it means | State |
|---|---|---|
| M0 | Environment, toolchain pin, repo bootstrap, PE gate | **done** (2026-11-19) |
| M1 | Seeds + function catalog + full lift to C | **done**: 37,327/37,327 functions, 0 lift failures — see [`docs/LIFT_REPORT.md`](docs/LIFT_REPORT.md) |
| M2 | Boots to the main menu on Windows (no Steam, silent, movies skipped) | **done (2026-11-20)** — boots without Steam, text renders, new game runs into the first area at 39-58 fps uncapped; the crash and missing-text defects had one cause (the lifter's `pcmpistri` flag model). Log: [`docs/FINDINGS.md`](docs/FINDINGS.md) |
| M3 | Boots and plays the first area on an Android arm64 device | **passed 2026-11-28 (owner's tick)** - on the S24: title screen, main menu, New Game, difficulty select and the intro cutscene render, touch → XInput works end-to-end, the save path is closed (2026-11-22), the shipping save set is closed (2026-11-25: `*.*` enumeration, `SystemData.dat` 16 B, Continue; slot/erase proven absent), the Windows SystemData oracle and the tutorial checkpoint autosave are closed (2026-11-26: left-stick injection, the `hap::HapSaveActionArea` write, Continue round-trip), the HOME/resume lifecycle and in-game pause menu are fixed (2026-11-26: stable app window, device-lost contract, six runs), post-cutscene stability is closed (2026-11-22), and the own-copy install is proven end to end (`docs/ANDROID_BRINGUP.md` §10.8): the picker opens on a fresh install, validation rejects a wrong folder before copying, 2.84 GB copies in 15-20 s with resume after a kill or a reboot, and the installed tree boots to the title. The functional rungs are closed; on 28.11.2026 the owner chose the shipping path (the 1 ms poll ships at the measured frame rate, 30 fps deferred) and ticked the gate at that measured rate |
| M4 | Audio: Wwise + CRI behind a host mixer | **both hosts feed the voice (2026-11-24), close-out 2026-11-26** - the engine keeps its Wwise/CRI mixer; the host supplies XAudio2 2.7 + WASAPI (Windows) and XAudio2 2.7 + AAudio (Android). The missing piece was the engine's `IXAudio2VoiceCallback` (`OnVoiceProcessingPassStart` = the feed, `OnBufferEnd` = the mixer credit); both shims invoke it from a worker thread with the same credit guard. Device: Hw voice fed from 152 ms, menu music continuous (RMS -30..-35 dBFS). Windows: voice fed from 655 ms, title/menu music from 66 s (peak -6.8..-27.6, RMS -24.9..-45.5 dBFS), 0 clipped frames in 8.35 M. The mix's 2^31 burst is quiet NaN in an uncommitted ring-slot tail; the host zeros only non-finite words (clipped frames 0.22 % -> 0.03 %, events 212 -> 5). Close-out: the Hw per-block count at `device+0x1E` is block-granular (only 0 or 1024, both hosts), so no sub-block host skip is licensed; the 6 ch huge finite values are committed engine frames (slice FNV unchanged at submit; Windows 0 bad samples in the same movies); the 6x2 downmix is applied destination-major (`57e730e`, imaging corrected, no gross level change). The device intro is the 2 ch Wwise mix (no 6 ch voice after the boot movies' 24.2 s; RMS -13..-35 dBFS). Open: where the stale words enter the engine's mix buffer, whether the 6 ch regions are a CRI decode/submit ordering effect, the movie-window underruns, and §9.4 4-6 - [`docs/audio.md`](docs/audio.md) 10.11 |
| M5 | Gameplay validation, framerate hooks, full playthrough | not started |

Parallel research tracks (each has its own document):

| Track | Scope | State |
|---|---|---|
| A | Audio stack inventory → the M4 spec | **done + independently confirmed** (44/44 assertions) — [`docs/audio.md`](docs/audio.md) |
| B | CPK archives + USM movies → M2.10 and optional movies | **done + independently confirmed** (45/45) — [`docs/assets.md`](docs/assets.md) |
| C | Ghidra subsystem triage → M2 hooks and M5 frame pacing | **done** — [`docs/quirks.md`](docs/quirks.md) |
| D | Host shims: `steam_api` + XAudio2 2.7 COM + WASAPI sink | **done**, selftest 60/60 - [`docs/xaudio2_callsites.md`](docs/xaudio2_callsites.md) |
| E | Publishing: mirror script, README/notices upkeep | **done** — [`docs/PUBLISHING.md`](docs/PUBLISHING.md) |

Exact toolchain pin and per-milestone findings: [`docs/TOOLCHAIN.md`](docs/TOOLCHAIN.md),
[`docs/FINDINGS.md`](docs/FINDINGS.md). Working rules for contributors and
agents: [`AGENTS.md`](AGENTS.md).

## Timeline

| Date | Milestone |
|---|---|
| 19.11.2026 | Project bootstrap: `LoK.exe` triaged (PE32 x86, no DRM), pcrecomp pinned as `korra-base`, the full binary lifted to portable C with zero lift failures; repository published as work-in-progress |
| 20.11.2026 | Windows gate (M2) passed: boots without Steam, text renders, the first area playable at 39-58 fps uncapped; lifter defects fixed on the way (`pcmpistri` flags, jump-table arms, Steam stats ABI) |
| 20.11.2026 | Android scaffold merged: GameActivity shell, SAF install flow, DXVK-native preparation, guest-memory window |
| 21.11.2026 | **First frame on the S24**: full graphics init over Vulkan — 191/191 imports bound, 37,327 functions dispatched, first `Present` with rendered content; fixed en route: emulated CPUID (Korra-0010), asset-pool teardown join, texture vtable slots, critical-section deadlock, object-table overflow, per-frame staging leak |
| 22.11.2026 | **Title screen, menu and cutscene on the S24**: touch→XInput drives title → menu → New Game → difficulty → intro cutscene; the last graphics blocker (an unimplemented cube-texture D3DX path that left the technique cache empty) fixed; 160 s / 8,664-frame runs, zero crashes. Next: the save path, then the first playable area |
| 22.11.2026 | **Save path closed on the S24**: the save device's path (`SHGetSpecialFolderPathA(CSIDL_PERSONAL)` + `Korra/`) now resolves to the directory the engine asked for instead of being re-homed under `GameData` - `files/game/Korra/GameData.dat` (7,856 bytes), New Game passes the save step into the intro cutscene, and the rofs boot notice the empty save directory caused is gone. The same probe on the Windows oracle agrees line for line |
| 22.11.2026 | **Post-cutscene stability on the S24**: the `reason=5` SIGABRT was a thread cap, not memory - a guest thread cost 4 MiB of the 256 MiB stack region, so the 65th guest thread aborted with no guest `[crash]` line (1.03 GB of the reported 1.2 GB RSS was Graphics/dmabuf; the native heap was 15 MB). A guest stack is now 1 MiB (the exe's own stack reserve) and returns to a free list when its thread ends. New Game walks the intro cutscene into the tutorial area, and the run survives 600 s with 72 live guest threads and 29 MiB of the stack region in use |
| 22.11.2026 | **Own-copy install (rung d) closed on the S24**: a fresh install opens the system folder picker by itself, validates that the picked folder is the game root (`LoK.exe` + `GameData\`) before copying a byte, and copies 820 files / 2.84 GB into internal storage in 15-20 s with progress and per-item timings. Interrupted copies resume by size-matched skip, including after a reboot (the persisted tree grant is re-checked); the installed tree boots to the title screen, the save path and Continue work in it, and the second launch goes straight into the game. The dev `run-as` path is unchanged |
| 23.11.2026 | **Audio on the S24**: the Android host answers `CLSID_XAudio2` with a real IXAudio2 2.7 device (`src/host_android/xaudio2_android.c`), mixes the engine's slices with the engine's own output matrix and hands them to AAudio (`src/host/aaudio_sink.c`). The CRI movie audio that was silent on the phone is audible and measured: peak -9.8 dBFS, RMS -27.7 dBFS, 0 AAudio xruns after boot. Three defects were found by measurement and fixed: a byte-swapped GUID field that made every XAudio2 request answer `REGDB_E_CLASSNOTREG`, a WAV dump whose header patch rewound the file each second, and a mix cursor that rewound into a buffer CRI had already been told it could refill. The Wwise voice is still unfed, and the break now has a call path: the Hw output device's prefill is gated on an *active* entry in the game's sound table (`0xCA2438`/`0xCA243C`), which stays inert (key 0) - `docs/audio.md` §10.9 |
| 23.11.2026 | **The Wwise voice is fed on the S24**: the missing caller was the engine's own `IXAudio2VoiceCallback` - slot 0 (`0x0088B440`, OnVoiceProcessingPassStart) tops the source voice up from the 8-slot ring, slot 4 (`0x0088B3F0`, OnBufferEnd) decrements the mixer's credit counter and wakes it. The Android shim now runs an XAudio2-style worker that delivers both, guarded by `credits > queued` (without the guard the guest loop submitted 8.7M buffers in 90 s). Measured: Hw voice fed from 152-418 ms, continuous menu music in the dump from 73 s to the New Game (RMS -30..-35 dBFS), and the route's held taps still reach the tutorial. The old "inert sound table" reading was wrong (key 0 selects the default device, cfg is stored after Init). Open: NaNs/huge floats in the Wwise mix make the sink report peak 186.6 dBFS / rms nan and clip 0.2-0.3 % of the dump; the 5.1 cutscene is not yet measured on device - `docs/audio.md` §10.9, `docs/FINDINGS.md` |
| 24.11.2026 | **M4 acceptance: parity and the burst** - the Windows shim invokes the engine's IXAudio2VoiceCallback like the Android one (slot 4 per retired buffer, slot 0 with the credit guard), so the oracle's Wwise voice is fed too: title/menu music from 66 s, 0 clipped frames of 8.35 M, selftest 60/60, docs/audio.md §9.4 test 2 measured instead of blocked. The mix's 2^31 burst is identified: quiet NaN in the *uncommitted tail* of a ring slot the engine rewrites while the host still mixes it (the slice's hash changes between submit and probe), which matches the engine's own saturating float-to-int limiter at `0x88A999` turning it into +/-2^31 (an inference from the instruction sequence and the exact numeric pair, not a traced data flow). The host now zeroes exactly the non-finite words - not PCM in the engine's own IEEE float format - and leaves every finite value alone: clipped frames 0.2223 % -> 0.0290 %, clip events 212 -> 5, 0 xruns; the intro cutscene is measured as the 2 ch Wwise mix (RMS -13..-35 dBFS) |
| 25.11.2026 | **Save completeness on the S24**: the save device's `<dir>/*.*` existence test was answered by a matcher that could not match `*.*` (nor any two-star mask), so a directory holding `GameData.dat` read as empty and every save re-created and rewrote it. The matcher now follows measured `FindFirstFileA` rules (case-insensitive, DOS `NAME.*` = `NAME`, bare `NAME.` = extensionless, second `*` usable) and sets the real last error; the device now logs `FindFirstFileExA ... -> first="GameData.dat"` where it logged `ERROR_FILE_NOT_FOUND`, and the Options menu's settings save wrote `SystemData.dat` (16 B, the original game's size) for the first time, with the next boot reading it (`last=0`). `SlotData_%d.dat` and the erase path are proven unreachable (the operation word is only ever 0/2/3) and no manual Save/Load/Delete UI exists. The Windows GameData save is measured; the Windows SystemData line is not, because the engine navigates menus on the left stick and the Windows pad stub exposes buttons only. Continue was re-run after the fix at the same call site (`first="GameData.dat"`, no `CreateDirectoryA`, `GameData.dat` 7,856 B, `flow=9`, non-black). Open: the Windows SystemData oracle and an autosave driven by gameplay progress (both closed on 26.11) |
| 26.11.2026 | **Save close-out: the Windows oracle and the tutorial checkpoint** - `src/host/xinput_stub.c` gained `KORRA_PAD_STICK` and optional left-stick fields on `KORRA_PAD_CMD`; a 150 ms pulse moves one menu item, so the Windows oracle walks Story → Options → Controller → Vibration ON → OFF and writes `GameData.dat` 7,856 B + `SystemData.dat` 16 B (next boot `last=0`; the `FindFirstFileExA` line now prints the real Windows dot entry `first="."`). On the device the tutorial's level-start checkpoint is `hap::HapSaveActionArea` (`0x64EB9C`, dispatcher `0x641150`, event `0x45ce422b`): the dispatcher's two `[icall] target=0064EA50` entries precede `[wlog] +00=3` and `WriteFile 7856`, and Continue opens the file, loads it and reaches the tutorial HUD. Slot/erase remain proven absent. Open: a mid-level progress checkpoint was not reached (481 s of active play, no second write) |
| 26.11.2026 | **M4 close-out: the fill boundary is block-granular and the downmix order was fixed** - the Hw device count at `device+0x1E` is `[mixer+0x424]` (0x400 = 1024) consumed by the fill `0x0088B510`; probed at every submit it is only ever **0 or the full 1024 frames** (S24 4604/2502, Windows 4102/2133 blocks), so the stale 491/533-NaN and 336/688-constant tails sit inside blocks the engine calls full and no host skip is licensed. The 6 ch movie voice's huge finite values are committed frames (slice FNV unchanged at submit; 24.649 s has all six channels contiguous with c2 at exactly 2000.0) and Windows plays the same movies with 0 bad samples and 0 clipped frames of 12.67 M against the device's 0.23 %. Both shims now apply the engine's 6x2 `SetOutputMatrix` destination-major (LFE had been at 1.0 into the right channel); A/B shows no gross level change (peaks within ~2.5 dB, RMS within ~1 dB); the imaging is now the engine's. Probe `d0ccc32`, fix `57e730e`, selftest 60/60 - [`docs/audio.md`](docs/audio.md) 10.11 |
| 26.11.2026 | **Backgrounding survives on the S24**: HOME used to kill the process. The shell destroys its `ANativeWindow` on `APP_CMD_TERM_WINDOW`, but DXVK's presenter still held the `VkSurfaceKHR` built from it, so the next `Present` failed (`SURFACE_LOST` -> `Failed to recreate swap chain`) and the bridge forwarded DXVK's `D3DERR_DEVICEREMOVED` (`0x88760870`), which the engine's Present wrapper does not handle: it returned 0 and the teardown released a still-referenced render object - SIGSEGV at guest `0x7524C0`, `reason=2 status=11`. The WSI now keeps one stable window token for the app plus a bind generation, and the D3D9 bridge answers the engine's own device-lost contract (`DEVICELOST` while there is no window, `DEVICENOTRESET` until `Reset` succeeds, `Present` never reaches DXVK while lost) with a catch at the bridge boundary so a DXVK exception can no longer terminate the process. Measured six times (20 s HOME in the final run): gameplay -> HOME -> resume -> gameplay, the pause menu opens before and after, same pid, force-stop `reason=10`, crash buffer empty, selftest 60/60; on the Windows oracle (real D3D9) the same engine's lost flag goes up on focus loss and the game survives. One earlier run (fix3) survived but presented nothing for the 50 s watched; it was not reproduced in the six recorded runs - [`docs/FINDINGS.md`](docs/FINDINGS.md) |
| 28.11.2026 | **Performance block closed for the shipping build**: the one-signal-one-waiter queue measured 85.8 ms but was reverted (a pre-existing pool-header fault, masked by the 1 ms poll, reproduces 1/13 launches without it); the port ships at the measured frame rate; 30 fps is deferred. |
| 28.11.2026 | **M3 gate ticked (owner)**: the owner accepted the recorded Android rungs - title, menu, New Game, intro cutscene, tutorial area with touch input, the shipping save set, the HOME/resume lifecycle, the own-copy SAF install and the first-area campaign at the shipping 1 ms poll (9.4 fps, 3.9/9.4/18.5 min/avg/max over 330 s). No new run: the tick is the acceptance of the recorded evidence, and no 30 fps claim is made |
| 28.11.2026 | **Performance block reopened (owner)**: staged and stability-gated - the pool-header guard goes to main default-off and is qualified over 20 launches at 100 us, then the one-signal-one-waiter queue is re-implemented (no branch carries it) and measured on a matched window; a Stage 2 spike and a later decision decide the 30 fps path. The shipping build is unchanged for now |
| 01.12.2026 | **Windows CPU block closed - translation and lock parking both ruled out**: the main thread is on-CPU 16-19 % of a 21-24 ms boot/menu frame, `-Fast` is neutral (dt -2.07 ms, SE 1.69) and lifted code is 0.8 % of samples, so the translation is not the frame; the Continue load is a machine-lock convoy (same wait table in the passing and stalling runs, 22-27 of 57 threads parked in `WaitOnAddress`), and a 16 ms parking timeout changed nothing (2 stalls + 1 pass, baseline 2+1). Stage 2 (thread-local CPU state) is the remaining path; the play area stays blocked by the intermittent load livelock |
| 01.12.2026 | **Stage 2 spike closed - the host tables are not the problem**: a new `KORRA_LOCKPROBE` splits every bridged call into the window where the runtime has released the machine lock (the callee plus the wait to re-enter) and the window where it holds it (lifted guest code). In the healthy boot/menu state the engine's own wait objects are 97.1-97.3 % of bridged time, D3D9 is 1.7-1.8 % (63 % of host-table time), and every host table together is 2.7-2.9 %; no bridged table is under the lock at all. D3D9 is the only per-call cost that grows under load (25-28 us healthy, 325-713 us in a stall) and that is its own serialization. The stage is therefore a guest-side concurrency redesign, and the next step is the thread-local register file with the lock still in place |
| 02.12.2026 | **Stage 2 step 1b split - oracle-neutral, device-blocked**: `RECOMP_LOCAL_REGS` leaves W1 boot dt/main identical to 0.01 ms and Continue passes on both clean Windows arms (exe +13.1 %, no TLS-scale bloat). On device arm A boots (150 s, `guest: entry`) while arm B SIGSEGVs 2/2 at t=4 s on the first D3D9 call (`obj_of` <- `d9_a32`) because dispatch reads `MEM32(g_esp)` before `RECOMP_REGS_OUT`. Flag does not ship; the named fix is bridge-dispatch ordering, not ticket removal |
| 02.12.2026 | **Bridge-dispatch PASS - `LOCAL_REGS` boots both hosts**: Korra-0012 publishes regs in `RECOMP_ICALL/ITAIL` before the import lookup (macro-only, default invisible). Windows W1 17.50/1.80 vs 17.40/1.80 (within spread, exe +2.5 %). Arm B 2/2 boots — run 1 full log to tutorial HUD with the call-site `d3d9:5` pair byte-identical to arm A, 0 crash; run 2 alive at cap (log recovered after adb replug). Saves 7,856/16 B both hosts, selftest 60/60. Next: atomics, then ticket removal |
| 04.12.2026 | **Atomics PASS both hosts (Korra-0013), then ticket-removal yield-drop NEGATIVE (Korra-0014)**: locked RMW through host atomics (relift 37,327/37,327, W1 depth-1 within noise, soak n=3 disclosed, saves 7,856/16 B, selftest 60/60); ARM64 gate proven in-binary, arm A vs B identical, Continue 2/2, audio/lifecycle spot-qualified on device. `KORRA_PERCPU=1` yield-drop hangs the boot 2/2 (t≈2 s, tick=0, natcalls=0) — the yield is load-bearing, per-thread register state is prerequisite. Next (proposed): pool-writer hunt |
| 04.12.2026 | **Pool-writer hunt PARTIAL — instruments proven, writer unnamed, queue stays out**: quarantine (record-and-verify, no legal host hook to withhold) + post-lock classifier validated clean (12,288 frees, 0 bad; 200/200; queue 22/22); matched queue effect 49.0 ms mean (sleep 48→0.7, lock→1.4, `blk` 42.4), 30 fps NOT met; batch stopped 6/8 — 5 post-free payload mutations (tid 4109 loader thread, pool 3, tails intact) and 1 wild-block SIGSEGV in coalesce (`0x40000000`, NOT the historical unlink fault). Next (proposed): q5-caller trace or offset-naming; do not re-run the queue blind |
| 04.12.2026 | **Q5-caller trace PARTIAL — watch validated, 0 wild blocks, caller unnamed**: implausible-block watch at the pool free (`debug.korra.poolwild=1`, read-only, never clears bit1) validated clean (12,288 frees, 0 lines); queue-regime batch w1–w5: >=102,400 frees judged, 0 wild-block lines, 0 crashes — N-run stop with power math (5 runs ≈ 60% at 1/6, 95% upper bound 60%, 39-run shape not gated). Matched-window addendum (instrumented queue): poll 96.9 ms vs queue means 41.8–78.2 (faster every run, only intermittently near 30 fps; not a shipping argument, stability veto stands) |
| 04.12.2026 | **Offset-naming PARTIAL — off-8 named twice, writer unnamed, (b) proposed, queue stays out**: per-16B segment checksums + 64-word shadow at the pool free (read-only, no relift, 22 s build) validated clean (c0: 16,384 frees, 0 VICTIM/0 OFFSET, HUD 128 s, alive at cap); batch b1–b6: two VICTIM+OFFSET pairs (pool 3, off 8, word, tid 4109, tail-intact) — b5 `old=BE6FB989 new=2211B9B0`, b6 `old=221F0260 new=41568223`; 0 wild-block lines, 0 crashes; atid=0 resolved as lossy-map miss; unproven `[poolwild]` hit-format noted. Next: phoneless offline forensics+harness now; (b) scoped shadow queued for phone availability; do not re-run the queue blind |
| 28.11.2026 | **Pool guard ported to main (default off)**: the injected header state reproduces the historic `0x00829560` crash with the guard off and is cleared by `debug.korra.poolguard=1` (`GUARD`, run continues, HUD reached); the natural-fault qualification was stopped after 2 valid launches of an agreed 8 - 0 GUARD, 0 crash, HUD in both, ~15 % power - so the guard is proven on injection only and is not called a fix |
| 13.12.2026 | **Host-side fixes landed (not measured)**: zero-hand-out denominators (`b3b950d`), O(1) `obj_of` (`3b600ad`), LockRect staging reuse with a hard 128 MiB bound and one-shot fallback (`ede39a7` + `d49f21d`), audio RT hygiene with atomic counters (`91b9d70` + `13f4f2c`), `waitdiag` gate (`67f254f`), ADPF render-tid bind and fps property ordering (`77b6e1b` + `836a105`). None was credited with a frame-time change; every host table together remains 2.7-2.9 % of bridged time |
| 14.12.2026 | **Matched HUD A/B on the S24 (`d49f21d`) - queue regime veto, queue stays OUT, 30 fps NOT met**: window t=HUD+2..HUD+71, `perf=1 fps=30`, pool probes off. Shipping poll (`waitq=0`) 100.23 ms dt / 9.98 fps; queue arm (`waitq=1` + `poolguard=1`) clean runs 66.57 ms / 15.02 fps, 59.19 ms / 16.89 fps, 71.44 ms / 14.00 fps; clean mean 65.73 ms, sleep 2.755, lock 2.82, blk 53.61, residual 5.568, true mean 15.30 fps, dt -34.4 %. The fourth queue run crashed ~62 s after the HUD at `0x00829880` (coalesce; args `2241B7F0 3F800000 3F800000`; same site/shape as the 2026-12-04 q5 crash) with `poolguard=1` armed. 3 clean + 1 crash at N=4 -> regime veto; defaults `waitq=0`, `poolguard=0`, `fps=30` unchanged. Caveats: n=3 clean; saves/Hw/props-reset reported but absent from artifacts; `*_crash.txt` unrelated; log hashes distinct. Owner report: performance "pretty good at some points" with "occasional graphical bugs" - open report under investigation, not attributed |

## Building

Everything is generated from your own copy:

```powershell
# 1. Toolchain: the pinned pcrecomp (commit + patch series, see docs/TOOLCHAIN.md)
git clone https://github.com/sp00nznet/pcrecomp.git ..\pcrecomp
cd ..\pcrecomp; git checkout -b korra-base 35548b8
#    then apply the nfsu2 patch series 0001-0014 + the MP2 SEH patch
#    (recipe and patch list: docs\TOOLCHAIN.md)

# 2. Analysis copy of the game binary. LoK.exe's relocation directory is already
#    valid, so this verifies and copies it byte-for-byte; it would repair a
#    binary that is not. The copy lands in work\ (gitignored).
python tools\prepare_analysis_exe.py "D:\Games\The Legend of Korra\LoK.exe" work\LoK.analysis.exe

# 3. Seeds, catalog, lift (about 15 minutes on this machine)
python scripts\run_korra_lift.py catalog work\LoK.analysis.exe work\seeds_all.json work\catalog.json
python scripts\run_korra_lift.py lift    work\LoK.analysis.exe work\catalog.json src\recomp\gen

# 4. Windows host (needs the x86 C++ toolset)
powershell -ExecutionPolicy Bypass -File scripts\build_host.ps1 -Jobs 8
build\korra_recomp.exe "D:\Games\The Legend of Korra"
```

Requirements: Python 3.12+ with `capstone` and `pefile` for the committed tools
(`unicorn` / `keystone-engine` are used by pcrecomp's own self-checks); Visual
Studio 2022 with the x86 C++ toolset for the Windows host; Android NDK r27+ for
the Android target (r28c is the tested version; setup and versions in
[`docs/TOOLCHAIN.md`](docs/TOOLCHAIN.md)). Details in
[`docs/TOOLCHAIN.md`](docs/TOOLCHAIN.md).

## Publishing

Releases are **source-only** — no APKs, no binaries, no game data, no generated
recompiled code. This GitHub repository is the project's home and its hosted
copy; it is pushed at each milestone. A Codeberg failover script is kept in the
tree in case a second host is ever wanted:

```powershell
powershell -ExecutionPolicy Bypass -File scripts\sync_codeberg.ps1 -DryRun   # check
powershell -ExecutionPolicy Bypass -File scripts\sync_codeberg.ps1           # push
```

It refuses a dirty tree, a non-Codeberg host, a non-fast-forward and any tracked
file the content guard rejects. Policy, setup, release checklist and
troubleshooting: [`docs/PUBLISHING.md`](docs/PUBLISHING.md).

## Legal

Unofficial fan interoperability project. Not affiliated with Activision,
PlatinumGames, Nickelodeon or Viacom. The Legend of Korra is a trademark of its
respective owners. Original code here is GPL-3.0; see [`LICENSE`](LICENSE) and
[`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md).

## Development

This project is developed with AI coding agents under human direction. Most of
the tooling, documentation and analysis here was agent-produced, then verified —
independently, against the shipped game files - and merged after review. The
verification runs and their results are recorded in
[`docs/FINDINGS.md`](docs/FINDINGS.md).


