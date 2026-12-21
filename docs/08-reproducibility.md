# 08 — Reproducibility Guide

Everything in this repository is structured so you can independently check the numbers, regenerate every chart, run the test suites, and rebuild the DLL deterministically.

## 1. Zero-Dependency Data Audit & Figure Regeneration (Any OS, Python 3.8+)

```bash
python scripts/audit_sessions.py
python scripts/generate_figures.py
python tests/test_telemetry_v2.py
```

Expected results:
- `audit_sessions.py`: prints the full Dec 14–Dec 21 table, both control experiments, all 8 minidumps, all 5 binary hashes, and ends with `AUDIT_OK: manifests and CSVs are internally consistent.`
- `generate_figures.py`: regenerates all 5 vector SVGs under `figures/` using Python's standard library only.
- `test_telemetry_v2.py`: `PY_TELEMETRY_SUMMARY: PASS=19 FAIL=0`.

## 2. Running the Telemetry Daemon (Windows 11, Python 3.10+ with `psutil`)

```powershell
pip install psutil
python src/telemetry/sekiro_telemetry_daemon_v2.py --once
```

Expected: prints `ONCE_OK_COLS: 77` plus one JSON-like sample dict. Check startup pinning in `events_v2_*.log`: `prio_ok: True`, `aff_ok: True`, `aff_mask: 2048` (on 12-CPU hosts). Use `--no-commit-guard` to disable the automatic 12 GB private-commit watchdog, or `--max-sekiro-priv-mb <N>` to adjust it.

## 3. Native C++ Test Suites (Windows 11 + MinGW-w64 GCC 16.1.0 UCRT)

```powershell
$gpp = "g++"  # Tested with MinGW-w64 x86_64-ucrt-posix-seh GCC 16.1.0 (Brecht Sanders r3)

# 1) Telemetry core, ring, rolling tail, nth_element equivalence & speed
& $gpp -O2 -Wall -std=c++17 -static -Isrc/dll tests/test_telemetry_v2.cpp -o test_telemetry_v2.exe
.\test_telemetry_v2.exe
# Expected: CPP_TELEMETRY_SUMMARY: PASS=27 FAIL=0

# 2) Upscaler v2 (compile, DXBC disk cache, CRC rejection, Fast1Pass, lazy 10-bit HQ, RCAS halo check)
& $gpp -O2 -Wall -std=c++17 -static -DUNICODE -D_UNICODE -Isrc/dll tests/test_upscaler_v2.cpp -ld3d11 -ldxgi -lshlwapi -o test_upscaler_v2.exe
.\test_upscaler_v2.exe
# Expected: TOTAL FAILURES: 0 (27/27 PASS)

# 3) Dual-context ImmCtx vs DefCtx vtable hooking & sanitization test on live d3d11.dll
& $gpp -O2 -Wall -std=c++17 -DUNICODE -D_UNICODE -Isrc/dll -Isrc/dll/MinHook/include `
    tests/test_defctx_vtable.cpp `
    src/dll/MinHook/src/buffer.c src/dll/MinHook/src/hook.c `
    src/dll/MinHook/src/trampoline.c src/dll/MinHook/src/HDE/hde64.c `
    -ld3d11 -o test_defctx_vtable.exe
.\test_defctx_vtable.exe
# Expected: distinct ImmCtx vs DefCtx slots = 18/18 | PASS: ImmHits=2 DefHits=2 (zero crash)
```

## 4. Deterministic DLL Build (MinGW-w64 GCC 16.1.0)

`src/dll/build_dll.ps1` records compiler versions, flags, object SHA256s, imports, and emits a `build_manifest.json` without overwriting any live binary. Because the original script pins a local MinGW-w64 path (`D:\Projects\mingw64\mingw64\bin\g++.exe`), adjust `$Gpp`, `$Gcc`, and `$Objdump` if your toolchain lives elsewhere.

```powershell
src/dll/build_dll.ps1 -StagingDir .\staging_a -Deterministic
src/dll/build_dll.ps1 -StagingDir .\staging_b -Deterministic
Get-FileHash .\staging_a\dinput8.dll, .\staging_b\dinput8.dll -Algorithm SHA256
```

Reference output (commit `39ba758`):
- Size: **`925,162` bytes**
- SHA256: **`9ABC5BA1E8C201541BD114B8EC563FDCD731C2BAE4AB7D9B3A0CFAA6DBDD90FE`**
- PE metadata: `TimeDateStamp=0`, `ImageBase=0x243500000`, `DllCharacteristics=0x160`, `.reloc` RVA `0x6a000` size `0x488`, export `DirectInput8Create`
- Static imports: strictly system DLLs (`KERNEL32.dll`, `api-ms-win-crt-*-l1-1-0.dll`, `SHLWAPI.dll`, `USER32.dll`, `WINMM.dll`) — zero static `d3d11`, `dxgi`, `D3DCompiler_47`, `dbghelp`, `ole32`, or `bcrypt` imports.

*(Note: this repository does NOT provide prebuilt `.dll` binaries or game-configuration instructions for piracy/bypassing software protections; all code is published strictly for engineering study and review.)*
