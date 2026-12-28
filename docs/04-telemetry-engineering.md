# 04 — Telemetry Engineering, Self-Audits & the Runaway Watchdog

Source code: [`src/dll/TelemetryCore.h`](../src/dll/TelemetryCore.h), [`src/telemetry/sekiro_telemetry_daemon_v2.py`](../src/telemetry/sekiro_telemetry_daemon_v2.py), [`src/telemetry/telemetry_v2_logic.py`](../src/telemetry/telemetry_v2_logic.py).

Bad telemetry is worse than no telemetry because it manufactures false confidence. Half the value of this project came from catching bugs in **our own** measurement tools.

## Bugs We Caught in Our Own Telemetry

| Version | Flaw Caught | Impact | Fix in Phase 2.1 / Phase 3 |
| :--- | :--- | :--- | :--- |
| Daemon v1 (`37` cols) | Counted `[CrashFix] Sanitized` lines in `modengine_load.log`, which capped at `hit#10` | Reported `10` sanitizations when raw `sekiro_perf.csv` actually logged **`79,787`** | Export uncapped atomic `setter_sanitized`, `ctx_blocked`, `veh_l1`, `veh_l2` directly in CSV |
| Daemon v2 (`56` cols) | Un-scoped 30-min `Get-WinEvent` lookback | Falsely attached a prior session's crash onto a clean smoke test | Scoped strictly to `sekiro_start_wall` + `launch_id` matching |
| Daemon v2 (Phase 2.1) | `ctypes` omitted `restype`/`argtypes` for `GetCurrentProcess()` (truncated 64-bit handle to 32-bit `-1`) inside `except Exception: pass` | Silently ran at **`NORMAL` (`32`) across all 12 CPUs `[0..11]`** instead of `BelowNormal` on `CPU 11` | Explicit `wt.HANDLE` prototypes; verified live via OS query: **`BelowNormal (16384)`, `AffinityMask=2048` (`CPU 11`)** |
| Daemon v2 (Phase 2.1) | `sleep(interval)` after `457 ms` NVML + `465 ms` BG CPU scans | Drifted `2.0 s` target cadence out to `2.60 s` mean | Deadline-paced loop (`next_deadline += step_s`) |
| `PerfHooks.cpp` (Phase 2.1) | `FlushStatsLocked` copied and ran full `std::sort` on `18,000` doubles on the render thread | `476.4 µs` compute (`2.45–2.63 ms` total flush spike = 15.8% of 16.67 ms budget) | `ComputeWindowStatsFast` (`std::nth_element` + tiny ~1% tail sort): **`29.9 µs` mean (`15.9×` faster)**, bit-for-bit identical |
| `QpcUtcAnchor::ObserveNow()` | Called `FileTimeToUnixMsIso()` every frame and threw away the formatted string | Wasted per-frame string formatting overhead | Added zero-format `FileTimeToUnixMs()` |
| `sekiro_hitches.csv` | Hard `4,000`-row cap | Dropped `4,399` hitches on Dec 20 and `6,944` on Dec 21 | **Explicitly counted** in `hitch_dropped_cnt` instead of silently disappearing *(cap still open as a known tradeoff)* |

## Architecture & Guarantees (Schema v2 / 77 Daemon Columns)

- **Zero-dependency RFC 4122 UUID v4** (`SplitMix64`) splitting `daemon_session_id` (atomic `active_daemon.json` with PID liveness + 12h TTL failing closed to `"standalone"`) from per-launch `launch_id`, preventing OS PID reuse from merging separate play sessions.
- **Overwrite-oldest `BoundedRing<T>` & `RollingTailWindow` (`18,000` cap):** Consumer stalls always retain the *most recent* observations while counting every eviction in `ring_overflow_cnt` / `tail_evicted_cnt`.
- **Documented statistical rigor:** `p99_ms` uses nearest-rank ceiling (`ceil(p * n) - 1`). **1% low** and **0.1% low** emit validity flags requiring `≥ 10` tail observations (`n ≥ 901` and `n ≥ 9,001`).
- **Non-elevated multi-GPU & system visibility:** Dynamic DXGI LUID lookup (`0x8086` Iris Xe + `0x10DE` MX550) feeds a single wildcard PDH query for Iris Xe / `dwm.exe` / shared VRAM / disk read latency / hard pagefaults / context switches without Admin privileges.
- **Frame-time splits:** Every 2-second bucket breaks down `work_ms`, `upscale_ms`, `pace_wait_ms`, `present_ms`, `other_overhead_ms`, and `hotkey_io_ms` separately — cleanly separating CPU stalls from Optimus/DWM `Present` stalls (`max 72.6 ms` on Dec 20!).

## The Automatic Commit-Runaway Watchdog

After the December 19 `16:50` hard-lock (`sekiro.exe` jumped from `7,898 MB` to `15,802 MB` private commit in ≤3 seconds, maxing out `32,452.7 / 32,452.7 MB` = 100% and forcing a power-button reset), Phase 3 added `--commit-guard` (enabled by default in the daemon):

- **Hard rule:** `sekiro_priv_mb ≥ 12,288 MB` (normal *Sekiro* runs sit at `7.7–8.8 GB`).
- **Combo rule:** `system commit ≥ 95%` AND `ram_avail ≤ 512 MB` AND `sekiro_priv_mb ≥ 9,500 MB`.
- **Action:** Logs exact snapshot (`RUNAWAY_GUARD_KILL`), saves `sekiro_perf.csv` / `sekiro_hitches.csv` / `modengine_load.log`, and terminates `sekiro.exe` before Windows runs out of commit and freezes.

*(Update — Dec 28, 2026: on its very first real trigger — `sekiro.exe` jumping `8,690.8 → 16,192.3 MB` in ≤ 2 s without `mods/` — the non-elevated daemon **detected** the spike and snapshotted logs, but `proc.terminate()` raised `psutil.AccessDenied` because the game had been launched elevated. It also emitted stale `setter_sanitized=30, veh_l1=35` on the subsequent `pid=0` exit row. Patched in `e30c6e5` (`DA83702A…E335B5`) with a startup `OpenProcess(PROCESS_TERMINATE)` check logging `COMMIT_GUARD_WARNING`, `10 s` per-PID snapshot dedupe, `proc.is_running()` check, explicit `err_type`/`winerror` logging, and zeroed fallback counters when `sekiro_pid == 0`. See [09 — December 28 Live Addendum](09-dec28-addendum.md).)*
