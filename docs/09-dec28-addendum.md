# 09 — December 28 Live Addendum: 4-Layer Survival, Commit Spike Without Mods, and the `AccessDenied` Guard Flaw

> **Status:** Post-publication addendum (`2026-12-28`, `34.10 min` live run, `PID 7444`). All figures in this chapter come directly from `data/manifests/session_summary.json["dec28_run"]`, `data/sanitized/dec28_perf_2s.csv`, and `data/sanitized/dec28_commit_spike_window.csv` — zero raw minidumps, zero unverified claims.

One week after publishing the Dec 14–21 study, a 34-minute guarded gameplay run on the exact same Phase 3 binary (`925,162 B`, SHA256 `9ABC5BA1…DD90FE`) with `mods/` still disabled (`useModOverrideDirectory=0`) produced **three important new findings** — two that sharpened our understanding of *Sekiro*'s bugs, and one that caught a real flaw in **our own** watchdog.

---

## 1. Run Configuration & Integrity

| Field | Value |
| :--- | :--- |
| Session window (local) | `2026-12-28 13:37:10 → 14:11:01` (`34.10 min`) |
| Launch UUID / PID | `96b63726-71f0-4d60-bce6-c4ecb8a846c2` / `PID 7444` |
| Daemon UUID / PID | `48498e4b-d9f0-4722-a693-144b33352ca0` / `PID 15800` (`BelowNormal`, `CPU 11`, `2.04 s` mean / `2.00 s` p50 cadence, `8.48 s` max) |
| Build & Upscaler | Phase 3 `dinput8.dll` (`9ABC5BA1…DD90FE`), `Fast1Pass`, `Stretch`, `960×540 → 1920×1200`, `sharp=25%`, `edgeAA=1`, `dither=1`, `cache=1` |
| Mods / Power Plan | `mods/` disabled (`useModOverrideDirectory=0`) / `Sekiro60FPS` |
| Sample counts | `1,008` total daemon rows · **`998` active unique rows** · `1,017` `perf_stream` rows |
| Stream integrity | `missed_seqs=0` (full `1..1017`; `13` rows excluded only by the active-gameplay filter) · `ring_overflow_cnt=0` · `seq_overflow_cnt=0` · `qpc_discont_cnt=0` · `freezes_ge_1s=0` · `tail_evicted_cnt=84,881` |
| Hitch CSV cap | `hitch_dropped_cnt=21,386` (4,000-row cap filled at `755.231 s`; first drop recorded at `perf_elapsed_s=756.853`) |
| Crashes / Dumps | `0` Windows EventLog crashes · `0` new minidumps |

---

## 2. All Four Crash-Defense Layers Fired Live (`58,483` Interceptions)

For the first time in a single logged session, **every** defensive layer intervened at runtime:

| Layer | Hook / Site | First Trigger | Example Bad Value | Total Hits |
| :--- | :--- | :--- | :--- | ---: |
| 1. `setter[5]` | `sekiro.exe+0x1b5d790` (`slot=0, n=4`) | `13:45:53` (`537.750 s`) | `0xFFFFFFFFFFFFFFFF` | **`21,965`** |
| 2. `Context[Def]` | Stage `5` (`slot=0, n=4`) | `13:55:35` (`1,121.283 s`) | `0x3F800000FF7FFFFF` | **`9,423`** |
| 3. `VEH L1` | `sekiro.exe+0x1b5d37a` (`rcx=0x1000000, off=0x10`) | `14:01:20` (`1,465.371 s`) | `rcx=0x1000000` | **`10,339`** |
| 4. `VEH L2` | `d3d11.dll+0x14bcfd` (Loop1) / `+0x14be30` (Loop2) | `14:04:08` (`1,634.117 s`) | `r8=0x3F800000` | **`16,756`** |
| **Total** | | | | **`58,483`** |

### Why `0x3F800000` Bypassed `IsValidUserViewPtr`
`src/dll/PerfHooks.cpp` checks pointer *shape*:
```cpp
return v == 0 || (v >= 0x10000ULL && v <= 0x00007FFFFFFFFFFFULL && (v & 7ULL) == 0);
```
Look at the two float-shaped values caught 9 minutes apart:
- `0x3F800000FF7FFFFF` (IEEE-754 `1.0f` and `-FLT_MAX` packed in 64 bits) fails both the canonical range and 8-byte alignment checks — so **`Context[Def]` blocked `9,423` of them**.
- `0x3F800000` (IEEE-754 `1.0f` zero-extended to 64 bits) is `>= 0x10000`, `<= 0x00007FFFFFFFFFFF`, and divisible by `8` (`0x00` low byte) — so it **sailed right past `IsValidUserViewPtr`** and only **`VEH L2`** (`16,756` hits) stopped `d3d11.dll` from crashing on it.

