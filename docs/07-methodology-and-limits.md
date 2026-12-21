# 07 — Methodology, Epistemic Standards, Human + AI Workflow & Limits

## Epistemic Standards ("Proof or Say We Don't Know")

Every finding in this repository falls into one of three categories — and we try never to blur them:

1. **Measured / Reproduced Empirically:** Backed by raw CSV rows, SHA256-verified minidump metadata, runtime vtable probes, or executed test suites (e.g., `upscale_ms = 0.029 ms p50`, `18/18` distinct `ImmCtx`/`DefCtx` slots, `1900.dmp` faulting at `d3d11.dll+0x7b314` with `RDX = 0x0`).
2. **Statically Observed Only:** Verified in source code or disassembly without direct runtime proof of causality (e.g., `ReplaceFileLoadPath` capacity overrun in `ModLoader.cpp`, `mods/gameparam` diffs vs. `mods_backup_original`).
3. **Hypothesized / Unproven / Open:** Plausible explanations that still lack controlled proof (e.g., root cause of the Dec 19 `+15 GB` commit runaway, whether `16 W` `nvidia-smi` power capping holds 60 FPS for 60+ minutes without throttling, whether `mods/` contributed to commit spikes, and the upstream producer of stale `CGView` objects).

## How Human + AI Collaboration Worked Here

This study was jointly executed by **Yash Makwana** (human) and **AI engineering assistants**. Splitting the work honestly:

| Role | Responsibilities |
| :--- | :--- |
| **Yash Makwana (Human)** | Set real-world goals and hardware constraints; operated the laptop across every gameplay run and control experiment; reported visual quality, tearing, heat, and latency from lived play; protected real save progress; challenged assumptions and demanded brutal honesty without fluff; chose to publish the findings openly. |
| **AI Engineering Assistants** | Built the C++17/HLSL upscaler, D3D11 hooks, telemetry daemon, and watchdog; parsed Windows minidumps and disassembly; designed and ran unit/benchmark/build scripts; performed self-audits that exposed dead `DefCtx` hooks, silent `ctypes` failures, and `std::sort` flush spikes; scrubbed PII and drafted the publication and vector SVG figures. |

### Where AI Assistants Helped — and Where They Stumbled
- **Strength:** Rapidly correlating thousands of CSV rows, auditing 2,000+ lines of Win32/D3D11 code, catching `ImmCtx` vs. `DefCtx` vtable mismatches, fixing math/percentile bugs, and writing deterministic test harnesses.
- **Failure mode to watch for:** Early iterations were too eager to assume fixes worked ("`18`-slot guard active cleanly!" — without verifying `DefCtx`!), initially missed the UX impact of an unscaled `960×540` window during Control Experiment B, and had to be explicitly kept from overclaiming before long-soak testing. Clear human pushback and strict forensic checklists made the final work dramatically better.

## What Remains Unproven or Out of Scope

1. **Upstream cause of `d3d11.dll+0x7b314` / `0x14be30` / `0x14bcfd`:** Still open (`sekiro.exe.1900.dmp` crashed on Phase 3 without `mods/`). Needs COM object creation/release lifetime tracking or a much longer vanilla multi-zone soak.
2. **Exact allocator of the Dec 19 `+14,980 MB` commit runaway:** Did not recur on Dec 20–21, but was never reproduced on demand.
3. **Long-duration `16 W` GPU thermal cap + Defender exclusion:** Scripts exist locally, but no 60-minute gameplay log has yet verified `enforced.power.limit = 16.00 W` sustained.
4. **Admin background-service pausing:** Non-elevated `0xFF0` E-core app offloading was tested earlier; elevated Windows service pausing was not validated.
5. **Generalization beyond this machine:** All measurements come from one Dell Inspiron 14 7420 2-in-1 (Windows 11 `26100`, driver `596.08`, `d3d11.dll 10.0.26100.2222`). Results on other laptops or driver versions may differ.
6. **Direct3D 12 games (e.g., *Elden Ring*):** Out of scope; the DX11 upscaler cannot be dropped into D3D12 titles.

## Privacy & Legal Boundaries

- Zero game executables, `.bdt`/`.bhd` archives, `.dcx` parameter files, save files, or raw Windows `.dmp` files are included.
- Local Windows usernames and personal paths are scrubbed from published manifests and source headers.
- This repository documents research and original code under the [MIT License](../LICENSE) (with MinHook under BSD 2-Clause).
