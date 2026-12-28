# 06 — Dead Ends, Disproven Hypotheses & Honest Failures

A case study that only shows the wins is marketing, not engineering. Here is everything that failed, regressed, misled us, or cost real user progress during these eight days.

| Attempt / Assumption | What Actually Happened | Lesson Learned |
| :--- | :--- | :--- |
| **`pinHybridCpuSets=1` (`4P + 2E` = 6/12 CPUs)** | FPS crashed from `54–60` down to **`23.00–44.83 FPS`**. | *Sekiro*'s worker threads need all 12 logical CPUs on i7-1255U. Keep `pinHybridCpuSets=0`. |
| **`useFlipModel=1` (`FLIP_DISCARD + ALLOW_TEARING`)** | Backbuffer rendered cleanly at `59–60 FPS`, **physical laptop screen went completely blank.** | MUXless Optimus Iris Xe panel scanout breaks under forced tearing flip model. Keep `useFlipModel=0`. |
| **`PROCFREQMAX` / `PROCFREQMAX1` MHz caps** | Saturated clocks still boosted to `3.5–3.85 GHz` (`203–219%`). | Ignored by Intel HWP PL2 Tau on i7-1255U. Control E-cores via `PROCTHROTTLEMAX=99` (`≤ 1,697 MHz`) instead. |
| **Back-to-back `powercfg /setacvalueindex` + `/setactive`** | Intermittent `0x21 (33)` race on `PERFEPP1`; scheme switch reset EPP to `0x2d`. | Apply EPP values *after* background offload settles (~1 s delay) and then activate. |
| **Non-elevated PDH `\Thermal Zone Information(*)\*`** | Returned `"specified object was not found"`. | Requires elevation or Performance Log Users; rely on NVML GPU temp + CPU P-core clocks. |
| **`v2.1` 18-slot `ID3D11DeviceContext` guard** | Hooked `ImmediateContext` only (`0/18` slots matched `DeferredContext`). | Never assume two COM objects implementing the same interface share a vtable — verify at runtime! |
| **Pointer-shape guard vs. `d3d11.dll+0x7b314`** | Caught `102,325` `setter[5]` + `11,382` `DefCtx` bad pointers, yet `1900.dmp` still crashed (`RDX = 0x0`). | Shape checks (`canonical && aligned`) cannot prove object liveness or internal integrity. |
| **Daemon `ctypes` pinning (`except Exception: pass`)** | Truncated 64-bit `GetCurrentProcess()` handle to 32-bit `-1`; silently ran at `NORMAL` across `[0..11]`. | Never swallow Win32 return codes silently; define explicit `argtypes`/`restype` and query the live OS state afterward. |
| **Legacy `modengine_load.log` sanitization count** | Stopped logging at `hit#10`, hiding **`79,787`** real sanitizations on Dec 19. | Cap *log verbosity*, never cap *atomic counters*. |
| **Suspecting `mods/gameparam` as sole `0x7b314` cause** | `1900.dmp` crashed at `d3d11.dll+0x7b314` on Dec 21 with `mods/` removed. | Removing a suspect doesn't prove it was guilty — keep testing assumptions against new evidence. |
| **Missing `v2` (`884,495 B`) binary archive** | Overwritten by `v2.1` before Git tracking existed. | Track source, flags, and hashes from commit 1. We mark `v2` explicitly as *not recovered*. |
| **Control Experiment B UX mistake** | Put human tester into an unscaled `960×540` window during live combat — lost **4,000 XP** (~2 hours of play). | **Respect the human in the loop.** Safety/control experiments should never inflict unplayable UI on real saves; always back up saves and keep fullscreen scaling. |
| **`last_crash_forensics.log` on `1900.dmp`** | Still absent even after lock-free `CrashFilter` rewrite. | `SetUnhandledExceptionFilter` is fragile on Windows games (CRT/runtime/WER can preempt it). |
| **`4,000`-row cap on `sekiro_hitches.csv`** | Dropped `4,399` hitches on Dec 20 and `6,944` on Dec 21. | At least now drops are counted honestly, but a rotating/capped binary or larger ring would capture late-session hitches. |
| **Dec 21 run launched without daemon** | `daemon_session_id=standalone` meant zero GPU temp, VRAM, or CPU clock correlation for `19160`. | Always verify the sidecar daemon before long runs — don't rely on memory. |
| **Non-elevated `--commit-guard` vs. elevated game (Dec 28)** | On the `8,691 → 16,192 MB` spike, `proc.terminate()` raised `psutil.AccessDenied`, logged ambiguously as `err=(pid=7444, name='sekiro.exe')`. | Probe `PROCESS_TERMINATE` at game startup, emit `COMMIT_GUARD_WARNING`, and always log `type(ke).__name__` + `winerror`. |
| **Float `1.0f` (`0x3F800000`) vs. `IsValidUserViewPtr` (Dec 28)** | Zero-extended `0x3F800000` is canonical and 8-byte aligned, so it passed the shape filter; `VEH L2` caught **`16,756`** hits inside `d3d11.dll`. | Pointer-shape checks miss numeric constants that happen to align to 8 bytes. |
| **Suspecting `mods/` caused the Dec 19 commit spike (Dec 28)** | The `~2×` spike (`8,691 → 16,192 MB`) recurred on Dec 28 with `mods/` removed during active play (`gpu_util=1%`). | Disabling `mods/` rules it out as a required cause for *both* `0x7b314` and the commit spike. |
| **Exit-row fallback counters on `pid=0` (Dec 28)** | Emitted stale `setter_sanitized=30, veh_l1=35` after `sekiro.exe` exited. | Gate fallback `state[...]` counters on `sekiro_pid > 0`. |

If you take one habit from this repository, let it be this: **always measure whether your safety net actually ran.** On three separate occasions (daemon pinning, `DefCtx` hooks, and `hit#10` log capping), our safety code compiled cleanly, reported no errors, and quietly did nothing.
