# 10 — December 29 Live Addendum: Dump #9 (`d3d11.dll+0x14c28b`), Full `DefCtx` SRV Audit & Phase 3.1

> **Status:** Post-publication addendum (`2026-12-29`, `43.57 min` live run, `PID 13008`, ended on idol teleport crash). All metrics come directly from `data/manifests/session_summary.json["dec29_run"]`, `data/manifests/crash_dumps_manifest.json` (dump #9), `data/sanitized/dec29_perf_2s.csv`, and `data/sanitized/dec29_crash_window.csv`.

One day after patching the telemetry daemon (`e30c6e5`), a 43.6-minute non-elevated gameplay session with `mods/` still disabled (`useModOverrideDirectory=0`) **verified our daemon fixes live**, **crashed on an idol teleport at a brand-new `d3d11.dll` offset (`0x14c28b`)**, and led to a complete audit of all 6 `DeferredContext::*SetShaderResources` functions and our Phase 3.1 build (`023fdb4`).

---

## 1. Run Summary & Daemon Patch Verification (`Dec 29` + `Dec 28 Run #2`)

| Field | Dec 28 Run #2 (`14:22–14:55`) | Dec 29 (`14:44:53–15:28:27`) |
| :--- | :--- | :--- |
| Duration / Active rows | `32.81 min` / `954` | `43.57 min` / `1,246` (`1,270` total, `1,314` `perf_stream`) |
| FPS (`≥59%` / `≥55%` / `p50` / `mean`) | `37.5%` / — / `57.91` / `53.55` | **`27.0%` / `61.5%` / `56.70` / `53.98`** (`min 17.85`) |
| Tails (`1% low` / `0.1% low` / `p99`) | — | `21.47` / `12.75` / `21.28 ms` (`max_ms=831.342 ms` at `15:28:05`) |
| Splits (mean / p50) | — | `work 18.715 / 17.427` · **`upscale 0.036 / 0.034`** · `present 0.131 / 0.122 ms` |
| VRAM (`p50` / `max` / `≥1,905 MB`) | — / `2,019.0 MB` / — | **`1,914.0` / `2,023.0 MB`** (`661/1,246` rows ≥ DXGI budget!) |
| Thermals / Clocks | — | `86°C` p50 · `19.21 W` · `P-core 2,068.5 MHz` (`1` `<1G`, `SwThermal=888`) |
| `sekiro_priv_mb` (`p50` / `max`) | — / `9,008.6 MB` | `8,886.7` / `9,282.7 MB` (commit guard did **not** trigger) |
| Guards (`setter` / `ctx` / `veh_l1` / `veh_l2`) | `23,636` / `0` / `84,829` / `0` | **`86,475` / `0` / `20,785` / `0`** |
| Outcome | Clean exit (`0` dumps) | **`sekiro.exe.13008.dmp`** (`d3d11.dll+0x14c28b`) |

- **Daemon patch `e30c6e5` verified live on Dec 29:** startup logged `guard_can_terminate=True, guard_err=0` (non-elevated launch), and the final `pid=0` rows at `15:28:46` cleanly logged `setter_sanitized=0, veh_l1=0` instead of stale fallback counts.
- **Stream integrity:** `missed_seqs=0`, `ring_overflow_cnt=0`, `seq_overflow_cnt=0`, `qpc_discont_cnt=0`, `hitch_dropped_cnt=10,910` (4,000-row cap hit at `1,079.048 s`). Early dips coincided with `MsMpEng.exe` (`165%`), `SupportAssistAgent.exe` (`110%`), `Dell.TechHub.*` (`85%`), and `DSAService.exe` (`81%`).

---

## 2. Dump #9 (`sekiro.exe.13008.dmp`) — Why All 4 Layers Missed `d3d11.dll+0x14c28b`

- **SHA256:** `FE97E3EC75FE1EBA0AA8C9FCD7F35737C2857D77000009809F517E9BF1FAC6BA` (`53,465,046 B`, `3,560` memory ranges / `53,205,473 B`, EventLog `1000` at `15:28:29`, dump written `15:28:33`).
- **Exception:** `0xc0000005` `READ` at **`0x00000008010000a0`** (`rdx + 0x80`), **`rdx = 0x0000000801000020`**, `r13 = 0x20` (`startSlot 32`), `r14 = 0x3` (`numViews 3`), `r12 = 0x7ff43911f9f0`.
- **Unwound stack (`.pdata`/`.xdata`):**
  ```text
  [0] d3d11.dll+0x14c28b      (DefCtx SRV[0] 0x14c230 Loop 1: mov r9, [rdx+0x80])
  [1] sekiro.exe+0x1b5d3a2    (setter[4])
  [2] dinput8.dll+0x8346      (hkViewSetter<4>)
  [3] sekiro.exe+0x469ffc     (same caller as Dec 19 6504.dmp!)
  [4] sekiro.exe+0x40b328
  ```
- **Why shape validation missed `0x801000020`:** The `ppViews` array at `r9 = 0x63d8de10` held `['0x801000020', '0x0', '0x5c884be8', '0x186b88f68']`. Value `0x801000020` is `>= 0x10000`, `<= 0x00007FFFFFFFFFFF`, and 8-byte aligned (`& 7 == 0`), so both `hkViewSetter<4>` and `Context[Def]` let it pass (just like `0x3F800000` on Dec 28!).
- **Why `VEH L2` missed `0x14c28b`:** Phase 3's matcher only recognized `mov rax/rsi,[r8+0x80]` and `mov r13,[r14+0x80]`. `DefCtx SRV[0]` (`0x14c230`) uses **`rdx`/`r9`** instead:
  ```asm
  14c282: mov  rdx, [r15+rax*8]     ; rdx = 0x801000020
  14c286: test rdx, rdx
  14c289: je   0x14c2d3             ; null-skip loop increment (inc ebx; cmp ebx, ebp; jb 0x14c280)
  14c28b: mov  r9,  [rdx+0x80]      ; CRASH: READ 0x00000008010000a0
  ```

### Note on the `+7.1 GB` *System* Commit Jump at `15:28:29`
Unlike Dec 28 (where *`sekiro_priv_mb`* itself jumped `8,691 → 16,192 MB`), on Dec 29:
- `15:28:27` (last active frame, `60.00 FPS`): `sekiro_priv_mb = 8,874.8 MB`, system commit `15,660.5 / 24,324.7 MB`.
- `15:28:29–31` (`sekiro.exe` at `0% CPU`, `94` threads): **`sekiro_priv_mb` stayed flat (`8,878.8 MB`)**, while **system** commit jumped `+7,138 MB` to `22,798.9 / 26,388.1 MB`, then dropped back to `15,449.0 MB` at `15:28:33` right as `sekiro.exe.13008.dmp` finished writing. *(Coincides with WER dump capture; no per-process snapshot ran at `15:28:29`, so the exact external owner is not proven.)*

---

## 3. Complete Audit of All 12 `*SetShaderResources` Functions (`d3d11.dll 10.0.26100.2222`)

- **`ImmCtx SRV[0..5]`** (`0x15b5d0`, `0x15a360`, `0x1841f0`, `0x183df0`, `0x184530`, `0x184c40`): **0** `[view+0x80]` reads (different code layout).
- **`DefCtx SRV[0..5]`**: **3** gaps existed in Phase 3:

| Slot | RVA Bounds | Loop 1 `[view+0x80]` | Phase 3 | Loop 2 `[view+0x80]` | Phase 3 |
| :--- | :--- | :--- | :---: | :--- | :---: |
| **`SRV[0]`** | `0x14c230..0x14c4db` | `0x14c28b` (`test rdx; je +0x48; mov r9,[rdx+0x80]`) | **MISS** | `0x14c33a` (inline `r14`/`r13`) | Covered |
| `SRV[1]` | `0x14bf60..0x14c21f` | `0x14bfa0` (short `r8`/`rax`) | Covered | `0x14c0f4` (cold `r8`/`rsi`) | Covered |
| `SRV[2]` | `0x14b9e0..0x14bca1` | `0x14ba20` (short `r8`/`rax`) | Covered | `0x14bb5b` (cold `r8`/`rsi`) | Covered |
| **`SRV[3]`** | `0x14b470..0x14b713` | `0x14b5a3` (cold `r8`/`rax` → `0x14b4c1`) | **MISS** | `0x14b5f9` (cold `r8`/`rsi`) | Covered |
| **`SRV[4]`** | `0x14af20..0x14b1b9` | `0x14b10a` (cold `r8`/`rax` → `0x14af71`, `d=0x1a2`) | **MISS** | `0x14b053` (cold `r8`/`rsi`) | Covered |
| `SRV[5]` | `0x14bcb0..0x14bf59` | `0x14bcfd` (short `r8`/`rax`, `15916.dmp`) | Covered | `0x14be30` (cold `r8`/`rsi`, `6392`/`14976.dmp`) | Covered |

Every null-skip target (`0x14c2d3`, `0x14c3d9`, `0x14b4c1`, `0x14af71`) was disassembled and confirmed to be the exact loop-increment/null-slot continuation path.

---

## 4. Phase 3.1 Fix & Verification (`023fdb4`)

We extracted the shared matcher into [`src/dll/VehL2Pattern.h`](../src/dll/VehL2Pattern.h) (included directly by [`src/dll/PerfHooks.cpp`](../src/dll/PerfHooks.cpp) and [`tests/test_veh_l2_all6.cpp`](../tests/test_veh_l2_all6.cpp)), adding:
1. `Loop1ShortRdx` (`test rdx,rdx; je +disp8; mov r9,[rdx+0x80]`) for `SRV[0]` (`0x14c28b`).
2. `ColdLoop1R8` (`mov rax,[r8+0x80]` via `test r8,r8; jne rel32`) for `SRV[3]` / `SRV[4]`.
3. Expanded cold-branch scan window from `320` to `512` bytes to cover `SRV[4]` (`d = 0x1a2 = 418`).

We deliberately did **not** narrow `IsValidUserViewPtr`: valid heap views (`0x5c884be8`, `0x186b88f68`) sat right beside `0x801000020` in the same `ppViews` array, so guessing address cutoffs would risk dropping live textures.

### Build & Automated Test Results
- **Deterministic dual build:** `925,728 B`, **`SHA256 = FC9B5D4054BB0658156AD6784688928594ACF814A72B41CFD374E5889B271A7D`** (`DUAL_MATCH=True`, `TimeDateStamp=0`, `ImageBase=0x243500000`, `DllCharacteristics=0x160`, `.reloc 0x6a000 / 0x484`, single export `DirectInput8Create`, system-only imports).
- **Live `d3d11.dll` byte test:** `test_veh_l2_all6.exe` → **`PASS=17 FAIL=0`** (all `12/12` `DefCtx SRV[0..5]` Loop1/Loop2 sites + `4` negative sites incl. `0x7b314` + bounds/null checks).
- **Native regressions:** `test_defctx_vtable.exe` **`18/18` (`ImmHits=2 DefHits=2`)**, `test_telemetry_v2_p3.exe` **`PASS=27 FAIL=0`** (`52.6 µs` mean), `test_upscaler_v2_p3.exe` **`TOTAL FAILURES: 0`**.

### Honest Caveats (Not Yet Solved)
- **Automated tests do not substitute for live gameplay validation.** Phase 3.1 is deployed (with Phase 3 backed up for rollback), **but has not yet completed a long-duration gameplay soak.**
- **This is survivability, not root-cause resolution.** `d3d11.dll+0x7b314` (where an apparently valid outer pointer carries a NULL/bad `[rax+0xa0]`) and the upstream reason *Sekiro* emits `0x801000020` / `0x3F800000` at `sekiro.exe+0x469ffc` remain **open**.
