# 03 — Custom Direct3D 11 Spatial Upscaler (v1 → v2)

Source code: [`src/dll/UpscalerConfig.h`](../src/dll/UpscalerConfig.h), [`src/dll/UpscalerShaders.h`](../src/dll/UpscalerShaders.h), [`src/dll/DxgiUpscaler.h`](../src/dll/DxgiUpscaler.h).

## Why Not Just Use Fullscreen `960×540` or FSR 1.0 Two-Pass?

- Windows display scaling at `960×540` blurs edges badly and fights *Sekiro*'s windowed/borderless table (which does not natively expose `960×540`).
- Standard two-pass FSR 1.0 (`EASU` + `RCAS`) allocates a full `1920×1200` intermediate render target (`8.79 MiB` extra VRAM at 32 bpp) — costly on a `1,905 MB` MX550 running right near the spill threshold.
- Compiling HLSL at startup keeps `D3DCompiler_47.dll` resident and slows launch.

## Six Defects Found in v1 & Fixed in v2

1. **RCAS anti-ringing bug:** v1 omitted `min(mn4, e)` / `max(mx4, e)` in `hitMin` / `hitMax`, loosening overshoot bounds ~8× and creating dark halos around bright sparks and UI text. Fixed to match AMD `ffx_fsr1.h` (`FsrRcasF`).
2. **8-bit banding & staircase jaggies:** Added an optional directional edge-only pre-filter (`edgeAA=1`) and Interleaved Gradient Noise (`±0.5/255`) anti-banding dither.
3. **Avoidable `8.79 MiB` intermediate RT:** Default **`PSFast1Pass` (`mode=0`)** combines 12-tap directional reconstruction, edge pre-filter, center-inclusive inline CAS, and IGN dither in **one pass** with **`0.00 MiB` intermediate RT**. Two-pass HQ (`mode=1`) allocates `R10G10B10A2_UNORM` lazily only when toggled on, and frees it immediately when switched back.
4. **Wasted `16:10` black rows:** Moved Sekiro's patched windowed resolution slot (`1024×576` table entry at `0x143b1d738`) from `960×600` (60 dead rows = 10% wasted work) to native `16:9` **`960×540`** (`lowResRT ≈ 1.98 MiB`).
5. **`D3DCompiler_47.dll` residency:** Added a `UCV2` v3 disk cache (`FNV-1a` + `CRC32`, `38,220 B`). Cold boots compile once and `FreeLibrary(hCompiler)`; warm boots **never load** `D3DCompiler_47.dll` at all.
6. **DXGI lifecycle safety:** Added `IDXGISwapChain1::Present1` (`vtbl[22]`), `DXGI_PRESENT_TEST` and `IsIconic` guards, `GetDeviceRemovedReason()` TDR rebuild, `cachedBackTex` RTV identity check, atomic render dimensions, and debounced live hotkeys (`Ctrl+F8..F11`, auto-saved atomically to `modengine.ini`).

## Measured Cost & Verification

| Metric | Value | Source |
| :--- | :--- | :--- |
| Native D3D11 unit suite (`tests/test_upscaler_v2.cpp`) | **`27/27 PASS`** (`0` failures) | GCC 16.1.0 + real D3D11 device |
| Spark halo floor (`Fast1Pass`, bg=`25`) | `minNearSpark = 25` (zero dark undershoot) | `test_upscaler_v2.cpp` |
| Spark halo floor (`Fsr1Hq2Pass`, bg=`25`) | `minNearSpark = 17` (`≥ 15`, no 0-crush) | `test_upscaler_v2.cpp` |
| Intermediate RT VRAM (`Fast1Pass` vs. v1 FSR1) | `1.98 MiB` vs. `10.99 MiB` (**`-82%`**) | Live swap-chain & texture sizing |
| Live `upscale_ms` (Dec 21, 1,225 active buckets) | **`0.029 ms` median**, `0.039 ms` mean (`0.013–0.014 ms` at locked 60 FPS) | `data/sanitized/dec21_perf_2s.csv` |
| Live `upscale_ms` (Dec 20, BG storm) | `0.034 ms` median, `0.046 ms` mean | `session_summary.json` |

## What This Upscaler Is *Not*

- It is a **spatial** upscaler, not temporal (`DLSS`/`FSR 2`/`XeSS`). It has zero motion vectors, zero ghosting, and zero sub-pixel temporal recovery — fine shimmering edges remain inherent to `960×540` input.
- It targets **Direct3D 11** only. Direct3D 12 games (such as *Elden Ring*) require a separate command-list / root-signature architecture.
- It uses standard `SwapEffect=0` (`DISCARD`) rather than `FLIP_DISCARD + ALLOW_TEARING`, because MUXless Optimus broke physical panel scanout under forced tearing.
