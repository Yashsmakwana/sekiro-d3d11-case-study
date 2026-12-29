# 05 — Crash Forensics: 8 Minidumps, the `DefCtx` Blind Spot & Dec 19 Runaway

Machine-readable manifest (hashes, timestamps, registers, stack frames — zero raw `.dmp` bytes): [`data/manifests/crash_dumps_manifest.json`](../data/manifests/crash_dumps_manifest.json).

## Summary of All 8 Windows Minidumps (`Dec 14 – Dec 21, 2026`)

All 8 dumps are standard Windows Error Reporting minidumps (`MDMP`, `flags = 0x200121`, `50.8–51.7 MiB`). Every single dump contains the faulting thread's stack (`RSP`), and **none** of the 8 contains the referenced heap pages (`RCX`, `RDX`, `R8`, `R12`).

| # | Dump (Local Date) | Fault Site | Fault VA | Key Register | Build / Context |
| :-: | :--- | :--- | :--- | :--- | :--- |
| 1 | `sekiro.exe.10532.dmp` (`Dec 14 17:48`) | `sekiro.exe+0x1b5d7da` | `0xf` | `RCX = 0xffffffffffffffff` | Early DLL, before `setter[5]` hook |
| 2 | `sekiro.exe.12616.dmp` (`Dec 14 17:53`) | `sekiro.exe+0x1b5d7da` | `0xf` | `RCX = 0xffffffffffffffff` | Early DLL, same call chain (`0x395918`) |
| 3 | `sekiro.exe.15916.dmp` (`Dec 16 18:37`) | `d3d11.dll+0x14bcfd` | `0x82` | `R8 = 0x2` | `DefCtx` unhooked; D3D11 Loop 1 |
| 4 | `sekiro.exe.6392.dmp` (`Dec 18 16:33`) | `d3d11.dll+0x14be30` | `0xffffffffffffffff` | `R8 = 0x7f7fffff7f7fffff` (`FLT_MAX`) | `DefCtx` unhooked; D3D11 Loop 2 |
| 5 | `sekiro.exe.14976.dmp` (`Dec 18 17:09`) | `d3d11.dll+0x14be30` | `0x38000080` | `R8 = 0x38000000` | `DefCtx` unhooked; co-occurred with `96.2%` commit |
| 6 | `sekiro.exe.388.dmp` (`Dec 18 18:37`) | `d3d11.dll+0x7b314` | `0x80` | `RDX = 0x0` | `DefCtx` unhooked; `v2` (`884,495 B`, lost) |
| 7 | `sekiro.exe.6504.dmp` (`Dec 19 14:39`) | `d3d11.dll+0x7b314` | `0xffffffffffffffff` | `RDX = 0x2a00000002001000` | `DefCtx` unhooked; `v2.1` (`ImmCtx` hooked only) |
| **8** | **`sekiro.exe.1900.dmp` (`Dec 21 15:57`)** | **`d3d11.dll+0x7b314`** | **`0x80`** | **`RDX = 0x0`** | **Phase 3: `DefCtx` hooked, `mods/` removed** |
| **9** | **`sekiro.exe.13008.dmp` (`Dec 29 15:28`)** | **`d3d11.dll+0x14c28b`** | **`0x8010000a0`** | **`RDX = 0x801000020`** | **Phase 3 + `mods/` off; `DefCtx SRV[0]` Loop 1 `rdx`/`r9` missed `VEH L2` ([10 — Dec 29](10-dec29-addendum.md))** |

## The Biggest Breakthrough: All 18 `v2.1` Context Guards Were Dead Code

On December 19, runtime probing of `d3d11.dll 10.0.26100.2222` revealed something embarrassing and decisive:

- `ImmediateContext` (`vtbl 0x1801d48a8`) puts `PSSetShaderResources` at `0x15b5d0` and `CSSetShaderResources` at `0x184c40`.
- **`DeferredContext` (`vtbl 0x1801d6e68`) puts `PSSetShaderResources` at `0x14c230` and `CSSetShaderResources` at `0x14bcb0`.**
- Across all **18** hooked slots, **zero** addresses were shared (`0/18` hooked in `v2.1`, verified by `tests/test_defctx_vtable.cpp`).

Every D3D11 crash (`15916`, `6392`, `14976`, `388`, `6504`) executed on `DeferredContext`. Our `v2.1` hooks literally never saw those calls.