This is independent live confirmation of the central lesson from `sekiro.exe.1900.dmp`: **pointer-shape filtering cannot recognize garbage values that happen to look like aligned user-space addresses** (especially float constants or stale heap objects).

---

## 3. Honest Performance Breakdown (`33.8% ≥ 59 FPS`)

This run was **not** a locked 60 FPS session. Reporting only the `5–10 min` sweet spot would be misleading:

- **Overall (`n=998`):** **`33.8% ≥ 59 FPS`**, `52.2% ≥ 55 FPS`, `p50=55.92`, `mean=50.62`, `min=14.62`, `1% low p50=18.52`, `0.1% low p50=9.92`, `p99 p50=23.429 ms`, `max=296.869 ms`.
- **Frame-time splits (mean / p50 / max):** `work = 20.352 / 17.631 / 67.740 ms`, **`upscale = 0.040 / 0.036 / 0.111 ms`**, `pace_wait = 0.250 / 0.000 / 7.281 ms`, `present = 0.149 / 0.134 / 0.656 ms`, `other_overhead = 0.005 ms`, `hotkey_io = 0.002 ms`. The upscaler and DWM `Present` stayed fast the entire time; virtually every dropped frame was inside `work_ms`.
- **Thermals, clocks & VRAM:** `T p50=84°C`, `pwr p50=18.78 W`, `GPU clk p50=1,200 MHz`, `P-core est p50=1,829 MHz` (`1` `< 1 GHz` row at `669 MHz` / `14.6 FPS`, `368` rows `< 1.5 GHz`), `SwThermal=366` rows, `VRAM p50=1,722.5 MB`, `max=2,007.0 MB` (`334` rows ≥ `1,800 MB`, **`82` rows ≥ `1,905 MB`** DXGI budget).

| Window | `n` | `≥ 59 FPS` | `p50` FPS | `P-core` est p50 | `VRAM` p50 / max | GPU `T` p50 |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| `0–5 min` | 138 | `44.2%` | `58.02` | `1,774 MHz` | `1,298 / 1,446 MB` | `79°C` |
| `5–10 min` | 150 | **`81.3%`** | **`59.97`** | **`2,408 MHz`** | `1,357 / 1,892 MB` | **`86°C`** |
| `10–15 min` | 146 | `19.9%` | `41.69` | `1,306 MHz` | `1,624 / 2,007 MB` | `81°C` |
| `15–20 min` | 149 | **`1.3%`** | `40.26` | `1,353 MHz` | `1,780 / 1,989 MB` | **`76°C`** |
| `20–34 min` | 415 | `29.6%` | `56.91` | `2,054 MHz` | `1,827 / 2,004 MB` | `86°C` |

Early dips (`0–5 min`) coincided with background bursts (`ServiceShell.exe` 75.0%, `MsMpEng.exe` 106.6%, `MpSigStub.exe` 103.1%, `Dell.TechHub.*`). In `5–10 min`, the game held `81.3% ≥ 59 FPS` even at `86°C SwThermal` because P-cores stayed near `2.4 GHz`. In `15–20 min`, the GPU was actually *cooler* (`76°C GpuIdle`), yet FPS collapsed to `1.3% ≥ 59` with P-cores down at `1.35 GHz` and VRAM sitting near `1.78–1.99 GB`. *(Honest limit: this single observational run cannot cleanly isolate how much of `15–20 min` came from scene load, CPU power-limit residency, or DXGI VRAM eviction — it shows correlation, not controlled proof.)*

---

## 4. Commit Spike Without `mods/` — and Catching Our Own `AccessDenied` Guard Flaw

The December 19 hard-lock (`7,898 → 15,802 MB` private commit in ≤ 3 s) **recurred on December 28 with `mods/` completely removed**, during active gameplay (`gpu_util=1%`, not merely on user quit):

