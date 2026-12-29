# Chasing 60 FPS and Zero Crashes on a 2 GB Thin-and-Light

### An Eight-Day, Direct3D 11 Optimization & Forensic Case Study

> **Joint Human + AI Research Study** · **Author:** Yash Makwana (human direction, hardware testing, live gameplay validation, UX review) & AI Engineering Assistants (forensics, C++/HLSL/Python implementation, telemetry tooling, automated testing, technical drafting)
>
> **Window:** December 14–21, 2026 *(+ [Dec 28](docs/09-dec28-addendum.md) & [Dec 29](docs/10-dec29-addendum.md) addenda)* · **Target:** *Sekiro: Shadows Die Twice* (`v1.6.0.0`, Direct3D 11) · **Hardware:** Dell Inspiron 14 7420 2-in-1 (i7-1255U, MX550 2 GB, Iris Xe MUXless Optimus, 16 GB RAM, Windows 11 26100) · **License:** [MIT](LICENSE)

[![Study Type: Human + AI](https://img.shields.io/badge/collaboration-human%20%2B%20AI-0f766e)](#human--ai-collaboration)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue)](LICENSE)
[![Builds: Deterministic MinGW-w64](https://img.shields.io/badge/build-deterministic%20GCC%2016.1-334155)](docs/08-reproducibility.md)
[![Status: Open Root Cause](https://img.shields.io/badge/crash%20status-partially%20mitigated%20%2F%20open-d97706)](docs/05-crash-forensics.md)

---

## Executive Summary (The Short Version)

We spent eight days trying to make a demanding Direct3D 11 action game run at a steady **60 FPS** with **zero crashes** on a four-year-old thin-and-light laptop built for office work, not gaming.

**What we genuinely succeeded at:**
- **Eliminated thermal-driven 30–40 FPS baseline collapses** in clean sessions: moving from `720p` (`41.6% ≥ 59 FPS` over 35 min) to a custom **zero-intermediate-RT DX11 spatial upscaler (`Fast1Pass`, `960×540 → 1920×1200`)** costing **`0.013–0.029 ms` median per frame** (`~0.1%` of a 16.67 ms budget) and only **`1.98 MiB`** of render-target VRAM (`-82%` vs. two-pass FSR 1.0).
- **Found a blind spot in our own crash guard:** all **18** `ID3D11DeviceContext` vtable hooks in build `v2.1` targeted `ImmediateContext`, while *Sekiro* renders through `DeferredContext` — where **all 18 slot addresses differ**. Once we hooked `DeferredContext` in Phase 3, it caught **`11,382`** misaligned SRV pointers (`0x7FF43821D73C`) live during a 41.3-minute run — alongside **`102,325`** `setter[5]` sanitizations — with **zero** VEH fallbacks and a clean exit at `60.00 FPS`.
- **Built reproducible, low-overhead instrumentation:** deterministic MinGW-w64 builds (`925,162 B`, SHA256 `9ABC5BA1…DD90FE`), a 77-column non-elevated DXGI LUID + PDH daemon pinned to `BelowNormal / CPU 11`, `std::nth_element` percentile computation (**`29.9 µs`** vs. `476.4 µs` `std::sort`), and an automatic **12 GB private-commit runaway watchdog** added after a real PC hard-lock (`BugCheck 0x000001C8`).

**What we did NOT solve (and refuse to pretend we did):**
- **The recurring `d3d11.dll+0x7b314` crash is still open.** Even on our hardened Phase 3 build — with `mods/` removed, `useModOverrideDirectory=0`, `CreateFileW` hooks disabled, and all `18/18` `DeferredContext` guards active — dump #8 (`sekiro.exe.1900.dmp`, Dec 21 `15:57:23`) **still crashed at `d3d11.dll+0x7b314`** (`RDX = 0x0`, fault VA `0x80`). Checking *pointer shape* (canonical, 8-byte aligned) cannot catch a stale or malformed object whose *internal* pointer is null or garbage.
- **Background storms still wreck frame rate on a shared heat-pipe laptop.** On Dec 20, the exact same Phase 3 binary dipped to **`38.4% ≥ 59 FPS`** (`VRAM max 2,019 MB`) while `SupportAssistAgent`, `MsMpEng`, `TiWorker`, `WavesSvc64`, and Chrome competed for CPU and cooling.
- **We hurt our own experiment once:** Control Experiment B put a human tester into an unscaled `960×540` window during live play, costing 4,000 XP (~2 hours of progress). We documented that mistake honestly and committed to full-screen tests only afterward.
- **Historical honesty:** an earlier build (`v2`, `884,495 B`) that hit `92.1% ≥ 59 FPS` over 9.4 minutes was overwritten before archival and is marked **not recovered**.

![Figure 1 — Share of sampled 2-second buckets at or above 59 FPS](figures/fig01-fps-progression.svg)

---

## Honest Scorecard at a Glance

| Claim / Area | Result | Evidence | Honest Status |
| :--- | :--- | :--- | :--- |
| Custom DX11 `Fast1Pass` upscaler cost | **`0.013–0.029 ms` median** (`1.98 MiB` RT, no `D3DCompiler_47` resident) | `data/sanitized/dec21_perf_2s.csv`, `tests/test_upscaler_v2.cpp` (27/27) | **Verified** |
| Dual-context (`ImmCtx` + `DefCtx`) vtable hooks | `18/18` distinct slots hooked; caught **`11,382`** misaligned SRVs live | `tests/test_defctx_vtable.cpp`, Dec 21 run (`PID 19160`) | **Verified** |
| Telemetry daemon CPU pinning & overhead | `BelowNormal` (`16384`) on `CPU 11` (`0x800`); `nth_element` **`29.9 µs`** | Live OS check, `tests/test_telemetry_v2.cpp` (27/27), `.py` (19/19) | **Verified** |
| Deterministic DLL build | Dual builds match: Phase 3 (`925,162 B`, `9ABC5BA1…DD90FE`) · Phase 3.1 (`925,728 B`, `FC9B5D40…71A7D`) | `src/dll/build_dll.ps1`, `data/manifests/binary_hashes.json` | **Verified** |
| All-6 `DefCtx` SRV `VEH L2` matcher | `12/12` Loop1/Loop2 sites matched (`+4` neg, `+1` bounds) incl. Dec 29 `0x14c28b` (`rdx`/`r9`) & cold Loop1 `SRV[3,4]` | `tests/test_veh_l2_all6.cpp` (`17/17 PASS`), [10 — Dec 29 Addendum](docs/10-dec29-addendum.md) | **Unit-tested (awaiting live soak)** |
| Eliminating `d3d11.dll+0x7b314` / `0x14c28b` root cause | `1900.dmp` (`0x7b314`) and `13008.dmp` (`0x14c28b`, `rdx=0x801000020`) both bypassed shape checks | `data/manifests/crash_dumps_manifest.json` (**9 dumps**) | **Not solved** |
| Root cause of Dec 19 `+15 GB` commit runaway | **Recurred Dec 28 without `mods/`** (`8,691 → 16,192 MB` in ≤ 2 s); daemon fired but hit `AccessDenied` on elevated game (fixed in [`e30c6e5`](docs/09-dec28-addendum.md)) | `data/sanitized/dec19_commit_runaway_window.csv`, `data/sanitized/dec28_commit_spike_window.csv` | **Open (guard patched)** |
| `--commit-guard` kill authority | Startup `PROCESS_TERMINATE` probe, `10 s` snapshot dedupe, `err_type`/`winerror` logging; **requires non-elevated game** | `src/telemetry/sekiro_telemetry_daemon_v2.py` (`DA83702A…E335B5`) | **Patched & unit-tested** |
| `16 W` GPU cap + Defender exclusion | Scripts written; no 60-min telemetry log captured with cap active | `docs/07-methodology-and-limits.md` | **Unverified** |

![Figure 2 — Peak VRAM ceiling and Dec 19 commit runaway](figures/fig02-vram-and-commit.svg)

---

## What Happened on December 21 (The Moment That Made This Study Worth Publishing)

Fifteen seconds before launching the final logged run, *Sekiro* crashed on our **hardened Phase 3 build** (`sekiro.exe.1900.dmp`, `15:57:23`). On paper, that looks like failure. In reality, it was the single most clarifying data point of the entire week:

1. **`mods/` was already removed** (`useModOverrideDirectory=0`), which **ruled out** our earlier suspicion that a modified `gameparam.parambnd.dcx` was the sole trigger of `d3d11.dll+0x7b314`.
2. **Our `Context[Def]` guard was right on the crash stack** (`dinput8.dll+0x96a4`) — proving the hook fired, inspected the pointer, saw a canonical/aligned outer address, and let it pass into D3D11, where reading `[rax+0xa0]` yielded **`RDX = 0x0`** and dereferencing `[rdx+0x80]` crashed.
3. **15 seconds later (`15:57:38`),** the game relaunched (`PID 19160`), survived **`102,325`** `setter[5]` sanitizations and **`11,382`** `Context[Def]` misaligned SRV blocks (`0x7FF43821D73C`), held `p50 = 59.94 FPS` across **41.3 minutes**, and exited cleanly at `60.00 FPS`.

That pair of events — a crash at `15:57:23` followed by 41.3 minutes of survival at `15:57:38` — sums up the real lesson of this repository: **defensive pointer-shape guards buy survivability, not correctness.** To truly fix the fault, you have to trace object creation and lifetime, not guess at addresses.

> **Dec 28–29 Live Addenda:** Dec 28 (`PID 7444`, `34.1m`, `mods/` off) triggered **all 4 defense layers (`58,483` catches, `0` crashes)**, caught `0x3F800000` bypassing `IsValidUserViewPtr`, reproduced a `+7,501.5 MB` commit spike without `mods/`, and exposed an `AccessDenied` guard flaw (patched in `e30c6e5`). Dec 29 (`PID 13008`, `43.6m`, `mods/` off) confirmed the daemon patch live, then crashed on idol teleport at a **new offset `d3d11.dll+0x14c28b` (dump #9, `rdx=0x801000020`)** — leading to a full 6-function `DefCtx` SRV audit and **Phase 3.1 (`023fdb4`, `17/17` live `d3d11.dll` tests, awaiting live soak)**. See [09 — Dec 28](docs/09-dec28-addendum.md) & [10 — Dec 29](docs/10-dec29-addendum.md).

![Figure 3 — Dec 21 41.3-minute Phase 3 live run](figures/fig03-dec21-frame-timeline.svg)

---

## System Architecture

![Figure 4 — Phase 3 architecture diagram](figures/fig04-architecture.svg)

---

## Crash Taxonomy (All 8 Initial Minidumps, Dec 14–21)

*(Dump #9 — `sekiro.exe.13008.dmp`, Dec 29, `d3d11.dll+0x14c28b` — is documented in [10 — Dec 29 Addendum](docs/10-dec29-addendum.md) and `data/manifests/crash_dumps_manifest.json`.)*

![Figure 5 — Cross-dump taxonomy of all 8 minidumps](figures/fig05-crash-taxonomy.svg)

---

## Reading Map (Start Anywhere)

| Chapter | What You Will Learn |
| :--- | :--- |
| [01 — Hardware & Constraints](docs/01-hardware-and-constraints.md) | Why a thin-and-light shared-heat-pipe MUXless laptop behaves nothing like a desktop tower |
| [02 — Timeline & Iterations](docs/02-timeline-and-iterations.md) | Chronological log from Dec 14 baseline through Dec 21 Phase 3 (including control experiments) |
| [03 — DX11 Spatial Upscaler v2](docs/03-upscaler-architecture.md) | Fixing AMD RCAS overshoot, zero-VRAM `Fast1Pass`, `UCV2` DXBC disk cache, and hotkeys |
| [04 — Telemetry & Watchdog](docs/04-telemetry-engineering.md) | Non-elevated DXGI LUID + PDH, ring/tail math, silent bugs we caught in our own daemon, commit guard |
| [05 — Crash Forensics](docs/05-crash-forensics.md) | Deep dive into all 8 minidumps, the `DefCtx` blind spot, the Dec 19 `+15 GB` commit runaway, and `1900.dmp` |
| [06 — Dead Ends & Failures](docs/06-dead-ends-and-failures.md) | Everything that broke, regressed, blanked the screen, wasted 4,000 XP, or was silently wrong |
| [07 — Methodology, Ethics & Limits](docs/07-methodology-and-limits.md) | Epistemic rules, human + AI workflow, privacy exclusions, and open questions |
| [08 — Reproducibility Guide](docs/08-reproducibility.md) | Exact toolchain, commands to audit data, regenerate all 5 SVGs, run tests, and build deterministically |
| [09 — Dec 28 Live Addendum](docs/09-dec28-addendum.md) | 4-layer `58,483` live catches, `0x3F800000` bypass, `33.8%` FPS breakdown, commit spike without `mods/`, and `AccessDenied` watchdog fix |
| [10 — Dec 29 Live Addendum](docs/10-dec29-addendum.md) | Dump #9 (`d3d11.dll+0x14c28b`, `rdx=0x801000020`), WER commit jump, all-6 `DefCtx` SRV audit, and Phase 3.1 (`VehL2Pattern.h`) |

---

## Quick Verification (Zero Extra Dependencies)

Anyone with Python 3.8+ can audit the published numbers and regenerate every chart in under two seconds:

```bash
python scripts/audit_sessions.py
python scripts/generate_figures.py
python tests/test_telemetry_v2.py
```

Native C++ build and test instructions (MinGW-w64 GCC 16.1.0 + Windows 11) live in [docs/08-reproducibility.md](docs/08-reproducibility.md).

---

## Repository Layout

```text
sekiro-d3d11-case-study/
├── README.md                 # You are here
├── CITATION.cff              # GitHub citation metadata (author: Yash Makwana)
├── LICENSE                   # MIT (MinHook remains BSD 2-Clause; zero game assets)
├── CONTRIBUTING.md           # Guidelines for critiques, audits, and reproductions
├── docs/                     # 10 focused, plain-English technical chapters
├── figures/                  # 5 deterministic vector SVGs generated from data/
├── data/                     # Sanitized CSVs & SHA256 manifests (0 PII, 0 .dmp)
├── src/
│   ├── dll/                  # C++17 D3D11 upscaler, guards, TelemetryCore, ModLoader
│   └── telemetry/            # Python DXGI LUID + PDH daemon & pure stats module
├── tests/                    # C++ and Python regression & DefCtx harnesses
└── scripts/                  # Pure-stdlib audit and SVG generator scripts
```

---

## Human + AI Collaboration

This study was produced jointly by a human engineer and AI engineering assistants:

- **Yash Makwana (Human):** Problem owner, system operator, live gameplay tester across 15+ sessions, hardware/thermal observer, UX arbiter (including rightly pushing back when unplayable test setups hurt real progress), decision-maker on scope and safety boundaries, and final publisher.
- **AI Engineering Assistants:** Static/dynamic forensics (minidump parsing, disassembly analysis, `d3d11.dll` vtable inspection), C++17/HLSL/Python implementation, telemetry and watchdog architecture, automated test suites, data auditing, SVG chart generation, and technical drafting.

Every claim in this repository is tied directly to archived CSVs, manifests, compiler outputs, or test logs. Where evidence is missing, partial, or contradictory, we say so plainly.

## Citation

Use GitHub's **"Cite this repository"** button (powered by [CITATION.cff](CITATION.cff)), or cite:

> Makwana, Y., with AI engineering assistants (2026). *Chasing 60 FPS and Zero Crashes on a 2 GB Thin-and-Light: An Eight-Day Direct3D 11 Optimization & Forensic Case Study.*
