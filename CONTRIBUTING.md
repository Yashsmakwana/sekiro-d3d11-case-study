# Contributing & Auditing

This repository is a published engineering case study rather than an active game mod package. Issues, critiques, corrections, and independent audits are warmly welcomed.

## What Is Most Valuable
1. **Spotting flaws in methodology or math** — percentile conventions, sample filtering, telemetry bias, or minidump unwinding.
2. **Reproducing tests on other Windows 11 / Optimus laptops** — especially `DeferredContext` vtable behavior and `Fast1Pass` frame cost.
3. **Ideas for the open root cause** — tracking *object creation/lifetime* (rather than pointer shape) for the recurring `d3d11.dll+0x7b314` / `0x14be30` faults where outer COM pointers appear canonical and aligned.

## Rules for Submissions
- Never submit copyrighted game executables, archives, parameter bundles, save files, or raw Windows minidumps containing personal memory pages.
- Separate **empirically measured facts** from **hypotheses**. If you claim a fix or improvement, include hardware specs, sample count, duration, and failure cases.
- Do not strip or rewrite historical data files; add new artifacts alongside existing ones.