## Why Phase 3 *Still* Crashed at `15:57:23` on December 21

In Phase 3, we hooked all **18/18** `DeferredContext` slots **and** removed `mods/` (`useModOverrideDirectory=0`). Fifteen seconds before our clean 41.3-minute session, `sekiro.exe.1900.dmp` still crashed at `d3d11.dll+0x7b314` (`mov r8, [rdx+0x80]` with `RDX = 0x0`, `RAX = 0x7ff4379c58d0`).

Look at the stack frames inside `1900.dmp`:
```text
d3d11.dll+0x7b314     (fault: read [rdx+0x80], rdx=0x0)
d3d11.dll+0x3db98     (loads rax=[r12], rdx=[rax+0xa0])
d3d11.dll+0x183c79
d3d11.dll+0x14bd39    (DefCtx CSSetShaderResources)
sekiro.exe+0x1b5d805  (setter[5])
dinput8.dll+0x96a4    (our Phase 3 Context[Def] guard!)
sekiro.exe+0x1b5d3b2
```

This single dump simultaneously **proved two things** and **disproved one assumption**:
1. **Disproved:** `mods/param/gameparam/gameparam.parambnd.dcx` was *not* the sole cause of `d3d11.dll+0x7b314` (`mods/` was stashed and `useModOverrideDirectory=0`).
2. **Proved:** Our `Context[Def]` guard *is* active and live — 15 seconds later in `PID 19160`, it blocked **`11,382`** misaligned `0x7FF43821D73C` SRV pointers (4-byte aligned, not 8-byte aligned!).
3. **Proved:** **Pointer-shape validation (`IsValidUserViewPtr`) cannot catch a stale or malformed outer object whose address looks canonical and 8-byte aligned, yet whose internal pointer (`[rax+0xa0]`) is `0x0` or `0x2a00000002001000`.**

*Note on `last_crash_forensics.log`:* Even after hardening `CrashFilter` in Phase 3, `last_crash_forensics.log` was not emitted on `1900.dmp` — consistent with `SetUnhandledExceptionFilter` being overridden later by the game/runtime or bypassed by WER. We record this openly rather than assuming the filter fired.

## The Separate Incident: December 19 `+14,980 MB` Commit Runaway

Raw 42-row window: [`data/sanitized/dec19_commit_runaway_window.csv`](../data/sanitized/dec19_commit_runaway_window.csv).

At `16:49:59`, `sekiro.exe` (restored `v2.1` + `mods/`) ran normally (`60.00 FPS`, `RSS 2,861.6 MB`, system commit `17,472.3 / 20,164.7 MB`). Then:
- **`16:50:02` (≤ 3 s later):** system commit jumped **`+8,195 MB`** to `25,667.3 / 26,776.9 MB`; `sekiro.exe` private commit doubled from `7,897.5 MB` to **`15,801.5 MB`**.
- **`16:50:04 – 16:50:06`:** GPU stalled at `0% / 300 MHz`; available RAM plunged to **`21.4 MB → 6.7 MB`**.
- **`16:50:13`:** `MemCompression` spiked to `21.75%`, hard pagefaults hit **`3,226.2 / s`**.
- **`16:50:18 – 16:50:22`:** Commit hit **`32,452.7 / 32,452.7 MB` (100.00%)** (`sekiro_rss = 10,014.1 MB`), hard-locking Windows and forcing a manual power-button reset (`BugCheck 0x000001C8`).

The exact allocator inside `sekiro.exe` that consumed `+15 GB` in ~20 seconds remains **unidentified** (no `+8 GB` loop exists in our DLL source). Removing `mods/` + Phase 3 hardening correlated with zero recurrences across Dec 20–21, and `--commit-guard` protects the host at `12 GB`, **but correlation is not proof of cause**.

## What Would Actually Solve `0x7b314`?

Stop adding speculative VEH skips or address heuristics. The next credible engineering step is **lifetime tracking** — instrumenting `ID3D11Device::CreateShaderResourceView` / `Release` (or running a controlled *vanilla* multi-hour soak across the same map/death transitions with `sekiro.exe` untouched) to prove whether the malformed object originates inside *Sekiro* itself, inside our `dinput8.dll` proxy/upscaler/pacer, or from a concurrency/streaming race.
