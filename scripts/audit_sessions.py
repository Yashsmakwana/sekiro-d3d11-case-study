"""Reproducible session & manifest integrity auditor (pure Python stdlib).

Usage:
    python scripts/audit_sessions.py
"""
import csv
import json
import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
DATA = ROOT / "data"

def main():
    summary = json.loads((DATA / "manifests" / "session_summary.json").read_text(encoding="utf-8"))
    dumps = json.loads((DATA / "manifests" / "crash_dumps_manifest.json").read_text(encoding="utf-8"))
    bins = json.loads((DATA / "manifests" / "binary_hashes.json").read_text(encoding="utf-8"))

    print("=== SESSION AUDIT (Dec 14 -> Dec 20 daemon CSVs) ===")
    print(f"{'Session':38s} | {'n':>4s} | {'Min':>5s} | {'>=59%':>6s} | {'p50':>5s} | {'VRAM':>6s} | {'Commit':>7s} | {'<1G':>3s} | {'San':>5s}")
    print("-" * 105)
    for s in summary["sessions"]:
        print(
            f"{s['label']:38s} | {s['active_rows']:4d} | {str(s['span_min']):>5s} | "
            f"{str(s['ge59_pct']):>6s} | {str(s['fps_p50']):>5s} | {str(s['vram_max_mb']):>6s} | "
            f"{str(s['commit_max_mb']):>7s} | {s['pclk_lt1g_rows']:3d} | {s['san_max']:5d}"
        )

    print("\n=== CONTROL EXPERIMENTS (no mods, no upscaler) ===")
    for c in summary["controls"]:
        print(f"  {c['label']}: {c['span_min']} min, n={c['active_rows']}, VRAM max={c['vram_max_mb']} MB, commit max={c['commit_max_mb']} MB, SwThermal={c['swthermal_rows']}")

    print("\n=== PHASE 3 IN-DLL STREAM (Dec 21, standalone PID 19160) ===")
    d21 = summary["dec21_perf"]
    print(
        f"  {d21['duration_min']} min, n={d21['rows_active']} active / {d21['rows_total']} total | "
        f">=59%={d21['ge59_pct']}% | p50={d21['fps_p50']} | mean={d21['fps_mean']} | "
        f"upscale p50={d21['upscale_p50_ms']} ms | setter_san={d21['setter_sanitized']} | "
        f"ctx_blocked={d21['ctx_blocked']} | veh={d21['veh_l1']}/{d21['veh_l2']} | "
        f"hitch_dropped={d21['hitch_dropped_cnt']}"
    )

    print(f"\n=== CRASH DUMPS MANIFEST: {len(dumps['dumps'])} dumps documented ===")
    for d in dumps["dumps"]:
        print(f"  {d['file']:24s} {d['capture_timestamp_local'][:19]}  {d['exception_address']:22s} fault_va={d['fault_va']}")

    print(f"\n=== BINARY HASHES: {len(bins['builds'])} builds tracked ===")
    for b in bins["builds"]:
        print(f"  {b['id']:24s} {b['size_bytes']:>7,} B  sha256={b['sha256'] or 'MISSING_NOT_RECOVERED'}")

    # Quick CSV row sanity check
    with open(DATA / "sanitized" / "dec21_perf_2s.csv", encoding="utf-8") as f:
        r21 = [ln for ln in f if ln.strip() and not ln.startswith("#")]
    assert len(r21) - 1 == d21["rows_total"], "Dec 21 CSV row mismatch"

    if "dec28_run" in summary:
        d28 = summary["dec28_run"]
        print("\n=== DEC 28 LIVE ADDENDUM (guarded daemon, no mods, PID 7444) ===")
        print(
            f"  {d28['duration_min']} min, n={d28['active_rows']} active | "
            f">=59%={d28['ge59_pct']}% | p50={d28['fps_p50']} | mean={d28['fps_mean']} | "
            f"VRAM max={d28['vram_max_mb']} MB | catches={d28['total_interceptions']} "
            f"(setter={d28['setter_sanitized']} ctx={d28['ctx_blocked']} veh={d28['veh_l1']}/{d28['veh_l2']}) | "
            f"spike={d28['sekiro_priv_pre_spike_mb']}->{d28['sekiro_priv_spike_mb']} MB"
        )
        with open(DATA / "sanitized" / "dec28_perf_2s.csv", encoding="utf-8") as f:
            r28 = [ln for ln in f if ln.strip() and not ln.startswith("#")]
        assert len(r28) - 1 == 1017, f"Dec 28 perf CSV row mismatch: {len(r28)-1}"
        with open(DATA / "sanitized" / "dec28_commit_spike_window.csv", encoding="utf-8") as f:
            s28 = [ln for ln in f if ln.strip()]
        assert len(s28) - 1 == 25, f"Dec 28 spike CSV row mismatch: {len(s28)-1}"

    if "dec29_run" in summary:
        d29 = summary["dec29_run"]
        print("\n=== DEC 29 LIVE ADDENDUM (guarded daemon, no mods, PID 13008) ===")
        print(
            f"  {d29['duration_min']} min, n={d29['active_rows']} active | "
            f">=59%={d29['ge59_pct']}% | p50={d29['fps_p50']} | mean={d29['fps_mean']} | "
            f"VRAM p50/max={d29['vram_p50_mb']}/{d29['vram_max_mb']} MB | "
            f"setter={d29['setter_sanitized']} veh={d29['veh_l1']}/{d29['veh_l2']} | "
            f"dump=sekiro.exe.13008.dmp (0x14c28b)"
        )
        with open(DATA / "sanitized" / "dec29_perf_2s.csv", encoding="utf-8") as f:
            r29 = [ln for ln in f if ln.strip() and not ln.startswith("#")]
        assert len(r29) - 1 == d29["perf_stream_rows"], f"Dec 29 perf CSV row mismatch: {len(r29)-1}"
        with open(DATA / "sanitized" / "dec29_crash_window.csv", encoding="utf-8") as f:
            s29 = [ln for ln in f if ln.strip()]
        assert len(s29) - 1 == 25, f"Dec 29 crash CSV row mismatch: {len(s29)-1}"

    print("\nAUDIT_OK: manifests and CSVs are internally consistent.")
    return 0

if __name__ == "__main__":
    sys.exit(main())
