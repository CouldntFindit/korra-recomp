# Toolchain pin (verified 2026-11-19)

`pcrecomp` moves fast and deletes branches, so the pin is a **commit**, not a
branch name. The `nfsu2-fixes` branch named in older notes no longer exists and
its commit `b278e8a` is not fetchable — this pin supersedes it.

| Item | Value |
|---|---|
| Repo | https://github.com/sp00nznet/pcrecomp (note: `sp00nznet`, not `sp00z`) |
| Base commit | `35548b8` — *disasm32: straight-line code longer than the scan window is decoded to its end (#50)*, upstream HEAD on 2026-10-04 |
| Branch used here | `korra-base` (local) |
| Branch head | **`26ab485`** (2026-12-15) - `35548b8` + patches `0001-0014` + MP2-0001 + Korra-0001-0008 + Korra-0003b + Korra-0010 + Korra-0012 + Korra-0013 + Korra-0014 + Korra-0015 |
| Patch series | `nfsu2-recompiled/patches/pcrecomp/0001…0014` — all apply cleanly, in order, on `35548b8` |
| Extra patch | `maxpayne2/patches/pcrecomp/0001-seh-frames-and-or-xor-conditions.patch` — applies cleanly on top |
| pcrecomp `main` @ 2026-11-18 | **not usable**: only patch 0001 applies, the rest conflict (the runtime was restructured: `native32` split, `difftest.py` moved). Do not "just upgrade". |

Reproduce:

```powershell
git clone https://github.com/sp00nznet/pcrecomp.git ..\pcrecomp
cd ..\pcrecomp
git checkout -b korra-base 35548b8
Get-ChildItem ..\nfsu2-recompiled\patches\pcrecomp\*.patch | Sort-Object Name |
    ForEach-Object { git apply $_.FullName }
git apply ..\maxpayne2\patches\pcrecomp\0001-seh-frames-and-or-xor-conditions.patch
```

What the patch series buys us (from its own subjects):

| Patch | Effect |
|---|---|
| 0001 | `pe_analyze`: a code range is the adjacent code section |
| 0002 | `lift32`: MMX/SSE/SSE2 through one lane-generic emitter |
| 0003 | `RECOMP_STRICT_ICALL`: unresolved indirect calls get routed/reported |
| 0004 | `lift32`: `lahf` from lazy flag state; `fnstenv`/`fldenv` |
| 0005 | `RECOMP_BACKEDGE` before backward branches (guest thread fairness) |
| 0006/0007 | `native32` pre/post call hooks, `native32_add_name` |
| 0008 | `fnstsw`/`fnstenv` report x87 TOP; fair native scheduling |
| 0009 | explicit sign tests for signed conditions (MSVC `/O1` correctness) |
| 0010 | `RECOMP_NATIVE_RANGE`: run a VA range natively (bisection) |
| 0011 | `native32`: save SSE state (xmm + mxcsr) per guest thread |
| 0012 | optional non-volatile guest memory model |
| 0013 | `RECOMP_HOOK`: host hooks before chosen instructions |
| 0014 | `RECOMP_X87_WINDOW`: sliding window FPU state |
| MP2-0001 | SEH frames; `or`/`xor` condition semantics |
| **Korra-0001** (ours, `1a8cb93`) | `lift32`: REP/REPNE prefix on RET is a hint, not an unimplemented instruction (`F3 C3` in LoK's CRT startup) |
| **Korra-0002** (ours, `346a509`) | `lift32`: `cmpxchg` / `cmpxchg8b` (MSVC interlocked ops, 162 sites) and capstone's `fcomi`/`fcompi`/`fucomi`/`fucompi` names (430 sites) |
| **Korra-0003** (ours, `d3f7803`) | `lift32` + `recomp_types.h`: `bsf` / `bsr` and portable `RECOMP_BSF/BSR` |
| **Korra-0004** (ours, `b0b2ce2`) | `lift32` + `recomp_types.h`: `pcmpistri` carries **SF and OF** as well as ZF/CF, packed into `FK_EFLAGS` via `recomp_pcmp_eflags`. Without it every `ja`/`jae`/`jno`/`jns` after a `pcmpistri` was a constant, so MSVC's SSE4.2 `strstr` could never accept a match (6 sites in LoK; 0 lift failures) |
| **Korra-0005** (ours, `dc18f83`) | `recomp_types.h`: portable `pcmpistri` rewritten — all four data formats (word mode `0x0D` included), the equal-ordered validity window (empty needle ⇒ index 0/CF=1; needle must fit before `b`'s null), the equal-each lane mask along the longer operand, masked-polarity XOR on `b`'s valid lanes, and hardware ZF/CF/SF/OF (SF = "any null in `a`", not IntRes2[15]). Word mode returns the element index; the lifted code applies its own `*2`. **No relift** — recompile only |
| **Korra-0006** (ours, `5cfccf3`) | `lift32` + `recomp_types.h`: `FCOMI/FCOMIP/FUCOMI/FUCOMIP` publish their EFLAGS image via `recomp_fcomi_eflags`, so `LAHF`/`PUSHFD` after the compare report ZF/PF/CF instead of the flags of an earlier instruction (8 real `fucompi; fstp st(0); lahf` sites). **Codegen change - requires a relift** (37,029/37,029, 0 failures) |
| **Korra-0007** (ours, `82495cb`) | `native32.c` runtime only: the per-thread machine state is a `__declspec(thread)` pointer instead of a `TlsGetValue` slot (three API calls and a LastError clobber per bridge crossing), `mach_unlock` wakes only when a ticket is actually queued, and a waiter spins 4096 times before sleeping. **No relift** - recompile only. Measured neutral in Korra's first area (45.3 fps avg vs 44.9) |
| **Korra-0008** (ours, `9459f22`) | `disasm32.py`: `table_entries` reads a jump table **below** its displacement as well as above it. A negative index (CRT memcpy: `jmp [ecx*4 + 0x77A8C4]`, ecx -7..0) keeps every arm below, so those switches lifted to `RECOMP_ITAIL` and resolved to nothing at runtime - Korra's memcpy remainder silently copied nothing. Guards: contiguous code run only, no entry pointing into the table itself, every arm within 0x40000 of the table. **Re-catalog + relift**: 37,029 -> **37,327** functions (+298 reachable only through those arms), 37,327/37,327 lifted, 0 failures |
| **Korra-0003b** (ours, `e887ef2`) | `recomp_types.h` only: `recomp_bsf32`/`recomp_bsr32` return 0 with the zero-source flag set instead of shifting a zero operand forever (`while (!(v & 0x80000000u)) v <<= 1;`). Measured at function level: the old body does not return, the new one answers 0. **No relift** - recompile only |
| **Korra-0010** (ours, `09b3465`) | `recomp_types.h` only: `CPUID_impl` on a non-MSVC host emulates leaf 0/1/7/0x80000000/0x80000001/0x80000002-4/0x80000006 instead of doing nothing. The no-op left the guest's registers at their inputs, so leaf 0 reported max-leaf 0, leaf 1 was skipped and every feature query answered 0 - which made Korra's framework start abort at `0x847BDE` with `0x4C` ("this CPU has no SSE") before its first 3 MB pool create. Advertises SSE..SSE4.2 + POPCNT, no CX16/AVX. **No relift** - recompile only. On-device: framework start 3, first `Present` |
| **Korra-0012** (ours, `4e13127`) | `recomp_types.h` only: `RECOMP_ICALL`/`RECOMP_ITAIL` publish `RECOMP_REGS_OUT()` before `recomp_lookup_import`, because the import bridge may read the global register file at dispatch, before the shim runs (Korra's `ka_vtable_note_import` reads `MEM32(g_esp)` to decide the COM `this`-convention). Under `RECOMP_LOCAL_REGS` the globals still held the last boundary's values at that point, so the d3d9 bridge read the stale entry `esp` and arm B SIGSEGV'd 2/2 at the first COM slot (`obj_of` <- `d9_a32`, 2026-12-02 step 1b). Under the default build `RECOMP_REGS_OUT()` is a no-op, so the patch is invisible there. **No relift** - recompile only (both build trees; `build_host.ps1` is incremental by `.c` timestamp, so a header change needs `-Clean`) |
| **Korra-0013** (ours, `042250b`) | `lift32` + `recomp_types.h`: locked RMW guest atomics. `lock cmpxchg` (8/16/32), `lock cmpxchg8b` and `lock xadd` now emit `RECOMP_CMPXCHG*`/`RECOMP_XADD32` wrapper calls, and every `xchg` with a memory operand (implicitly locked on x86, prefix or not) emits `RECOMP_XCHG8/16/32`; unlocked and `reg,reg` forms keep the plain emission. The wrappers live in `recomp_types.h`: MSVC lowers to the `_Interlocked*` intrinsics (the exact locked x86 instructions, native TSO - availability compile-probed on the pinned MSVC first); clang/gcc lower to `__atomic` builtins with the RMW at ACQ_REL and CAS failure at ACQUIRE (the `ldaxr`/`stlxr` shape on arm64 - **NDK clang arm64 compile-checked only, codegen not device-verified**); any other compiler keeps the plain RMW. Each wrapper returns the value a plain read observed, and the CAS stores only on a comparand match, so the lifted flag pairs - and depth-1 flag images - are bit-identical. Korra site census: cmpxchg 164 instances (byte 59/dword 105, no word), cmpxchg8b 10, xadd 3, xchg-mem 164 instances over 117 VAs - **byte 59 + dword 58** (the 2026-12-02 bank's "word 58" was a mislabel; verified against the original bytes `87 /r`). A sub-8-aligned cmpxchg8b site takes libatomic's lock on arm64: correct, slower (caveat banked, unmeasured). **Codegen change - requires a relift** (37,327/37,327, 0 failures; the pre/post line count is identical: 12,652,837) |
| **Korra-0014** (ours, `5429c7f`) | `native32.c` runtime only: opt-in `KORRA_PERCPU=1` (new knob, default OFF = today's ticket everywhere, shipping behavior byte-identical when unset) drops the per-back-edge yield hand-over (`native32_yield` early-returns; the entry hold and the bridge's leave/enter pair are unchanged). Fail-closed: read once at `native32_init` via `GetEnvironmentVariableA`, one log line when set. Measured 2026-12-04: the flag arm hangs the boot deterministically (2/2, tick=0/natcalls=0 from t≈2 s, a lifted import-free spin holding the ticket) while the unset arm on the same binary is identical to the banked ticket builds - **no relift** (the yield is a runtime hook, emission unchanged), negative result, flag stays OFF. See `docs/FINDINGS.md` 2026-12-04 ticket-removal entry |
| **Korra-0015** (ours, `26ab485`) | `recomp_types.h` + `recomp_simd.h` only: per-thread CPU-state globals via new `RECOMP_TLS` (`__thread` on GCC/Clang, `__declspec(thread)` on MSVC; `RECOMP_TLS_WEAK` for the header-defined weak variables: `__attribute__((weak)) __thread` on ELF, plain `selectany` on MSVC because MSVC rejects selectany+thread). TLS applied to `g_eax`..`g_ebp`, `g_st`/`g_fp_top`/`g_fpu_cw`, the X87-window storage, `g_flag_*`, `g_seg_*`, `g_mm`, `g_st_i64`, `g_xmm`/`g_mxcsr`, `g_fs_base`/`g_gs_base`, `g_cur_func`, `g_backedges` and the per-thread ICALL rings `g_icall_*`. Left host-global on purpose: `g_mem_base`, `g_cpuid_*` masks, `g_native_lo`/`g_native_hi`, `g_enter_trace`/`g_enter_idx` (definitions live in unowned `recomp_trace.c`/`ns_core.c`), `g_cur_import` (declared without TLS in unowned `recomp_trace.h`; diagnostic string, unused on Android), and `recomp_bsf_*` diagnostic counters and `recomp_yield_hook`. Android host (korra-recomp `spine_android.c`): every TLS variable is defined with the same `RECOMP_TLS`; `g_ts` stays `__thread`; `ka_thread_attach` initialises the TLS register file directly per thread (`regs_tls_reset`: zeroed eax..mm/st/xmm/flags, `esp`, `fs=tib`, `fpu_cw=0x027F`, `mxcsr=0x1F80`) for main and worker threads; `tstate` drops its eax..mm fields; `mach_enter`/`mach_leave` no longer copy the register file (each thread owns its TLS); `regs_save`/`regs_load` remain as a local snapshot only for `hle_call_guest`'s nested same-thread calls. `g_import_calls` is atomic; watchdog/stall probe no longer reads TLS of the machine holder: it uses the `g_wd_fs`/`g_wd_depth` mirrors and the SIGURG handler (runs on the holder thread) captures the holder's `g_esp`/`g_cur_func`. Android CMake turns `RECOMP_LOCAL_REGS` on by default (`KORRA_LOCAL_REGS` and new `KORRA_TLS` option both default ON; `app/build.gradle.kts` still injects `-DKORRA_LOCAL_REGS=OFF` unless `-PkorraLocalRegs` is given, hence the `KORRA_TLS` fallback); no `-ftls-model` flag - default general-dynamic is dlopen-safe. **No relift** - recompile only. Note: the reverted Windows-only TLS attempt was Korra-0011; this is the Android arm64 build. Android arm64 compile check (`gradlew --no-daemon -PkorraLinkGuest=ON -PkorraWithDxvk=ON -PkorraDxvkSource=<reference dxvk-native> :app:assembleDebug`): **BUILD SUCCESSFUL** (15m 6s; `KORRA_TLS=ON` with gradle-injected `KORRA_LOCAL_REGS=OFF`; compile_commands show `-DRECOMP_LOCAL_REGS`; linked libkorra.so has 79 TLS symbols incl. `g_eax`, `g_st`, `g_xmm`, `g_fs_base` and weak-TLS `g_flag_k`/`g_backedges`; no device run) |

**Not in the pin - measured and reverted.** A `Korra-0011` TLS register file
(`RECOMP_TLS` on every register-file declaration, `mstate` reduced to a depth,
`regs_load`/`regs_save` gone from the bridge, ticket untouched) was written,
built and measured on 2026-12-01: mechanically correct, but the menu-state frame
median went 20.50 -> 27.00 ms against a 0.7 ms identical-binary spread, so it
was reverted unmerged and the pin is unchanged. The record and the design
consequence are in `docs/FINDINGS.md` (2026-12-01 Stage 2 step 1). Reproduce the
revert with `git status` in this tree: it is clean at `09b3465`.

## Local environment

| Item | State |
|---|---|
| Python | 3.15.1 (`%LOCALAPPDATA%\Python\pythoncore-3.15-64\python.exe`) |
| capstone / unicorn / pefile | 5.0.7 / 2.1.4 / 2024.8.26 — installed |
| Git | 2.56.0.4 (installed 2026-11-19 via `winget install Git.Git`) |
| MSVC | **VS 2022 Build Tools 17.14.45**, MSVC **14.44.35207**, Windows SDK **10.0.26100.0** — installed to `<workspace>\msvc` (custom path, at the user's request so it can be deleted as one folder) |
| CMake / Ninja | none — `scripts/build_host.ps1` drives `cl`/`link` directly (vcvarsall x86 + response file) |
| Android SDK / NDK | **installed 2026-11-20** — see the "Android toolchain" section below (blocks M3) |
| Java | OpenJDK 21.0.12 (Gradle-capable) |
| Ghidra | 12.2 PUBLIC at `%LOCALAPPDATA%\Programs\ghidra_12.2_PUBLIC` (optional) |

Reference toolchain in the source projects: MSVC 14.51 x86, Android NDK
28.2.13676358, LLVM/clang 22 via `clang32.bat` (`--target=i686-pc-windows-msvc`).
Match MSVC 14.51 if the lift hits codegen errors on a newer toolset.

## Android toolchain (M3, installed 2026-11-20)

Installed at the project root, the same way MSVC was, so the whole SDK can be
deleted as one folder: `<workspace>\android-sdk`.
Cloud sync is disabled on this machine, so keeping it inside the workspace
does not upload ~4 GB.

| Item | Exact version | Path |
|---|---|---|
| Command-line tools | `1.1.16919734` (Android CLI; `sdkmanager` reports `cmdline-tools 23.0.0`, deprecated but working) | `android-sdk\cmdline-tools\latest` |
| platform-tools | `37.0.3` | `android-sdk\platform-tools` (`adb.exe`) |
| SDK platform | `android-36`, package revision 2 | `android-sdk\platforms\android-36` |
| Build tools | `36.1.0` | `android-sdk\build-tools\36.1.0` |
| NDK | **`28.2.13676358` (r28c)** — the same release the nfsu2 reference toolchain uses | `android-sdk\ndk\28.2.13676358` |
| CMake (SDK package) | `3.31.5` | `android-sdk\cmake\3.31.5` |
| JDK (Gradle) | Temurin `21.0.12.101` | `C:\Program Files\Eclipse Adoptium\jdk-21.0.12.101-hotspot` |
| Gradle | `8.14.3` (wrapper, committed) | `android\gradle\wrapper` |
| Android Gradle Plugin | `8.13.2` | `android\build.gradle.kts` |
| GameActivity / AppCompat | `4.4.2` / `1.8.0` | `android\app\build.gradle.kts` |

Reproduce the SDK install (PowerShell; the `/` package form matters, see the
notes below):

```powershell
$sdk = "<workspace>\android-sdk"
$env:JAVA_HOME = "C:\Program Files\Eclipse Adoptium\jdk-21.0.12.101-hotspot"
Invoke-WebRequest -UseBasicParsing `
  -Uri "https://dl.google.com/android/repository/commandlinetools-win-16111833_latest.zip" `
  -OutFile "$env:TEMP\cmdline-tools.zip"
Expand-Archive "$env:TEMP\cmdline-tools.zip" "$env:TEMP\cmdline-unpack"
Move-Item "$env:TEMP\cmdline-unpack\cmdline-tools" "$sdk\cmdline-tools\latest"
& "$sdk\cmdline-tools\latest\bin\sdkmanager.bat" --licenses   # answer y to all
& "$sdk\cmdline-tools\latest\bin\sdkmanager.bat" `
    "platform-tools" "platforms/android-36" "build-tools/36.1.0" `
    "ndk/28.2.13676358" "cmake/3.31.5"
```

Three notes worth their kilobytes:

1. `sdkmanager.bat` re-parses its arguments through `cmd`, which splits on `;`,
   so `"ndk;28.2.13676358"` arrives as two packages ("Package ndk not found").
   Use the `/` form shown above.
2. `JAVA_HOME` on this machine points at a **JDK 8** install
   (`...\Downloads\jdk8\...`), which AGP cannot use. `java` on PATH is
   JDK 21, so the build works only when `JAVA_HOME` is set — `scripts\android_build.ps1`
   does it, and any manual `gradlew` run needs it too.
3. The installed command-line tools warn that `sdkmanager` is deprecated in
   favour of the new `android` binary. The warning is harmless; the old tool is
   what Google's install docs still describe. AGP 8.13 also prints "SDK XML
   version 4" warnings against these tools — also harmless.

Verified build on this machine (2026-11-20):

```
cd android
.\gradlew.bat :app:assembleDebug
BUILD SUCCESSFUL in 1m 56s (cold, 38 tasks)
app/build/outputs/apk/debug/app-debug.apk   9.8 MB
lib/arm64-v8a/libkorra.so                   73 KB, PT_LOAD aligned 0x4000
```

Android-specific plan, shell choice, DXVK path and the `pcmpistri` assessment:
`docs/ANDROID_BRINGUP.md`.

## DXVK-native prepare series (M3, pinned 2026-11-21)

Base: `dxvk-native` at **`c8dc91fabd00cac11d697ccf07426e798393cd40`**
(native-1.9.2b, flibitijibibo), kept at
`recomp-work\reference\dxvk-native` (sibling of this repo, never inside it).
There is no fork and no hand edit: every change below is a string replacement in
`tools\dxvk_prepare.py`, applied to the clean pin, and the script's own SHA-256 is
written to `<tree>\ANDROID_PREPARE_SHA256` (currently `e195396ebfe88398…`), which
`dxvk_android/CMakeLists.txt` requires. Re-running the script on an already
prepared tree is safe; a replacement whose `new` text is already there is skipped.

| Patch | Files | Effect |
|---|---|---|
| **DXVK-A001** | `util_bit.h`, `sync_spinlock.h`, `util_vector.h` | arm64 portability: x86 asm/intrinsics behind an x86 guard, `__builtin_ctz`, `_mm_pause` -> `yield`, SSE `replaceNaN` -> scalar |
| **DXVK-A002** | `d3d9_device.cpp` | the nine core feature bits are `supported.core.features.X` instead of `VK_TRUE` (Xclipse 940 reports `textureCompressionBC = 0`; the upstream value fails `vkCreateDevice`) |
| **DXVK-A003** | `util/log/log.cpp` | warn/error mirrored to logcat as `DXVK` |
| **DXVK-A004** | `vulkan/vulkan_presenter.cpp` | `vkDestroySwapchainKHR` / `vkDestroySurfaceKHR` null-guarded, `m_surface` reset, so a half-created presenter does not destroy twice |
| **DXVK-A005** | `d3d9/d3d9_swapchain.cpp`, `vulkan/vulkan_presenter.{h,cpp}` | present churn: rate-limited diagnostics, the on-change surface caps dump, and `Presenter::isSwapChainStale()` - `VK_SUBOPTIMAL_KHR`/`VK_ERROR_OUT_OF_DATE_KHR` from present only recreates when the surface's extent, transform or `minImageCount` actually moved. Without it the Xclipse driver's per-present `VK_SUBOPTIMAL_KHR` (the surface's `ROTATE_90` hint vs the chain's `IDENTITY` preTransform) rebuilt the swap chain on every frame. `preTransform` stays `IDENTITY`: matching `currentTransform` also rotates the picture 90 degrees. See `docs/FINDINGS.md`, 2026-11-21 |

`dxvk_android\` (this repo) adds the platform glue the series does not cover:
`android_wsi.cpp` implements the `wsi::` contract over `ANativeWindow`, and the
CMake target links `vulkan android log`.

