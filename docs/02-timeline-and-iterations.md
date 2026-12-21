# 02 — Timeline & Engineering Iterations (Dec 14 – Dec 21, 2026)

This chapter walks chronologically from the first baseline capture through the final December 21 crash-and-survival run. Every number is reproduced by running `python scripts/audit_sessions.py`.

## Complete Run History

| Date / Label | Span | `n` | `≥59 FPS` | `p50` / `mean` | Peak VRAM | Peak Commit | `pclk <1G` | `san` / `ctx` | Key Outcome |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :--- |
| Dec 14 — Initial pacer + plan | `3.6m` | `105` | `87.6%` | `59.76` / `59.21` | `1,595 MB` | N/A | `0` | `0 / 0` | First proof of 60 FPS pacing |
| Dec 15 — 720p heat-soak baseline | `35.0m` | `1,006` | **`41.6%`** | `57.66` / `51.11` | `1,776 MB` | N/A | **`38`** | `0 / 0` | Established true sustained baseline |
| Dec 16 AM — Phase 3 + Butterfly | `38.9m` | `1,126` | `57.2%` | `59.70` / `46.72` | `1,878 MB` | N/A | `38` | `10* / 0` | Caught `setter[5]` corrupt ptrs; idle tail lowers mean |
| Dec 16 PM — Pre-`0x50` BSOD | `7.2m` | `196` | `97.4%` | `60.00` / `59.82` | `1,544 MB` | N/A | `0` | `10* / 0` | Ended in `BugCheck 0x00000050` (commit/PF limit) |
| Dec 16 Eve — 720p + 4–16 GB PF | `57.5m` | `1,675` | `72.3%` | `59.97` / `56.29` | **`1,996 MB`** | `14,345 MB` | `18` | `10* / 0` | `0` BSODs after PF resize; `d3d11+0x14bcfd` (`15916.dmp`) |
| Dec 16 Night — 720p LOW (3 PIDs) | `41.9m` | `706` | `78.8%` | `59.94` / `58.66` | `1,982 MB` | `15,761 MB` | `0` | `10* / 0` | Big gain, still exceeded `1,905 MB` VRAM |
| Dec 17 — Upscaler v1 (`960×600`) | `10.0m` | `295` | `88.1%` | `59.97` / `58.22` | **`1,775 MB`** | `15,359 MB` | `7` | `10* / 0` | `-207 MB` VRAM; `brave.exe` open caused 1 dip |
| Dec 18 PM — Multi-run (4 PIDs) | `91.6m` | `2,605` | `70.1%` | `59.94` / `54.60` | `1,991 MB` | `21,492 MB` | `220` | `10* / 0` | Two `d3d11+0x14be30` faults (`6392`, `14976`) |
| Dec 18 Eve — v2 dev/hotkeys | `4.2m` | `46` | `58.7%` | `59.64` / `57.33` | `1,535 MB` | `16,774 MB` | `0` | `0 / 0` | Live hotkey & DXBC cache smoke tests |
| Dec 18 Night — v2 `960×540` `Fast1Pass` | `9.4m` | `278` | **`92.1%`** | **`59.99`** / **`59.69`** | **`1,660 MB`** | `14,909 MB` | `0` | `10* / 0` | Best short run; ended in `d3d11+0x7b314` (`388.dmp`). **Binary lost.** |
| Dec 18 Smoke — v2.1 + Telemetry v2 | `0.3m` | `14` | `64.3%` | `59.95` / `57.84` | `1,241 MB` | `16,407 MB` | `0` | `0 / 0` | Short smoke test (`18`-slot `ImmCtx` only) |
| Dec 19 PM — v2.1 (53m) | `52.4m` | `1,439` | `54.6%` | `59.41` / `53.15` | `2,015 MB` | `17,229 MB` | `48` | **`79,787†` / 0** | Dell SupportAssist storm; ended `0x7b314` (`6504.dmp`) |
| Dec 19 Eve — v2.1 PC crash | `14.5m` | `416` | `90.4%` | `60.00` / `58.79` | `1,696 MB` | **`32,453 MB`** | `5` | `12,453† / 0` | **`+14,980 MB` commit runaway** → hard reset (`0x1C8`) |
| **Exp A** — Vanilla control (`720p`) | `58.2m` | `1,688` | N/A | N/A | `2,015 MB` | `20,397 MB` | N/A | N/A | **0 crashes**, `1,015` `SwThermal` rows |
| **Exp B** — `960×540` patch only | `15.4m` | `454` | N/A | N/A | `1,858 MB` | `20,449 MB` | N/A | N/A | **0 crashes**, tiny unscaled window (UX mistake) |
| Dec 20 — Phase 3 (guarded daemon) | `10.2m` | `294` | `38.4%` | `56.97` / `48.98` | `2,019 MB` | `18,559 MB` | `0` | `2,559 / 0` | **0 crashes**; heavy BG storm (Defender/TiWorker/Dell) |
| **Dec 21 — Phase 3 (standalone)** | **`41.3m`** | **`1,225`** | **`67.6%`** | **`59.94` / `53.76`** | N/A | N/A | N/A | **`102,325 / 11,382`** | **Preceded 15s by `1900.dmp` (`0x7b314`)**, then ran 41.3m clean exit |

*\*Legacy daemon CSVs capped `[CrashFix] Sanitized` counting at `10` because `modengine_load.log` stopped printing after `hit#10`. †Raw `sekiro_perf.csv` totals recovered for Dec 19 (`79,787` and `12,453`).*

## Why We Stopped Chasing FPS and Switched to Forensics (Dec 18–21)

After Dec 18 hit `92.1% ≥ 59 FPS` over 9.4 minutes, it would have been easy to declare victory and stop. Instead, we ran a strict audit and immediately hit five uncomfortable truths:

1. **9.4 minutes is not validation.** Our next 52-minute run on Dec 19 dropped to `54.6% ≥ 59 FPS` during a background update storm and crashed at `d3d11.dll+0x7b314`.
2. **Our `v2` binary was unarchived.** Only `v2.1` (`893,533 B`) existed on disk; `v2` (`884,495 B`) was gone. From that point onward, we initialized Git tracking, pinned MinGW-w64 flags, and archived hashes before every change.
3. **Our 18-slot D3D11 guard was dead code on *Sekiro*.** Runtime inspection proved `DeferredContext` and `ImmediateContext` share **0 of 18** hooked vtable addresses.
4. **Control experiments isolated `mods/` + `dinput8.dll` vs. vanilla — then Dec 21 refined the conclusion.** Vanilla (`Exp A`, 58.2m) and minimal `960×540` patch (`Exp B`, 15.4m) had 0 crashes and 0 commit spikes. Removing `mods/` and hardening `dinput8.dll` stopped the commit runaway on Dec 20 and Dec 21, **yet `sekiro.exe.1900.dmp` proved `d3d11.dll+0x7b314` still fires without `mods/` and with `DefCtx` hooked.**
5. **Instrument honesty matters more than flattering graphs.** Dec 20's `38.4% ≥ 59 FPS` stays right in Figure 1 alongside Dec 18's `92.1%`, because real laptops run Defender, Windows Update, Chrome, and Dell agents — not sterile benchmark booths.

## Why `Exp A` & `Exp B` Have "N/A" FPS

Both control experiments intentionally ran **without** `dinput8.dll`'s `Present` hook so we could test vanilla stability with zero rendering detours. They accurately logged VRAM, commit, RAM, thermals, and crash events, and honestly do **not** report FPS.
