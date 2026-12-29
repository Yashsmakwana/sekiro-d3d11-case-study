# Data Directory & Privacy Notice

All data files in this directory are derived from live local telemetry and crash-dump metadata captured between **December 14 and December 29, 2026** on the study host (Dell Inspiron 14 7420 2-in-1, Windows 11 26100).

## Included Files
| File | Contents | Privacy / Provenance |
| :--- | :--- | :--- |
| `manifests/session_summary.json` | Computed summary metrics across all 14 daemon sessions (`Dec 14 – Dec 20`), both control experiments (`Exp A`, `Exp B`), Dec 21 Phase 3 in-DLL stream (`dec21_perf`), and the Dec 28 live addendum (`dec28_run`). | No usernames, paths, or raw dumps. Generated from local CSV logs. |
| `manifests/crash_dumps_manifest.json` | SHA256 hashes, timestamps, minidump coverage flags, faulting offsets, registers, and unwound stack frames for all **9** `sekiro.exe` minidumps (`Dec 14 – Dec 29`). | Local OS username scrubbed (`<GAME_DIR>`, `<LOCALAPPDATA>`). Zero raw dump bytes included. |
| `manifests/binary_hashes.json` | Sizes, SHA256 hashes, and deterministic PE metadata for the archived `v2.1` build, `Exp B` minimal proxy, and Phase 3 (`39ba758`) build. | Documents that the `v2` (`884,495 B`) binary was lost before archival. |
| `sanitized/sessions_all.csv` | Flat CSV version of `manifests/session_summary.json` (`sessions` array) consumed by `scripts/generate_figures.py` and `scripts/audit_sessions.py`. | Zero PII. |
| `sanitized/dec21_perf_2s.csv` | Full 41.28-minute (`1,231` rows, schema v2) in-DLL 2-second bucket stream from the December 21 Phase 3 standalone run (`PID 19160`). | Zero PII (UUID launch ID, QPC timestamps, frame splits, guard counters). |
| `sanitized/dec19_commit_runaway_window.csv` | Final 32 rows (`16:48:40 – 16:50:22`) capturing the `+14,980 MB` virtual-memory commit runaway that forced a hard power-button reset (`BugCheck 0x000001C8`). | Zero PII. |
| `sanitized/dec28_perf_2s.csv` | Full 34.10-minute (`1,017` rows, schema v2) in-DLL 2-second bucket stream from the December 28 guarded Phase 3 run (`PID 7444`, `mods/` disabled). | Zero PII. |
| `sanitized/dec28_commit_spike_window.csv` | Final 25 rows (`14:10:19 – 14:11:20`) capturing the `+7,501.5 MB` private-commit spike without `mods/` and the stale `setter=30, veh_l1=35` exit row bug. | Zero PII. |
| `sanitized/dec29_perf_2s.csv` | Full 43.57-minute (`1,314` rows, schema v2) in-DLL 2-second bucket stream from the December 29 guarded Phase 3 run (`PID 13008`, idol teleport crash at `d3d11.dll+0x14c28b`). | Zero PII. |
| `sanitized/dec29_crash_window.csv` | Final 25 rows (`15:27:51 – 15:28:46`) showing `sekiro_priv_mb` flat (`8,875 → 8,879 MB`) while system commit jumped `+7,138 MB` during WER dump capture, plus clean `0/0` `pid=0` exit rows. | Zero PII. |

## Intentionally Excluded Files
- Raw Windows minidumps (`*.dmp`, ~51 MB each — may contain private process memory).
- Game executable, `.bdt`/`.bhd` archives, `.dcx` parameter bundles, save files, and compiled `dinput8.dll` binaries.
- Unredacted local `modengine_load.log` files containing absolute drive/user paths.

## Statistical Conventions
- **Active gameplay filter** (applied uniformly in `scripts/audit_sessions.py`): `sekiro_pid > 0`, `perf_elapsed_s >= 15.0`, `vram_used_mb >= 900.0`, `avg_fps > 0.0`, and (on schema v2) `perf_is_new == 1`.
- **p99 frame time:** Nearest-rank ceiling (`idx = clamp(ceil(0.99 * n) - 1, 0, n - 1)`).
- **1% / 0.1% lows (Schema v2):** Valid **only** when the tail contains at least `10` observations (`n >= 901` for 1%, `n >= 9,001` for 0.1%).
- **Known logging cap in legacy sessions (`Dec 16 – Dec 19`):** `modengine_load.log` stopped printing `[CrashFix] Sanitized` lines after `hit#10`, so legacy daemon CSVs reported `10` even when raw in-DLL `sekiro_perf.csv` recorded `79,787` (`Dec 19 13:45`). This discrepancy is noted explicitly everywhere those numbers appear.
