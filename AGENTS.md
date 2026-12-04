# AGENTS.md — working rules for this repository

Written for an AI agent picking this project up cold. Read this file, then
`docs/FINDINGS.md` and `docs/TOOLCHAIN.md`. Every claim below is verified or
explicitly marked unverified.

## 1. Hard rules

1. **Never commit game content.** `LoK.exe`, `GameData\`, `*.cpk`, `*.usm`,
   extracted assets, generated C (`src/recomp/gen/`, `work/`) are gitignored and
   `tools/check_content.py` rejects them. If a guard fails, fix the ignore rules —
   never `--no-verify` your way past it.
2. **Never publish binaries.** Source-only releases (no APKs, no compiled
   recomp code). Builders compile locally from their own copy.
3. **Do not copy code from `nfsu2-recompiled` or `maxpayne2pc-androidevolved`.**
   Neither has a LICENSE file. Study their approach, re-derive the code, credit
   them in `THIRD_PARTY_NOTICES.md`. `ngbrecomp` (GPL-3.0) may be adapted directly.
4. **Pin your toolchain.** `pcrecomp` moves fast and rewrites history (branch
   deletions are normal). Record the exact base commit + patch series in
   `docs/TOOLCHAIN.md` and keep a mirror of the pinned tree.
5. **One hypothesis at a time.** A crash is not "fixed" until a build runs and
   the same input reaches one step further. Record what you tried in the
   dead-end ledger even when it fails.
6. **Never commit machine-identifying paths.** No absolute home-directory paths
   (a Windows profile path or a POSIX home path), no cloud-sync folder names, no
   localized Documents folder names. Use `<workspace>`, `<Documents>`,
   `%LOCALAPPDATA%` / `$env:LOCALAPPDATA%`, or derive the location at runtime
   (the Android scripts show the pattern). `tools/check_content.py` scans file
   contents on every commit and in CI; `tests/check_content_selftest.ps1`
   proves the patterns fire.

## 2. Layout

```
config/            lift configuration for this game (seeds, exclusions, hooks)
docs/              TOOLCHAIN.md (pin), FINDINGS.md (append-only log), PUBLISHING.md
scripts/           run_korra_lift.py (catalog/lift driver), sync_codeberg.ps1
src/host/          Win32 + D3D9 + XInput + XAudio2 compatibility host (ours)
src/recomp/gen/    generated C  — GITIGNORED, never committed
tools/             triage_pe.py, prepare_analysis_exe.py, check_content.py
tests/             host-shim selftest, mirror selftest
work/              analysis exe, seeds, catalog, logs — GITIGNORED
```

Everything derived from the game binary lives in `work/` or `src/recomp/gen/`.

**`src/host/` is a shared tree.** More than one work stream writes there (bring-up:
`main.c`, `shims.c`, `runtime_glue.c`; audio/Steam: `steam_stub.*`, `xaudio2_stub.*`).
Each concern owns its own file, and both build paths glob `src/host/*.c` — so a new
file never needs a build-script edit, and nobody has to merge into somebody else's
file. Do not rewrite a file you do not own; add a shim to `shims.c` instead.

## 3. Commands that matter

```powershell
# PE report (committed output, no game bytes)
python tools\triage_pe.py "The Legend of Korra\LoK.exe" --json work\triage.json

# analysis copy: restores the relocation directory pcrecomp needs
python tools\prepare_analysis_exe.py "The Legend of Korra\LoK.exe" work\LoK.analysis.exe

# seeds -> catalog -> generated C (PCRECOMP env var points at the pinned tree)
$env:PCRECOMP = "..\pcrecomp"
python scripts\run_korra_lift.py seeds   work\LoK.analysis.exe work\
python scripts\run_korra_lift.py catalog work\LoK.analysis.exe work\seeds_all.json work\catalog.json
python scripts\run_korra_lift.py lift    work\LoK.analysis.exe work\catalog.json src\recomp\gen

# publishing: mirror to Codeberg (source only). -DryRun checks, the bare form pushes.
powershell -ExecutionPolicy Bypass -File scripts\sync_codeberg.ps1 -DryRun
powershell -ExecutionPolicy Bypass -File scripts\sync_codeberg.ps1
```

The mirror script refuses a dirty tree, a foreign host, a non-fast-forward and
anything the content guard rejects. **Never force-push it** — re-create the
mirror instead. Policy and setup: `docs/PUBLISHING.md`; its own regression test:
`powershell -ExecutionPolicy Bypass -File tests\sync_codeberg_selftest.ps1`.

## 4. Bring-up ladder (Windows host first, Android only after)

Each rung = build, run, log, fix, tick in `docs/FINDINGS.md`. Do not skip rungs;
a silent failure at a later rung usually means an earlier one is half-done.

1. lifted C compiles (MSVC x86)
2. links against host runtime + imports resolve
3. static CRT init runs (heap, timers, TLS, threads)
4. entry point → `WinMain` reached (log line)
5. window created (`RegisterClassExA` / `CreateWindowExA`)
6. D3D9 device created
7. **first frame** (screenshot as proof)
8. `SteamAPI_Init` stubs live (7 functions, no callbacks)
9. XAudio2 COM stub returns a silent device
10. CRI file layer serves `GameData\*.cpk` paths
11. menus respond to keyboard/XInput
12. USM movies skipped

Gate: boots to the main menu on Windows without Steam, silent, movies skipped.

## 5. Crash triage trees

Start from the fault address, then the last log line, then the coverage snapshot.

| Symptom | First hypothesis | Check |
|---|---|---|
| Deref of `NULL + small offset` | member read on an object that was never constructed (factory returned 0) | which import/com returns null at that point; stub it to return a token object |
| Deref of a huge address (`0x8xxxxxxx`, `0xCDCDCDCD`-like) | stale GPU/sound handle after a device reset, or an uninitialised struct | find the handle's source in the log; compare against D3D9 object lifetimes |
| Call through `NULL` / `call [eax+8]` with garbage | unmapped function pointer: vtable slot not covered by the lift, or a vtable seeded by RTTI but never scanned | look the VA up in `work/catalog.json`; if absent, add seed and relift |
| Assertion dialog / `int 3` | unimplemented host behaviour reached in a debug build | log + skip; never patch the guest's check away before understanding it |
| Crash only in a hook or only after N seconds | hook ABI mismatch or stack imbalance (`__stdcall` vs `__cdecl`) | verify the import's calling convention in `pe_analyze` output |
| Frame renders but nothing advances / game runs at 30 fps | frame limiter, **not** `framerate_d`/`framerate_n` (those are movie fields — see `docs/quirks.md` §1) | log `DAT_00e4d210` and `[frameMgr+0x58]`; limiter is `FUN_00754840` (0x754840), 30/60 switch in `FUN_0074c580` (0x74c580) |
| Silence instead of crash | audio thread died first | check XAudio2 COM stub return codes before blaming the engine |

**Recovery loop for uncovered indirect calls:** run with coverage reporting,
collect the missed VAs, add them as seeds (or `RECOMP_STRICT_ICALL` traps), relift
only the affected module, rebuild. Keep `config/seeds_extra.json` under version
control so the gain is permanent.

## 6. Dead-end ledger

Append only; newest last. Format: date — attempt — outcome — next idea.

- 2026-11-19 — Compiling the generated C straight from `run_korra_lift.py` —
  **failed** with ~100 `C2065: 'esp'/'eax' undeclared` per file. Cause: the
  driver wrote `recomp_types.h` without `#define RECOMP_GENERATED_CODE`, and that
  macro is what maps register names onto the runtime's register file. Fix in the
  driver (not in the runtime): emit `#define RECOMP_GENERATED_CODE` + `<math.h>`,
  `<string.h>` per generated file. Relift is 290 s, so it is cheaper to fix the
  driver and relift than to patch headers.
- 2026-11-19 — First `build_host.ps1` run also proved the toolchain: the
  Windows SDK was missing even after the Build Tools install; the SDK came later
  via `winsdksetup` as part of the same install. Always check
  `C:\Program Files (x86)\Windows Kits\10\Include` before blaming flags.
- 2026-11-20 — "CRI's `OnBufferEnd` is not needed for M2" (Track D's conclusion,
  from the feed loop being `GetState`-driven) — **wrong on the second half of the
  cycle**. Feeding is GetState-driven, but once the feed stops CRI waits on the
  counter that only `OnBufferEnd` bumps, and it holds the engine's audio lock
  while it waits: the boot froze right after the first source voice, with the
  device pump calling `CommitChanges` ~50x/s and `GetState` never called again.
  Retirement on the QPC clock existed but only ran inside `GetState`, so it never
  ran again either. Fix in `src/host/xaudio2_stub.c`: retire (and perform
  `*(u32 *)pBufferContext += 1`, the whole body of guest 0x7B2A24) from every
  device entry point, `CommitChanges` included. Do not "fix" this by making
  `CoCreateInstance` fail: CRI then takes its silent fallback and the engine
  never exercises the path the shipping build uses.
- 2026-11-20 — Entering the lifted `OnBufferEnd` with `native32_call_guest` from
  inside a COM method — **rejected before trying it**: the bridge call returns
  with the machine's `esp` advanced by its own arguments and every register
  holding the callee's values, while the lifted caller is mid `call [ecx+0x54]`
  and expects callee-saved registers intact. The counter increment is the whole
  callback body, so perform it in C. Guest re-entry belongs on a real audio
  thread (M4), not inside a method the guest called.
- 2026-11-20 — `lock xadd dword ptr [eax], esi` at `0x660D25` **aborted the boot**
  (`RECOMP_UNIMPL`) once the movies were past: a shared-refcount release. Added
  `xadd` to `pcrecomp/tools/lift/lift32.py` (temp = dst; dst += src; src = temp;
  flags as ADD; single-threaded semantics are exact under the machine lock,
  like `cmpxchg`), relifted (220 s, 37,029/37,029, 0 failures), rebuilt. Remaining
  unimplemented sites went 114 -> 111. Check the site list before relifting:
  `Select-String -Path src\recomp\gen\*.c -Pattern RECOMP_UNIMPL`.
- 2026-11-20 — Two `build_host.ps1` runs at once (one background, one foreground)
  on the same `build\obj` — **corrupted an .obj in both directions** (`LNK1136`,
  then `LNK1104`) and cost two 7-minute rebuilds. The script is not more than one
  invocation at a time; `-Trace` now uses `build\obj-trace` so a diagnostic build
  and a normal one can coexist.
- 2026-11-20 — Chasing "`data001.cpk` fails to open" — **never happened.** The
  `[native]` trace printed its line in two `fprintf` calls, so with several guest
  threads the return half of one call landed on another call's line, and a
  successful `CreateFileA` looked like it returned 0. The trace now builds one
  line and prints it once; `KORRA_TRACE_FILE` prints arguments *and* result in a
  single write for the same reason. Read a two-part log line as untrustworthy
  before believing it.
- 2026-11-20 — Driving the menus with `keybd_event`/`SendInput` and window
  messages — **does nothing**, even with the window foreground, focused and
  topmost. The engine's keyboard path is DirectInput and it does not see injected
  input in this build; the XInput pad does. Do not spend time on synthetic
  keyboard input until the DInput device path is wired (M2.11).
- 2026-11-20 — "The device vtable lives in `d3d9.dll`, so an object whose first
  dword is not in the module range is not a D3D9 interface" — **false for this
  d3d9**. `IDirect3D9::CreateDevice` returns a device whose vtable is a
  heap-allocated thunk table (`0x3880A8FC` in the measured run) whose *entries*
  are d3d9 code. Requiring the table itself to be inside the module silently
  classified the device as "not ours". Check the entries, not the table.
- 2026-11-20 — Hand-typing COM IIDs from memory — **cost two hours**. The typed
  `IID_IDirect3DDevice9` was wrong in its last four bytes (`A43B0D92B9E4` vs the
  SDK's `A43B0D82B9EB`), so `QueryInterface` answered `E_NOINTERFACE` on a real
  device and the conclusion "the engine never calls a device" looked measured.
  Copy GUIDs out of `d3d9.h` (and remember `DEFINE_GUID` only declares them: use
  local `static const GUID` values or link `guid.lib`).
- 2026-11-20 — **`KORRA_WINDOWED` never worked.** `quirk_probe.c` rewrites
  `D3DPRESENT_PARAMETERS` when the call target is named
  `"d3d9.dll!CreateDevice"`, but the runtime names only bridged *imports*; COM
  methods have no name (`native32_name` returns NULL). So the game stayed
  exclusive-fullscreen and **a second instance of the game cannot create a
  device** (`ExitProcess` right after `SteamAPI_Init`, no window, no fault), which
  made two parallel debug sessions kill each other's runs. Until this is fixed,
  serialise game runs between sessions. The draw probe identifies
  `CreateDevice` structurally instead (BehaviorFlags in {0x44,0x24}, DeviceType
  in {HAL,REF}, readable 0x38-byte params, interface written to `args[6]`).
- 2026-11-20 — Reading a texture back with `IDirect3DTexture9::LockRect` from
  inside the bridge post-hook (first-draw pixel survey) — **killed the process**
  at the first draw with no fault report in the log (subsequent runs with the
  survey off survived 175 s). It is behind `KORRA_DRAWPATH_TEX=1` now and off by
  default; do not combine it with a long session until the mechanism is
  understood.
- 2026-11-20 — "The Turkish system codepage (1254) is why the engine draws no
  text" — **disproved**. `KORRA_FORCE_ACP=1252` (new knob in `draw_probe.c`,
  rewrites the guest's `GetACP`/`GetOEMCP` result) ran a full session to the
  title screen: picture unchanged, text still absent, and `GetACP` is called
  exactly **once** (during CRT startup) — the engine's text path never asks for
  it. Do not re-try codepage forcing.
- 2026-11-20 — "The resource manager is never given an asset, so the player's
  bundle is never registered" — **disproved by reading the pool instead of its
  call sites.** At the moment the player is rejected the pool holds 56-62
  records, including `pl\pl00f0.dat` in state 8 (the *only* state the find
  accepts) with a non-NULL payload that is the raw DAT container. Gate 2 fails
  one step later, in `sub_00637BC0` resolving `_battleParameter.bin`, which the
  shipped bundle does contain. Counting key builds and finds is not evidence
  about what is registered: read `[0xE4563C]`/`[0xE45644]`, or use
  `src/host/scene_probe.c` (`KORRA_TRACE_SCENE=1`).
- 2026-11-20 — `--poison` takes **one** address and `--firsthit` **one** window;
  the last one passed wins silently (`g_poison` is a single dword,
  `g_fh_lo`/`g_fh_hi` a single pair, and `g_fh_seen` is re-`calloc`ed per
  argument). A run with four `--firsthit` windows reports only the fourth, and
  one with three `--poison` addresses only the third — which looks exactly like
  "that function never ran". One of each per run.
- 2026-11-20 — runtime trace output is **not** in `build\run.err`: the host
  redirects stderr into `<game>\korra_host-*.log`, so an empty `run.err` does
  not mean the trace was silent.
- 2026-11-20 — "SF and OF from `pcmpistri` are not carried because no generated
  site branches on them" (the comment in `lift32.py`) — **wrong, and it cost the
  new-game crash**. Site `0x77A38B` in the CRT's SSE4.2 `strstr` branches
  `jno`/`jns` on exactly those, and with `_flag_a/_flag_b` synthesized from
  ZF/CF they became constants: `jno` always taken, so the needle-verify loop
  always rejected its candidate. `CMP_NO` is literally `1` and `jno`/`jns` read
  bits the model never had. Fixed by packing CF/ZF/SF/OF into `FK_EFLAGS`
  (`recomp_pcmp_eflags`, pcrecomp `b0b2ce2`). Before adding "no site branches on
  X", grep the *original* disassembly for the jcc form, not the lifted text.
- 2026-11-20 — calling guest code inline from `native32_post_hook` on a private
  stack (to read a function's return value) **hangs the process** before `main`
  flushes, and starting the same experiment from a worker thread starves on the
  machine lock (the guest only yields at depth 1, which the game loop never
  reaches). Do not re-try either; read the *original instructions* with capstone
  instead, which settled this defect in one pass.
- 2026-11-20 — a `.CRT$XIU` initializer that calls `CreateThread` faults before
  `main` (exit `0xC0000005`, no log file). Initializers may install hooks; start
  threads later.
- 2026-11-20 — a thread census that suspends every thread from
  `CreateToolhelp32Snapshot` **hangs the probe** when it reaches its own thread:
  `SuspendThread(me)` never returns, so the sampler stops silently and the game
  keeps running. The run then looks like "the game stalled" instead of "the probe
  died". Skip `GetCurrentThreadId()` before suspending anything.
- 2026-11-20 — identifying `IDirect3D9::CreateDevice` as "BehaviorFlags has
  vertex-processing bits plus a plausible `D3DPRESENT_PARAMETERS`" — **too
  loose**. It matched unrelated COM calls on the 4600th frame, rewrote a guest
  structure whose slot 4 held `0xDEAD0000` (the runtime's dummy return address),
  and crashed the boot with a write to `0xFFFFFFF4`. Match the engine's exact
  BehaviorFlags (`0x44`, then `0x24`), require `DeviceType` HAL/REF, validate
  every field of the parameter block, and act on the **first** match only.
- 2026-11-20 — reading first-area fps from an On-Screen-Display overlay — **the
  overlay is part of the measurement**. With MSI Afterburner/RTSS attached,
  `IDirect3DDevice9::Present` blocks 52-581 ms (median 301 ms, always `S_OK`) on
  ~1.2 % of frames; with the stack detached the same build holds 40-58 fps and no
  Present exceeds 50 ms. The 298 ms "3 fps" reading was that stall. Count presents
  at the device call (`src/host/perf_probe.c`, `KORRA_PERF=1`) before trusting an
  OSD number. `D3DPRESENTFLAG_LOCKABLE_BACKBUFFER` is **not** the mechanism
  (clearing it changed nothing).
- 2026-11-20 — building the generated tree with `/O2` — **does not compile**:
  `recomp_0021.c` and `recomp_0035.c` (~90 MB each) die with `C1002: out of heap
  space in pass 2`, and `cl` raises it to `D8040`. `/Zm1200` does not help; do
  not retry `/O2` on these translation units. `scripts\build_host.ps1 -Fast`
  therefore uses `/O1` plus `RECOMP_MEM_QUAL` empty, which is the part of the
  optimisation that matters for this code (every guest memory access was
  `volatile`) and compiles in the same time as the normal build.
- 2026-11-20 — making the machine-lock hand-over cheaper (thread-local state
  instead of `TlsGetValue`, `WakeByAddressAll` only when a ticket is queued,
  longer spin) — **correct but neutral**: 45.3 fps in the first area vs 44.9
  before, same min/max. The frame is not limited by the hand-over. Kept as
  unconditionally cheaper code (`pcrecomp` Korra-0007), and it is a reminder to
  measure a "obviously faster" change before writing it up as a win.
- 2026-11-20 — "the catalog is already correct, so a re-catalog will not change
  anything" — **wrong**. `disasm32.table_entries` read a jump table only
  *upward* from the displacement, so a table indexed by a negative register (CRT
  memcpy: `jmp [ecx*4 + 0x77A8C4]`, ecx -7..0) yielded one arm or none. The
  arms that never entered the catalog are not block leaders, so their switch
  lifted to `RECOMP_ITAIL`, the dispatch table cannot resolve a mid-function
  address, and the memcpy remainder **returned without copying**. Re-cataloguing
  with the downward scan (`pcrecomp` Korra-0008) found 298 more functions
  (37,029 -> 37,327) and removed the unresolved dispatches. A re-catalog is
  cheap (528 s) and its diff is a real signal: read it before assuming the
  cataloger version does not matter.
- 2026-11-20 — answering a stubbed COM vtable with **one** body for every slot —
  **cost every long run**. `ISteamUserStats::GetAchievement(name, bool*)` takes
  two stack arguments, but the stats object answered with the one-argument
  `ISteamUser` body: it returned NULL *and* popped 4 bytes instead of 8, leaving
  the guest `esp` 4 short and faulting the next member read at `[0x11]` (guest
  `0x0076C590`) about 5 minutes into every run. A COM vtable needs a per-slot
  entry whose `ret N` matches that method's arity; a generic "return 0" body is
  only safe for slots you know are unreachable.
- 2026-11-21 — `recomp_yield_hook` as the fix for the on-device spin at
  `InterlockedExchange(0x2139780C)` — **fired three times and then never again**.
  The spinning loop has no instrumented back edge, so the hook cannot run there.
  Do not re-try; instrument the spin's own shim instead (it is already in
  `k_InterlockedExchange`).
- 2026-11-21 — releasing the machine lock every 4096 import dispatches, to let
  the starved pool workers run — **the spin was unchanged**. On the device the
  lock is held across a loop that calls no import at all, so a cadence tied to
  imports never reaches the loop. The device log later showed the spin was not
  the failure: the run dies when a pool worker calls a NULL job function and
  then waits on handle 0 (see `docs/FINDINGS.md`, 2026-11-21 deadlock entry).
- 2026-11-21 — `-PkorraDxvkSource=..\..\reference\dxvk-native` — **fails at CMake
  configure** with "DXVK tree not prepared", because the value is a CMake cache
  `PATH` and stays relative to the *build* directory. Pass an absolute path.



## 7. Reporting

- Update `docs/FINDINGS.md` after every rung/milestone with the numbers
  (functions lifted, failures, frame time, device).
- A change is done when a build ran and the log/screenshot proves it. State what
  was *not* verified.
- Keep the status table in `README.md` honest.

- 2026-11-21 — "WASAPI is not available on this machine" — **it was never
  tried.** `sink_thread` switched on `KORRA_AUDIO_BACKEND` with
  `case WASAPI: ... default: break;`, and the auto value is -1, so it fell
  straight to the `falling back to waveOut` line without attempting WASAPI at
  all. A missing log line was the only symptom; the backend itself works
  (shared, event-driven, `AUTOCONVERTPCM`, 1056-frame buffer, 22 ms). Log the
  backend you *chose* before opening it, and never let `default:` mean
  "do nothing".
- 2026-11-21 — treating `IXAudio2Voice::SetOutputMatrix` as a no-op because
  "CRI computes the downmix itself" — **the engine's matrix is the mix.** With
  invented 0.7071/0.5 coefficients the dump measured RMS -16.1 dBFS and peak
  **0.0 dBFS** (clipped); storing the engine's 2x2 (stereo voice) and 6x2 (5.1
  voice) matrices and applying them gives peak -9.8 dBFS. 11 dB of error that
  only a measurement caught. Install the levels, do not re-derive them.
- 2026-11-21 — a log line written as prefix + body in two `fwrite`s — the sink
  thread and the guest thread interleaved them into lines like
  `[xa2] [xa2] SubmitSourceBuffer... voice ... ran dry`. Same lesson as the
  runtime trace earlier: build the whole line in one buffer and write it once
  (`vsnprintf` + one `fwrite` + `fflush`).
- 2026-11-21 — "the title screen is silent, so the sink is broken" — **it is
  not the sink.** The Hw/Wwise device is created, its 2 ch float voice is
  started from `0x0073EC80`, and then nothing is ever submitted to it: no
  event is posted on any screen this build reaches, and an XAudio2 source voice
  is push-only. The movie/boot audio (CRI's device, a full create/teardown per
  movie) is the only thing the engine feeds, and it comes out at -26.8 dBFS RMS
  through the sink. Do not chase Wwise silence until something posts an event.
- 2026-11-21 — finding Wwise's `PostEvent` by its name hash — **closed, not
  solved.** Event IDs are FNV-1 over the lowercased name and `0x00847B10`
  reproduces every ID in `docs/audio.md` 9.4 exactly, but its only callers are
  wide-string filename helpers (`0x007685C0`/`0x00768C60` via `0x007672A2`,
  `0x00766E02`) with extension stripping - the file/package layer, not events.
  The `Hw::Wwise::Command::PostEventWork` RTTI name (file offset `0x5F178C`,
  followed by `StopEventWork`, `ObjectSwitchWork`, `ReleaseEventWork`) has no
  pointer to it anywhere in the image, so there is no TypeDescriptor chain to
  follow. Next: locate the class through its code (the command queue's vtable),
  not through RTTI.
- 2026-11-22 - Building the device APK with `scripts\android_build.ps1` and
  expecting the game - **it produces the STUB shell.** The script runs plain
  `:app:assembleDebug`, and `KORRA_LINK_GUEST`/`KORRA_WITH_DXVK` default to OFF,
  so `libkorra.so` logs `guest: STUB - nothing linked` and the window stays
  black (the guest never starts, the frame counter still climbs). A device run
  in that state looks exactly like "the shim change broke rendering". Use
  `android\gradlew.bat --no-daemon -PkorraLinkGuest=ON -PkorraWithDxvk=ON
  -PkorraDxvkSource=<abs reference\dxvk-native> :app:assembleDebug`; check the
  first log lines for `guest: entry 0x77C3B7` (not `guest: STUB`) before
  believing anything else in the log.
- 2026-11-22 - Reading the device's save step from the `[import]` trace -
  **impossible past the cap.** `spine_android.c` stops printing imports after
  12,000 (`g_trace_left`), which is log line ~14,800; the save device's calls
  are routinely later, so their absence there is not evidence that they did not
  run. The save probe (`debug.korra.trace_save=1`) is uncapped and is the place
  to look. Same trap in reverse: an empty directory + `FindFirstFileExA` is a
  legitimate Windows failure (`ERROR_FILE_NOT_FOUND`), not a host defect.
- 2026-11-22 - "The post-cutscene SIGABRT is memory pressure (1.2 GB RSS)" -
  **wrong layer.** `dumpsys meminfo` splits that 1.19 GB into 1.03 GB Graphics
  (dmabuf), 15 MB native heap and ~110 MB anonymous; the in-app VmRSS never
  passed 122 MB. The abort was a thread cap: a guest thread took 4 MiB of the
  256 MiB stack region, so the 65th `ka_thread_attach` found the region full and
  `abort()`ed. Read the category rows, then the `thr`/`stack` columns of the
  1 Hz sampler, before calling a death OOM.
- 2026-11-22 - Driving a menu route with `adb shell input motionevent DOWN` then
  `MOVE`/`UP` in separate invocations - **does not deflect a stick.** Only the
  DOWN arrives; the cursor never moves, the route silently selects the first
  item (it loaded Continue instead of New Game) and nothing notices if the
  screenshots are stale. Use one `input swipe x1 y1 x2 y2 <ms>` per gesture, and
  diff each step against a reference screenshot.
- 2026-11-22 - `Adb-Soft shell screencap -p ...` - **`-p` binds to the
  PowerShell function, not to adb**, so the capture never ran and every pull
  returned the first screenshot (identical md5s should have been the tell). Run
  adb directly with `$ErrorActionPreference = 'Continue'` around it.
- 2026-11-22 - Replacing `WaitForSingleObject`'s 1 ms poll loop with a per-object
  condvar (broadcast on `SetEvent`/`ReleaseSemaphore`) to remove the render
  thread's 42 lock hand-overs per frame - **made the frame 60x worse**: 77 s per
  frame on the Story submenu and 94 ms on the menus (34 ms before). The poll
  loop is a shim cost worth attacking - it is 42 polls/frame and 61 of the
  frame's 124 ms is blocked re-entering the machine lock inside it - but a
  broadcast is the wrong primitive: it wakes every waiter, and for auto-reset
  events/semaphores several waiters then decide they were signalled, so the
  engine's pool pump sees slots complete out of order and retries. Reverted
  (the `src/host_android` tree carries the probe only). Next: one signal must
  wake exactly one waiter (a token/futex-style hand-off per wait), and measure
  the tutorial frame again before touching the menus.
- 2026-11-22 - A device run whose `log.txt` AND logcat both stop mid-run -
  **not a crash.** Run `fix1` has no line after `t=266 s` in either channel
  while the game kept rendering (play screenshots differ across the whole
  screen, `pidof` answers, the process ends only on our force-stop). The shell's
  single log-pump thread is the only writer to fd 2; when it stops, both channels
  go with it. `frame_probe_android.c` now also keeps its own append fd
  (`files/perf.txt`) and writes logcat directly, which is what produced the
  next run's numbers. Do not read a silent log as a dead process: check
  `pidof`, and pull `perf.txt` too.
- 2026-11-22 - Classifying the Story submenu by "Continue" and "New Game" -
  **parked the route for 200 s** on a screen that plainly showed "New Game":
  Windows OCR reads "Continue" as "Cpntinue" about half the time. Classify on
  the strings that survive (the item, the description), never on both.
- 2026-11-22 - Starting the route with the phone locked - the driver OCR'd the
  lock screen ("vodafone TR ... 59 m until full") as a game screen and pressed A
  at it for 190 s. `adb shell wm dismiss-keyguard` before `am start`, and treat
  lock-screen text as its own state.
- 2026-11-22 - the `frames=` column of the `[mem]` line - **it is the shell's
  16 ms `ALooper_pollOnce` tick, not guest frames.** It reads ~60/s from boot to
  shutdown whatever the game does, so "frames/s high, presents low" says
  nothing about the guest loop. Use the frame probe's `dt`/`n`.
- 2026-11-23 - "The engine never asks for XAudio2 on Android" - **the CLSID bytes
  were swapped.** `CLSID_XAudio2` `{5A508685-A254-...}` needs Data2 as `54 A2`
  (GUID fields are little-endian); the constant had `A2 54`, so every
  `CoCreateInstance` fell through to `REGDB_E_CLASSNOTREG` and the log looked
  exactly like "no device was requested". Prove a CLSID match by printing the
  16 bytes (the shim now does, once) - never by the absence of a later call.
- 2026-11-23 - "The dump is empty because AAudio failed" - **the WAV header
  patch rewound the file.** `dump_patch()` seeks to 0, writes 44 bytes and left
  the stream there, so every subsequent block overwrote the file's start; a
  138 s run pulled as 192 KB while its header claimed 138 s. Patch the header,
  then `fseek(..., SEEK_END)`. A dump whose header and file size disagree is
  the tell.
- 2026-11-23 - "One huge sample in the mix is the engine's decoder" - **it was
  the mixer re-reading a refilled buffer.** When the queue ran dry the mixer
  clamped `pos` back to `played` (the Windows code does this). With a live sink
  that rewinds into a slice whose `OnBufferEnd` has already fired, and CRI is
  free to refill it; the measured torn float was `l=-20071` at a slice edge.
  Keep the cursor monotonic. One out-of-range line per voice, logged from the
  mixer, is what named it.
- 2026-11-23 - "Wwise is silent because no event is posted" - **the device is
  silent because its prefill is skipped; the feed never runs.** The Hw output
  device is `0x0088B000` (vtable `0x0091EC80`, embedded output interface at
  `+0x28` with vtable `0x0091ECC8`) - locate it through its code, not RTTI. Its
  init (`0x0088B0C0`, vtable slot `0x34`, from the factory `0x008793F0`) only
  prefills the 8-slot ring if the game's sound table (`[0xCA243C]` count,
  `[0xCA2438]` 0x38-byte entries) has an entry whose 64-bit key at `+0x10` is
  non-zero; the entry exists (count 1) and stays key 0 on both hosts, so
  `device+0x68` (the feed's `[this+0x40]`) is 0 and `FUN_0088B440`'s top-up is
  `0 != 0` forever. Do not "fix" this in the host: the prefill needs the
  entry's frame size and depth. Next lead is what activates that entry.
- 2026-11-23 - Calling `AAudioStream_requestStart` twice (a bad edit left the
  call in the block it had just been moved into) - **`-895
  AAUDIO_ERROR_INVALID_STATE`**, the sink closed itself and the run went silent
  with the mixer's clock fallback working fine. Read the `requestStart failed`
  line before blaming the device; the failure is loud and exact.
- 2026-11-23 - "The monotonic cursor fixed the torn sample" - **half right.** The
  rewind into a refilled CRI buffer was real and is gone, but the same
  out-of-range probe still fires on the final build: 2 samples in a 50 s device
  run (`l=-8.637` at 18.2 s, `l=-39504.168` at 24.9 s, always channel 0 of the
  6 ch voice with the other channels near zero). Do not read "a clean run" as
  "fixed": one 70 s run was clean and the next 50 s run was not. The probe stays
  one-shot per voice; next step is to log the slice `[start,end)` and `i0` in the
  same line to tell a torn refill from a partially decoded `AudioBytes` region.
- 2026-11-23 - "Wwise is silent because its prefill is skipped / the sound-table
  entry is inert" - **wrong in both halves, and the fix was elsewhere.** The
  prefill at `0x0088B2E2` jumps *to* its body when the 64-bit key is **zero**
  (`or eax,[ecx+4]; je 0x88B2F3`), so key 0 is the selector for the default
  output device, not an "inactive" marker; and entry+4 (cfg) is stored by
  `0x8727F0` *after* the device's Init returns (`0x872815`), so the probe at
  `CreateSourceVoice` must see cfg=0. Measured from `CommitChanges` the entry is
  live (`cfg=2241C6C0 state=1 ring=4 depth=4`; cfg is the Hw device). The feed
  `0x0088B440` is the engine's `IXAudio2VoiceCallback` slot 0
  (`OnVoiceProcessingPassStart`), registered at `CreateSourceVoice` as
  `device+0x28` (vtable `0x0091ECC8`); slot 4 (`0x0088B3F0`) decrements the
  credit counter and wakes the mixer. The shim never invoked either, so the
  voice stayed unqueued. Check the callback registration before blaming a data
  table: `debug.korra.icall=88B440` counted zero calls while the mixer had four
  buffers ready.
- 2026-11-23 - Sampling the Wwise feed's `OnVoiceProcessingPassStart` at a fixed
  100 Hz without a credit guard - **8,669,699 submits in 90 s**, an 843 MB log
  and frame times of 1.76 s (1.7 s waiting for the machine lock). The guest loop
  is `while (credits - BuffersQueued != 0) submit` and re-reads `credits` every
  iteration; if the host calls it when `credits < queued`, the local counter
  can never reach the target and runs until the 32-bit counter wraps. The host
  must hold the machine lock across its decision and call the feed only when
  `credits > queued` by at most the ring depth (8). With that guard the credits
  oscillate 4<->3 and the feed is stable. Delivering `OnBufferEnd` from the sink
  callback is not allowed either: count retirements there and call the guest
  from the worker thread.
- 2026-11-23 - "The Wwise voice plays cleanly now" - **the sink says otherwise.**
  Once the Hw voice is fed, its float meter reports `peak=47.3 dBFS` in one run
  and `peak=186.6 dBFS rms=nan` in another, and the 16-bit dump clips 0.23 % of
  the menu samples (boot movies before it are clean). The one-shot probe only
  checks `|x| > 2`, so NaN/Inf passes silently. Next: log the slice
  `[start,end)` and `i0` with the value and classify non-finite samples.
- 2026-11-26 - "a held left stick moves the menu cursor one item per gesture" -
  **false: it auto-repeats.** A 150 ms `sThumbLY=-22000` pulse moves exactly one
  item; an 1,800 ms hold ran Story -> Pro-Bending -> Options -> Exit. The Options
  save also needs a **net** settings change: `UIOptionMenu` state 4 compares 14
  fields at `0x5D96C0` on leave, so ON -> OFF -> ON requests nothing; one
  ON -> OFF does. On the device, `android_route_drive.ps1`'s "stick up to select
  Story" wrapped the main-menu cursor to Exit and cycled for 60 s - Story is the
  default entry, so confirm with A (and accept the OCR form `Sta Story Mode`).
  `am start` can print "unknown error code 10" while launching; wait 3 s before
  reading `pidof`. **`watchlog ... from=` is the next dispatch, not the writer**:
  for the checkpoint save it printed `0x63E900` (a resource constructor), while
  `debug.korra.icall=64EA50` caught the real site, `hap::HapSaveActionArea`,
  called twice from `0x641150` immediately before the `[0xCA6C28]=3` write.

- 2026-11-26 - "the engine exposes a committed frame count at `device+0x1E`, so
  the host can skip a partially filled tail" - **wrong: it is block-granular.**
  The count is the mixer's block size (`[mixer+0x424]` = 0x400, written by
  `0x00887200`, consumed by the fill `0x0088B510`); measured at every submit on
  both hosts it is only ever **0 or the full 1024 frames** (S24 147 s: 4604 and
  2502 blocks; Windows 115 s: 4102 and 2133; no other value). A non-zero block is
  copied whole out of the engine's mix buffer and a zero block zero-fills the
  whole slot, so a stale tail sits *inside* a block the engine calls full.
  `device+0x68` is not that count either: each fill `InterlockedIncrement`s it
  and `OnBufferEnd` `InterlockedDecrement`s it (IAT 0x8FD014/0x8FD018), i.e.
  filled-but-unretired blocks. Do not skip or zero a finite tail; the only
  host-legal filter stays the non-finite format rule.
- 2026-11-26 - "the huge finite values in the 6 ch movie voice are the host
  reading past a fill boundary" - **no: they are committed.** Every occurrence
  has the slice FNV taken at `SubmitSourceBuffer` equal to the one at the probe;
  the bad regions are contiguous across all six channels (c2 reaches exactly
  2000.0 = `0x44FA0000`) and Windows has 0 bad samples in the same two boot
  movies. They are the engine's own decode hand-off on this host. Do not filter
  finite words; the device's remaining menu clipping is the same block-granular
  stale tail with *finite* content.
- 2026-11-26 - "the 6x2 `SetOutputMatrix` array is source-major" - **wrong, and
  it inverted the movie downmix.** XAudio2's matrix is DestinationChannels x
  SourceChannels, row-major (`level[dest][src]`). Read source-major, the
  engine's `[1,0,.707,0,.707,0 | 0,1,.707,0,0,.707]` put LFE at 1.0 into the
  right channel and the front-right speaker into the left. Both shims now index
  `matrix[dest * src_ch + src]`; a 2x2 diagonal matrix is unaffected, so the
  2 ch menu path measured the same before and after.
- 2026-11-26 - "give DXVK a new HWND token per ANativeWindow bind, so a window
  change is visible" - **the driver refuses the second surface.** On resume
  `D3D9SwapChainEx::Present` sees `window != m_window`, builds a new
  `vk::Presenter` (which creates its `VkSurfaceKHR`) *before* releasing the old
  one, and `vkCreateAndroidSurfaceKHR` answered `-1000000001`
  (`VK_ERROR_OUT_OF_HOST_MEMORY`) because the previous surface on the same
  `ANativeWindow` was still alive; `Presenter::createSurface` then reported
  "Failed to create surface" and Present answered `D3DERR_DEVICEREMOVED` again.
  Keep ONE stable token for the app's life (what Win32 does with its HWND) and
  report the bind as a separate generation for the D3D9 lost/reset state.
- 2026-11-26 - "forward DXVK's HRESULT for a present it could not rebuild" -
  **wrong layer for a D3D9 device-lost event.** `D3D9SwapChainEx::Present`
  turns a failed swap-chain recreate into `D3DERR_DEVICEREMOVED` (0x88760870);
  the engine's Present wrapper (`sub_00759E70`) only knows success and
  `D3DERR_DEVICELOST` (0x88760868), so it returned 0 and the caller released a
  render object that was still referenced (SIGSEGV at `0x7524C0`). Answer the
  engine's contract from the host: DEVICELOST with no window, DEVICENOTRESET
  until Reset succeeds, and never call Present while the surface has no window.
- 2026-11-26 - "let a `dxvk::DxvkError` from `D3D9DeviceEx::Reset` unwind" -
  **it terminates the process.** `Reset` has no catch, and the throw crosses the
  lifted guest frames into `std::terminate` (`libc++abi: terminating due to
  uncaught exception of type dxvk::DxvkError`, exit `reason=5 status=6`). Every
  Reset/Present goes through a catch that answers `D3DERR_DEVICELOST`;
  `korra_guest` needs `-fexceptions` because the module's `cppFlags` disable
  them.
- 2026-11-27 — "three device runs of the same APK, the third after a force-stop"
  — **only two distinct runs existed.** `stage0_fix3_log.txt` was a byte copy of
  `fix2` (identical SHA-256), so the repeatability claim rested on a duplicated
  file. Hash the pulled logs before counting runs; identical size and timestamp
  are the tell. The same report's "7.5 fps" was 566 frames divided by 75 sample
  lines, not by the 83 s span (6.8 fps).
- 2026-11-27 - Replacing the 1 ms poll with a **per-object condvar queue**
  (signal-one per auto-reset set, broadcast only for a manual-reset event,
  `min(released, waiters)` per semaphore, a waiter count, and a re-test under the
  object lock immediately before the block) - **semantically right, boot unsafe:
  2 of 5 launches died with SIGSEGV in lifted guest code**. The queue passed the
  18 Stage 0 scenarios plus Q1-Q4 twice (`22/22`, `spurious=0` over 2,038 waits,
  `peak` waiters 1, worst set->wake 2 ms), and it does remove the shim cost (the
  1 ms sleep bucket 53.5 -> 0.6 ms/frame, the machine-lock re-entry 58.2 -> 3.1)
  and take the matched tutorial window from 119.8/106.5 to **85.8 ms** - but
  `s1fix1` died at t=106 s in `0x00829560` (`MEM32(NULL+4)`, the engine's
  block/link path) and `s1camp` at t=79 s in `0x008AF460` (a float bit pattern
  used as an array index), both `reason=2 status=11`, with the object table
  intact and `timeouts=0 fail=0`, so no wait was lost, fabricated or timed out.
  Reverted in full; nothing ships. Suspect (unproven) that the 1 ms poll was a
  latency floor hiding a loader race - the `slot: fn=00000000` dumps predate the
  queue - so settle that before retrying. The 72.8 ms the render thread then
  spends parked on its workers is the machine lock's cost, i.e. Stage 2's, not a
  wake problem.
- 2026-11-27 - "The queue's 2 SIGSEGVs are a loader race that the 1 ms poll hid,
  and the `slot: fn=00000000` dumps prove the pool was woken early" - **the
  second half was an artifact of the probe**. The `slot:` lines read
  `ka_thread_self_param()`, the per-thread `CreateThread` parameter block
  (`0x34627140 + 0x1400*n`, `[+0] = 0x1000`), not the pool slot; they appear
  in the *baseline* logs too, and with a guard that requires `MEM32(param)` to
  be a heap pointer the count is 0. Reading them as publish-order evidence cost a
  wrong hypothesis. The first half survives in a sharper form: crash 1
  (`0x00829560`, pool-free unlink with a NULL header link) reproduces with
  **no queue code at all** by setting `debug.korra.wait_us=100` (1 of 5
  launches) while 1 ms is 0 of 9, so the 1 ms poll - not the queue - is what
  hides it. Next: one probe at the pool free entry (`0x00828D80`) that logs
  the block header before the free and at the next allocation, and the same
  load on the Windows oracle.
- 2026-11-27 — "dump the 0x00828D80 free by reading the span under ECX" —
  **the wrong register, and the dump can fault.** On entry ECX is only
  sometimes the block: the call is (pool index, block), and the log has
  `ecx=00000001`, `ecx=C0000002`; the 268 readable frees were just the
  callers that happened to leave the block in ECX, and the unguarded span
  died at 86.7 s reading `0xBFFFFFE2`. Read `args[1]` = `[esp+8]` and guard
  every span dword with `VirtualQuery` (`src/host/pool_watch.c`,
  `KORRA_POOLWATCH=1`); the unbiased sample is 12,500 frees, 4,107 with size
  bit 1, all valid.
- 2026-11-28 — chaining `native32_post_hook` from a new probe to "the hook that was
  installed" — **closes the chain into a cycle and kills the boot**. `draw_probe.c`
  re-installs its own post hook from a 500 ms watchdog, so it later sits *above* a
  probe whose saved "previous" already points at it: probe -> draw -> new probe ->
  draw, and the process dies 0.2 s in with `0xC00000FD` at the first instruction of
  the hook (`build\korra_recomp.map` resolves the fault address to `_sp_post`), which
  reads like a guest stack overflow and is not one. `perf_probe.c` already never
  chains; `src\host\oracle_probe.c` does the same and adds a per-thread depth guard.
  The same watchdog silently *displaces* other probes: with `KORRA_DRAWPATH=1`,
  `KORRA_TRACE_SCENE=1` printed zero `[scene]` lines and the draw census reported
  `frames=0 draws=0` while counting 11.6 M bridged calls. Do not run two post-hook
  probes together on this host until the hook is a list.
- 2026-11-28 — screenshotting the running oracle with `CopyFromScreen` — **blocks
  forever at 30-50 fps**. Three attempts (whole screen, window rect, and with
  `KORRA_WINDOWED=1`) never returned from the call; the same code returned fine in
  the same session on the ~1 fps `flow=0x9` area. `scripts\snap_window.ps1 -ProcessId`
  is therefore only usable on a slow/static screen. Any rung that needs proof *as a
  picture* of live gameplay has no working capture path yet; take the measurement
  from a probe line instead, or find a readback that does not go through GDI.
- 2026-11-28 — "the t=54-55 s freeze and the `flow=0x9` black frame are properties
  of the current build" — **both are negatives**. Four 90 s runs (no pad, `KORRA_PAD`,
  `KORRA_PAD=1 KORRA_PAD_AUTO=1`, and the *same* `run_m4c.exe` that froze on
  2026-11-22) all passed 88 s with tick > 0 and presents > 0, so the freeze is not
  PAD_AUTO-dependent and not a build regression; the New Game route reaches
  `flow=0x9 inst=0x1 step=0xFFFFFFFF mode=2 pool=34` and renders (screenshot mean
  76.0-76.5 at 100/112/119 s). Do not re-open either from a note; re-open only from a
  fresh instance, and dump `KORRA_STALLPROBE=1` for the freeze.
- 2026-11-28 — "injected keys do nothing because the DInput keyboard is never
  acquired" — **wrong, and now measured**. The engine creates two DInput devices
  (keyboard cb=256, mouse cb=20), sets format and cooperative level 0x0A, calls
  `Acquire` (`DI_OK`) once and then `GetDeviceState` every frame (3,963 calls in
  117 s, `DI_OK`). The state is all zero, and a 150 ms `keybd_event` hold of Enter or
  DOWN never makes it non-zero, while `GetAsyncKeyState` sees it. The keyboard
  automation route is therefore the XInput stub (`KORRA_KEYS=1`), not an acquire fix;
  a DInput-device shim would be the alternative and is not in `src\host`.
- 2026-11-28 — **correction to the two entries above** (do not delete them; this is
  what the later measurement says). (1) "the *same* `run_m4c.exe` that froze on
  2026-11-22" is wrong: the log's header is `korra_recomp 2026-11-22 00:25:31` and
  `build\run_m4c.exe` was written `00:41:18`, 16 minutes later - same name, later
  build, and the exact freezing binary is not on disk. Four clean runs therefore do
  not show "not a build regression"; at the historical 1/13 rate they are expected
  `1-(12/13)^4 = 27 %` of the time by chance, so the freeze was **not detected at
  ~27 % power** and stays open. (2) The DInput census sampled the state buffer only
  on a site's *first* poll, so "the state is all zero" and "no NONZERO line" were
  statements about one poll at boot. After the probe fix (`408ba43`, every poll
  sampled; the mouse site's `or8` changing 0x00 -> 0xFF at t=1.6 s is the
  instrument's own check) the answer is: keyboard `or8=0x00` across 120 s with
  300 ms Enter and DOWN holds while `keybd_event` -> `GetAsyncKeyState` returns
  `0x8001` - **zero while held**, so the injection never reaches this engine's
  DInput state buffer. `KORRA_KEYS` remains off by default and **unproven**: the
  scene globals do not move at the menus and the engine's pad accumulator did not
  change in the one run that watched it, with the driver never forcing the
  foreground.

- 2026-12-01 - "The Windows oracle's 17.5-25 ms first area is a baseline I can
  re-measure" - **not reproducible on this build, and the route is the reason.**
  `PAD_AUTO` taps from 12 s but the title only appears at t~55-66 s (CRIWARE
  splash 40 s), and the 2026-11-28 New Game timeline taps at 44/47/53 s land on
  the splash; the working route is OCR-driven A-only (markers must be fragments:
  Windows OCR reads "PRESS ANY BUTTON" as "PK ESS ANY BUT TON") through ~30 s
  auto-save and ~30 s controller notices to Story -> Continue. Boot-to-menu is
  ~190 s, and `Continue` reaches LOADING at ~145 s and then livelocks: pool
  73 -> 94 and stops, `tick=0/s`, 107/107 main-thread EIP samples in
  `WaitForSingleObject`, `natcalls=0`, process still 1.3-1.5 cores,
  `oth-nat WaitForSingleObject` 6-15 s/s. Do not read the title/notice/load
  frames (100-2500 ms) as gameplay. Next: the load livelock is the pool/job
  defect the guard session owns, not a perf sample.
- 2026-12-01 - "Dropping `volatile` (`build_host.ps1 -Fast`) is the cheap
  translation win" - **neutral again, measured on the boot/menu state**: 33
  one-second samples per arm, same route, same session, generated objects
  identical: `dt` 24.44 -> 22.37 ms (delta -2.07, pooled SE 1.69), main-thread
  busy 4.37 -> 4.14 ms, process CPU per frame 32.65 -> 29.24 ms (delta -3.41,
  SE 2.82); the three default-arm control runs average 21.8 ms, so the fast arm
  is inside the spread. Translation is not the lever; same conclusion as the
  2026-11-20 45.3 vs 45.7 fps.
- 2026-12-01 - "raise the timer resolution so the oracle's 1 ms `WaitForSingleObject`
  polls cost 1 ms" - **cannot be done from here.** `Sleep(1)` on this machine
  averages 16.06 ms and `timeBeginPeriod(1)` in a holder process moved it only
  to 15.37 ms, so a poll that misses costs ~15.6 ms regardless. Measured poll
  cost per miss: 1.6 ms (healthy menu), 3.5 ms (idle title), 15.4 ms (the
  Continue load). The device pays 1 ms per poll by construction, so the oracle
  is 3-15x worse per missed poll - the oracle/device frame difference is not a
  like-for-like CPU comparison. Next: a host wait that does not round to the
  tick would be the oracle-fidelity fix, not a device win.
- 2026-12-01 - "the `[perf]` EIP histogram tells you which lifted TU is hot" -
  **only for the main thread, and it is almost never in lifted code**: 27,309
  samples over 259 s were 71.8 % native waits, 27.4 % `win32u`/`ntdll` (message
  pump and waits) and 0.8 % host code; in the boot/menu seconds the host share
  was 2.4 % (80 samples), half of them `_mach_lock`, and lifted code ~27 samples
  (0.8 %) with `recomp_0053` at zero. Use the `-Fast` A/B for translation
  questions, not the histogram, and read a high `proc` core count as workers
  overlapping outside the lock.

- 2026-12-01 - "the `-Fast` arm that read `FIGHT!` shows dropping `volatile`
  matters for the load" - **no: luck.** Replayed the identical route on both
  arms: default reached LOADING at 238-249 s and never reached the HUD (10 fps
  bursts, 0 fps seconds, a 3.4 s frame, pool 94); `-Fast` reached LOADING at
  226-233 s and by t=260 was `tick=0/s` with 104/104 main-thread samples in
  `WaitForSingleObject`, `natcalls=0`, 1.47 cores, pool 94. 1 of 4 `Continue`
  runs passes, and the pass sampled 324-747 ms frames - not the 17.5-25 ms first
  area. Do not read one pass as a build difference; the load livelock is
  intermittent like the device freeze. The pool guard is Android-only
  (`debug.korra.poolguard` -> `__system_property_get`), so the oracle cannot
  test it without new host code.

- 2026-12-01 - "the Continue load livelock has a holder I can name" - **no: the
  wait-target census finds none.** `KORRA_WAITPROBE=1` (`src/host/wait_probe.c`)
  printed every thread's in-flight wait with its handle, timeout, caller, age,
  the object's real type/state and its creator, once a second through three
  Continue runs. The passing run and the stalling runs have the **same table**:
  the same four pool workers parked from t~42 s on slot sems a destroyed pool
  left behind (`0x7414E0` waiting `0x804/0x93C/0x988/0x9A0`, never posted), the
  same `ops=0` event `0x534` waited on since t=1, the same async-request wait at
  `0x740CC0`, and the pool's other five slots still completing jobs every
  10-100 ms. The load is a throughput collapse, not a deadlock: 22-27 of the
  **57** threads sit in `ntdll+0x7A19C` (`WaitOnAddress`, the machine lock's
  1 ms parking) at every sample, the frame thread makes 0 bridged calls, and no
  thread is ever sampled in lifted code. Next: the lock's parking timeout or the
  Stage 2 thread-local register file - both pcrecomp changes, not host ones.
- 2026-12-01 - "the process has 24 threads" - **it has 57.** `perf_probe.c`'s
  `thread_census` stops at 24 (`printed < 24`); read that cap as a cap. The
  census also counts Windows thread-pool workers (`0x7A1CC`) and the host's own
  probe threads, so a guest-thread count needs the EIP list, not the entries.
- 2026-12-01 - "a longer machine-lock parking timeout cuts the WaitOnAddress
  storm" - **no, and the storm is not the timeout.** `native32.c:110` parks
  `WaitOnAddress(&g_tk_serving, &cur, 4, 1)`; `:127` already pairs it with
  `WakeByAddressAll` on every unlock that has a queued ticket, and
  `WakeOnAddress`'s compare (against `cur` re-read at `:107`) makes a missed
  wake impossible, so a longer timeout only slows the backstop. Measured on the
  same Continue route with `MACH_PARK_MS=16` (one local pcrecomp constant,
  reverted): 2 stalls + 1 pass in 3 runs (baseline 2+1), 23.9-25.9 parked
  threads per stall sample (baseline 23.7-28.6), stall frame medians 2957/3905
  ms (baseline 4205/1017). The queue is never empty in this state, so every
  hand-over wakes all 20-30 waiters regardless of the timeout. Next: the Stage 2
  spike (plan 5.3), not a lock parameter.

- 2026-12-01 — "a host table is what Stage 2 has to un-serialize" — **only
  2.7-2.9 % true.** `KORRA_LOCKPROBE=1` (`src/host/lock_probe.c`, `d952b0d`)
  charges each bridged call two QPC windows on the calling thread: `rel`
  (pre_hook -> post_hook, the machine **released**) and `gap` (machine **held**).
  In the healthy boot/menu state (34-36 s per run, two runs) the engine's own
  wait objects are **97.1-97.3 %** of bridged time (64-70k calls/s, 285-306
  us/call); D3D9 is 1.7-1.8 % and 63 % of host-table time; audio 0.09 %; file
  0.01 %; the machine-held bucket is 1,631-1,660 ms/s and contains guest code,
  no table. Structural reason: `native32.c` releases the lock at :367 and
  re-takes it at :413, so no bridged table is under it - only shims and probes
  are. D3D9's per-call cost is the one that grows under load (25-28 us healthy,
  325-713 us in the stall, absolute ms/s rising while its rate falls 18-40x).
  Next: the phased Stage 2 plan (register file -> atomics -> ticket removal ->
  tables in that order), not a table fix.

- 2026-12-01 — "the register file can just become `__declspec(thread)`" — **mechanically
  correct, 32 % slower on the oracle; reverted.** The full change (RECOMP_TLS on
  every register-file declaration, `mstate` reduced to a depth, no
  `regs_load`/`regs_save` at the crossing, ticket untouched) boots, renders the
  menu, reaches LOADING and stops at pool 94 with no fault - but the menu-state
  frame median goes **20.50 -> 27.00 ms** (+6.5) against an identical-binary
  spread of **0.7 ms** (19.80/20.30/20.50 over three runs). `main` 3.79 -> 4.49
  ms, `gap` 1,439 -> 1,653 ms/s, `rel` 19,589 -> 21,074: every lifted stretch
  costs more, spread over all threads. Cause: MSVC x86 resolves
  `__declspec(thread)` through `_tls_index` on every access and can no longer
  keep a guest register in a host register; the binary grew 138 -> 218 MB. Next:
  reach the CPU block through a base the compiler can keep (reserved host
  register -> relift; or a swapped pointer; or `RECOMP_LOCAL_REGS`), not through
  TLS storage. Scope correction: 28 `&g_xmm[i]` address-taking sites exist in
  the generated tree (harmless for TLS, but "no register address is taken" was
  only true of the integer registers).

- 2026-12-02 — Building after a `recomp_types.h` change with plain
  `build_host.ps1 -LocalRegs` — **linked a stale exe**: the script's
  incremental rule compares each `.c` against its `.obj` only, so a
  header-only patch compiled "0 of 103 sources" in 7 s and relinked the
  pre-patch objects. Caught before any run ("0 compiles for a header change"
  is itself the tell). Any pinned-tree header change needs `-Clean` on every
  object tree that includes it; the Android ninja build tracks headers
  correctly and does not.

- 2026-12-04 - Reproducing the tapped Windows route with blind 3 s A-taps
  (no OCR) - **walked the run into New Game**: the extra taps the OCR gate skips
  (the baseline pressed only at 39/42/45-51/57-63/69/72, never 54/66) landed on
  transition frames and steered the Story submenu to New Game (`flow=0x9
  mode=2 pool=34`, the documented New-Game signature) instead of Continue
  (pool 94), silently voiding a Continue-load soak sample. The A-tap gate is
  load-bearing: gate on the OCR fragments that survive (`ANY BUT`,
  `Auto-Save`, `Controller`, `Bendin`, `Resume the game`), and stop tapping
  after the Continue tap. WinRT OCR from PowerShell 5.1 needs
  `$sf.OpenReadAsync()` -> `IRandomAccessStreamWithContentType` ->
  `BitmapDecoder::CreateAsync($ras)` (the projected `CreateAsync` takes a
  stream, not a StorageFile; pwsh 7 has no WinRT projection at all).

- 2026-12-04 - Trusting the banked "libatomic lock" fallback for the arm64
  `cmpxchg8b` lowering - **wrong for NDK r28 clang**: the `__atomic` builtins
  compile to *outline atomics* (`__aarch64_cas8_acq_rel` etc.), which take the
  LSE `casal` path or an `ldaxr`/`stlxr` loop - and both **fault on a misaligned
  operand** instead of locking. Read the emitted helpers with `llvm-objdump`
  before repeating a lowering description from a doc; the wrapper's natural
  alignment requirement (8 B for `cas8`) is the real device caveat, not its
  cost.

- 2026-12-04 - Gating `KORRA_PERCPU=1` as a pure back-edge-yield drop while keeping the entry ticket - **hangs the boot 2/2 deterministically** (window created, then a lifted import-free spin holds the ticket from t~2 s; tick=0, natcalls=0, no bridge crossing ever again). A runtime yield gate needs no relift (the hook is a pointer), but the yield is load-bearing for progress, and every inter-procedural transfer still funnels through the shared globals under both builds, so a yield-drop cannot reach the pass row anyway. Do not re-try a yield-only flag expecting concurrency; the next shape is per-thread register state (a lifter/relift change), not a runtime knob.

- 2026-12-04 - The queue re-run with a quarantine ring and a post-lock classifier
  listening from the start - **five post-free payload mutations and one
  SIGSEGV in six queue launches, no historical NULL-link fault; the queue stays
  out.** The quarantine (`debug.korra.poolq=1`, commit `b6036d6`) records every
  pool free with a payload checksum including `[block+size-4]`, verifies at
  FIFO eviction and from the crash handler, and drops reused/coalesced chunks;
  a clean 12,288-free validation had 0 victims, 0 double frees. The classifier
  (`debug.korra.poolclass=1`, `9d42cb4`) is the read-only Q2 walk from
  `region+0xC70`; 200 sampled walks on the poll arm found the chunk with
  `adj=1`, A bit0 and bin membership correct, but the `prev==0` suspect path
  never fired. The queue (`480c510`) passed 22/22 twice and `spurious=0` over
  696,939 waits, and cut the matched window 85.3/110.4 -> 49.0 ms, but `q5`
  died at t=95 s in coalesce `0x00829880` on a wild `free(block=0x40000000)`
  (pool 4, size `0x3FFFFFF8`, write `0x7FFFFFF8`, tid 4109), and three more
  clean queue runs recorded 5 mutations (all loader tid 4109, pool 3,
  still-free, same size, critical tail word intact) - the poll arms had 0.
  The quarantine is record-and-verify, not a no-reuse allocator; the host has
  no legal hook to withhold a block from lifted guest code. Writer still
  unnamed (no byte offset/caller), so the next instrument must name the
  offset or the q5 caller; do not re-run the queue blind. 11/12 device runs,
  5 builds (two 29-35 s rebuilds for instrument defects), 4 commits, no
  Windows game run, guard off, no M3/M4/M5 tick.
- 2026-12-04 - Offset-naming without a word shadow (whole-payload FNV only)
  - **cannot name the mutation site**: the quarantine's five hunt victims all
  read `mutation=payload` with an intact tail word. Fixed with per-16 B
  segment checksums + a 256 B word shadow at LeaveCS (`7366461`): the next
  two victims localized to payload offset 8 (first hashed word, pool 3, tid
  4109, 5-6 words changed, tail intact). `atid=0` is the amap's lossiness
  (pre-enable/table/non-hooked), not a second allocator. Do not read
  `fret`/`from=` as the caller (dummy returns); the writer PC needs the
  scoped store-watch (b), proposed not built.