| Local Time | `PID` | `sekiro_priv_mb` | System Commit | `VRAM` | `gpu_util` | What Happened |
| :--- | ---: | ---: | :--- | ---: | ---: | :--- |
| `14:11:01` | `7444` | `8,690.8 MB` | `16,965.2 / 20,164.7 MB` | `1,820 MB` | `34%` | Normal play (`48.60 FPS`) |
| `14:11:03` | `7444` | **`16,192.3 MB`** | **`24,458.9 / 25,507.2 MB` (`95.9%`)** | `1,766 MB` | `1%` | **`+7,501.5 MB` jump in ≤ 2 s** |
| `14:11:05` | `7444` | *(guard fired)* | — | — | — | `RUNAWAY_GUARD_KILL` → snapshot saved → **`err=(pid=7444, name='sekiro.exe')`** (`psutil.AccessDenied`) |
| `14:11:07` | `7444` | `14,269.3 MB` | `24,459 / 25,507 MB` (`95.9%`) | — | — | `MEM_WARN` (`sekiro.exe` draining on its own) |
| `14:11:09` | `7444` | `12,889.8 MB` | `20,107.8 / 25,357.6 MB` | `142 MB` | `-1%` | Game releasing allocations |
| `14:11:11` | `7444` | — | — | — | — | Guard retried, got `process no longer exists` |
| `14:11:12` | — | — | — | — | — | EventLog `Microsoft-Windows-Search` Id `1003`: *Windows Search Service started* |
| `14:11:20` | `0` | `0.0 MB` | `8,108.4 / 20,164.7 MB` | `142 MB` | `0%` | Exited silently; **bug caught:** stale `setter=30, veh_l1=35` emitted on `pid=0` row |

### What We Initially Got Wrong (Self-Correction)
At first glance, `RUNAWAY_GUARD_KILL` followed by exit looked like our watchdog saved the PC. Checking the actual log text (`err=(pid=7444, name='sekiro.exe')`), `psutil` exception formatting, and EventLog `WSearch` restart at `14:11:12` proved the opposite:
- **`sekiro.exe` was launched elevated** (via the Run-as-Admin launcher script that restarts Windows Search on exit).
- **Daemon `PID 15800` ran non-elevated**, so `proc.terminate()` raised **`psutil.AccessDenied`** and **did NOT kill the game**.
- *Sekiro* closed silently on its own after draining `16,192 → 14,269 → 12,890 → 0 MB` (`0` dumps, `0` EventLog errors).
- Worse, because the daemon omitted `type(ke).__name__` in its error log, `AccessDenied` printed only `(pid=7444, name='sekiro.exe')` with no exception name!

The exact allocator behind the `+7.5 GB` (`Dec 28`) and `+7.9 GB` (`Dec 19`) instant private-commit spikes remains **unidentified** — but `mods/` is now ruled out as a required cause for **both** major failure classes (`d3d11.dll+0x7b314` and the `~2×` commit spike).

---

## 5. Daemon Fix Shipped After Dec 28

We patched [`src/telemetry/sekiro_telemetry_daemon_v2.py`](../src/telemetry/sekiro_telemetry_daemon_v2.py) (`e30c6e5`, SHA256 `DA83702A…E335B5`) to make the guard honest and self-diagnosing:

1. **Startup `PROCESS_TERMINATE` capability probe (`can_terminate_pid`):** Uses `OpenProcess(0x0001, False, pid)` with explicit `wt.HANDLE` prototypes (`use_last_error=True`). Verified live: own PID → `(True, 0)`, System PID `4` → `(False, 5)`.
2. **Explicit `COMMIT_GUARD_WARNING`:** When `--commit-guard` is enabled and `not can_kill`, logs at game launch that the watchdog can **detect and snapshot, but CANNOT kill** (elevated game vs. non-elevated daemon).
3. **Snapshot throttling & exit guard:** Deduplicates `RUNAWAY_GUARD_KILL` snapshots to once per `10 s` per PID and checks `proc.is_running()` before calling `terminate()`.
4. **Structured failure logging:** Logs `err_type={type(ke).__name__} winerror={werr} err={ke}` so `AccessDenied` is never disguised as a bare `(pid, name)` tuple.
5. **No stale counters on `pid=0` exit rows:** Fallback `state['sanitized']` and `state['veh']` are now emitted only when `sekiro_pid > 0` (verified `0`/`0` in `--once` smoke test, `77` columns).

*(Design note: we deliberately did **not** elevate the telemetry daemon. If a user wants `--commit-guard` to have kill authority, the game should be launched non-elevated; if launched as Admin, the daemon now warns plainly at startup instead of failing silently at 96% commit.)*
