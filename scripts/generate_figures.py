"""Pure-stdlib Python SVG figure generator for the Sekiro D3D11 Case Study.

Zero external dependencies (no matplotlib/numpy required).
Reads exclusively from data/manifests/ and data/sanitized/ and writes five
deterministic vector SVGs under figures/.
"""
import csv
import html
import json
import pathlib

ROOT = pathlib.Path(__file__).resolve().parent.parent
DATA = ROOT / "data"
FIG = ROOT / "figures"
FIG.mkdir(parents=True, exist_ok=True)

FONT = "Inter, -apple-system, BlinkMacSystemFont, 'Segoe UI', Roboto, Arial, sans-serif"
MONO = "'JetBrains Mono', ui-monospace, SFMono-Regular, Menlo, Consolas, monospace"

def esc(s):
    return html.escape(str(s), quote=True)

def svg_open(w, h, title):
    return (
        f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {w} {h}" width="{w}" height="{h}" '
        f'role="img" aria-label="{esc(title)}" font-family="{FONT}">\n'
        f'<title>{esc(title)}</title>\n'
        f'<rect x="0.5" y="0.5" width="{w-1}" height="{h-1}" rx="12" fill="#ffffff" stroke="#d0d7de"/>\n'
    )

def svg_close():
    return "</svg>\n"

def make_fig01_fps_progression(summary):
    # Curated chronological gameplay runs (excluding 0.25m smoke & 4.2m dev hotkey test)
    skip = {"Dec 18 Eve — v2 dev/hotkeys", "Dec 18 Smoke — v2.1 + Telemetry v2"}
    runs = []
    for s in summary["sessions"]:
        if s["label"] in skip or s.get("ge59_pct") is None:
            continue
        runs.append((
            s["label"].replace(" — ", ": "),
            s["ge59_pct"],
            s["fps_p50"],
            s["span_min"],
            s["active_rows"],
        ))
    # Append Dec 21 in-DLL 41.28m run
    d21 = summary["dec21_perf"]
    runs.append((
        "Dec 21: Phase 3 (DefCtx + no mods, standalone)",
        d21["ge59_pct"],
        d21["fps_p50"],
        d21["duration_min"],
        d21["rows_active"],
    ))

    w, h = 1090, 120 + len(runs) * 34
    out = [svg_open(w, h, "Share of sampled 2-second buckets at or above 59 FPS across runs")]
    out.append(f'<text x="28" y="34" font-size="18" font-weight="700" fill="#0f172a">Figure 1 — Share of Sampled Buckets ≥ 59 FPS (Dec 14 – Dec 21, 2026)</text>')
    out.append(f'<text x="28" y="54" font-size="12" fill="#475569">Standardized active-gameplay filter (t ≥ 15 s, VRAM ≥ 900 MB where logged). Note: short runs and background storms skew heavily.</text>')

    x0, x1 = 365, 855
    plot_w = x1 - x0
    for pct in (0, 25, 50, 75, 100):
        xp = x0 + plot_w * pct / 100.0
        out.append(f'<line x1="{xp:.1f}" y1="74" x2="{xp:.1f}" y2="{78 + len(runs)*34}" stroke="#e2e8f0" stroke-width="1"/>')
        out.append(f'<text x="{xp:.1f}" y="{94 + len(runs)*34}" font-size="11" fill="#64748b" text-anchor="middle">{pct}%</text>')

    def bar_color(lbl):
        if "Dec 21" in lbl:
            return "#0f766e"
        if "Dec 20" in lbl:
            return "#f59e0b"
        if "Fast1Pass" in lbl or "Upscaler v1" in lbl:
            return "#2563eb"
        if "PC crash" in lbl or "0x7b314" in lbl:
            return "#dc2626"
        if "baseline" in lbl:
            return "#64748b"
        return "#475569"

    for i, (lbl, ge59, p50, mins, n) in enumerate(runs):
        y = 82 + i * 34
        bw = plot_w * ge59 / 100.0
        col = bar_color(lbl)
        out.append(f'<text x="{x0 - 12}" y="{y + 15}" font-size="11.5" fill="#1e293b" text-anchor="end">{esc(lbl)}</text>')
        out.append(f'<rect x="{x0}" y="{y + 2}" width="{plot_w}" height="18" rx="4" fill="#f1f5f9"/>')
        out.append(f'<rect x="{x0}" y="{y + 2}" width="{bw:.1f}" height="18" rx="4" fill="{col}"/>')
        out.append(f'<text x="{x1 + 10}" y="{y + 15}" font-size="11" font-family="{MONO}" fill="#0f172a">{ge59:4.1f}%  p50={p50:.1f}  ({mins:.0f}m)</text>')

    # Legend
    ly = h - 18
    legend = [
        ("#64748b", "Baseline / 720p"),
        ("#2563eb", "Upscaler v1 / v2"),
        ("#dc2626", "v2.1 crashed runs"),
        ("#f59e0b", "Phase 3 (BG storm)"),
        ("#0f766e", "Phase 3 (41.3m clean exit)"),
    ]
    lx = 28
    for col, name in legend:
        out.append(f'<rect x="{lx}" y="{ly - 9}" width="11" height="11" rx="2" fill="{col}"/>')
        out.append(f'<text x="{lx + 16}" y="{ly}" font-size="11" fill="#475569">{esc(name)}</text>')
        lx += 165

    out.append(svg_close())
    (FIG / "fig01-fps-progression.svg").write_text("".join(out), encoding="utf-8")

def make_fig02_vram_and_commit(summary):
    w, h = 980, 400
    out = [svg_open(w, h, "Peak VRAM vs dedicated ceiling and Dec 19 commit runaway spike")]
    out.append(f'<text x="28" y="34" font-size="18" font-weight="700" fill="#0f172a">Figure 2 — Memory Ceilings: MX550 VRAM Pressure &amp; the Dec 19 Commit Runaway</text>')
    out.append(f'<text x="28" y="54" font-size="12" fill="#475569">Left: Peak NVML VRAM vs 1,905 MB DXGI dedicated budget. Right: Actual Dec 19 16:48–16:50 runaway (+14,980 MB to 100.0% commit).</text>')

    # Left panel: Peak VRAM bars
    v_items = [
        ("720p PF (Dec 16)", 1996.0, "#64748b"),
        ("720p LOW (Dec 16)", 1982.0, "#64748b"),
        ("Exp A Vanilla", 2015.0, "#475569"),
        ("Exp B 540p Only", 1858.0, "#0ea5e9"),
        ("v1 960×600 FSR", 1775.0, "#2563eb"),
        ("v2 960×540 Fast", 1660.0, "#0f766e"),
        ("v2.1 53m (Dec 19)", 2015.0, "#dc2626"),
        ("P3 10m (Dec 20)", 2019.0, "#f59e0b"),
    ]
    lx0, lx1, ly0, ly1 = 155, 445, 92, 336
    out.append(f'<text x="28" y="84" font-size="13" font-weight="600" fill="#0f172a">A. Peak VRAM (MB)</text>')
    vmax = 2200.0
    for val in (0, 500, 1000, 1500, 2000):
        xp = lx0 + (lx1 - lx0) * val / vmax
        out.append(f'<line x1="{xp:.1f}" y1="{ly0}" x2="{xp:.1f}" y2="{ly1}" stroke="#e2e8f0"/>')
        out.append(f'<text x="{xp:.1f}" y="{ly1 + 16}" font-size="10.5" fill="#64748b" text-anchor="middle">{val}</text>')

    for i, (lbl, mb, col) in enumerate(v_items):
        yy = ly0 + 10 + i * 29
        bw = (lx1 - lx0) * mb / vmax
        out.append(f'<text x="{lx0 - 8}" y="{yy + 13}" font-size="11" fill="#1e293b" text-anchor="end">{esc(lbl)}</text>')
        out.append(f'<rect x="{lx0}" y="{yy}" width="{bw:.1f}" height="17" rx="3" fill="{col}"/>')
        out.append(f'<text x="{lx0 + bw + 5:.1f}" y="{yy + 13}" font-size="10.5" font-family="{MONO}" fill="#0f172a">{mb:.0f}</text>')

    # 1905 MB dedicated VRAM line
    xd = lx0 + (lx1 - lx0) * 1905.0 / vmax
    out.append(f'<line x1="{xd:.1f}" y1="{ly0 - 4}" x2="{xd:.1f}" y2="{ly1 + 2}" stroke="#dc2626" stroke-width="1.5" stroke-dasharray="4,3"/>')
    out.append(f'<text x="{xd:.1f}" y="{ly0 - 8}" font-size="10" fill="#dc2626" text-anchor="middle">1,905 MB DXGI ded.</text>')

    # Right panel: Dec 19 commit runaway curve
    rx0, rx1, ry0, ry1 = 545, 945, 92, 336
    out.append(f'<text x="500" y="84" font-size="13" font-weight="600" fill="#0f172a">B. Dec 19 Commit Runaway (MB)</text>')
    rows = list(csv.DictReader((DATA / "sanitized" / "dec19_commit_runaway_window.csv").open(encoding="utf-8")))
    # Use last 30 points (~1 min window)
    rows = rows[-28:]
    cmax = 35000.0
    for val in (0, 8000, 16000, 24000, 32000):
        yp = ry1 - (ry1 - ry0) * val / cmax
        out.append(f'<line x1="{rx0}" y1="{yp:.1f}" x2="{rx1}" y2="{yp:.1f}" stroke="#e2e8f0"/>')
        out.append(f'<text x="{rx0 - 8}" y="{yp + 4:.1f}" font-size="10.5" fill="#64748b" text-anchor="end">{val // 1000} GB</text>')

    def pts(col):
        res = []
        for idx, r in enumerate(rows):
            try:
                v = float(r[col])
            except Exception:
                continue
            xp = rx0 + (rx1 - rx0) * idx / max(1, len(rows) - 1)
            yp = ry1 - (ry1 - ry0) * min(cmax, v) / cmax
            res.append(f"{xp:.1f},{yp:.1f}")
        return " ".join(res)

    out.append(f'<polyline fill="none" stroke="#94a3b8" stroke-width="2" stroke-dasharray="5,3" points="{pts("commit_limit_mb")}"/>')
    out.append(f'<polyline fill="none" stroke="#dc2626" stroke-width="2.6" points="{pts("commit_used_mb")}"/>')
    out.append(f'<polyline fill="none" stroke="#2563eb" stroke-width="2" points="{pts("sekiro_rss_mb")}"/>')

    t_first = rows[0]["timestamp"].split()[-1]
    t_last = rows[-1]["timestamp"].split()[-1]
    out.append(f'<text x="{rx0}" y="{ry1 + 16}" font-size="10.5" font-family="{MONO}" fill="#64748b">{esc(t_first)}</text>')
    out.append(f'<text x="{rx1}" y="{ry1 + 16}" font-size="10.5" font-family="{MONO}" fill="#64748b" text-anchor="end">{esc(t_last)}</text>')
    # Callout at peak 32,452.7 MB
    out.append(f'<circle cx="{rx1}" cy="{ry1 - (ry1 - ry0) * 32452.7 / cmax:.1f}" r="4" fill="#dc2626"/>')
    out.append(f'<text x="{rx1 - 8}" y="{ry1 - (ry1 - ry0) * 32452.7 / cmax - 8:.1f}" font-size="10.5" font-weight="600" fill="#dc2626" text-anchor="end">32,452.7 MB (100%)</text>')

    # Right legend
    out.append(f'<line x1="545" y1="376" x2="565" y2="376" stroke="#dc2626" stroke-width="2.5"/><text x="571" y="380" font-size="11" fill="#475569">System Commit Used</text>')
    out.append(f'<line x1="700" y1="376" x2="720" y2="376" stroke="#94a3b8" stroke-width="2" stroke-dasharray="5,3"/><text x="726" y="380" font-size="11" fill="#475569">Commit Limit</text>')
    out.append(f'<line x1="815" y1="376" x2="835" y2="376" stroke="#2563eb" stroke-width="2"/><text x="841" y="380" font-size="11" fill="#475569">sekiro RSS</text>')

    out.append(f'<text x="28" y="380" font-size="10.5" fill="#64748b">Source: data/manifests/session_summary.json &amp; data/sanitized/dec19_commit_runaway_window.csv</text>')
    out.append(svg_close())
    (FIG / "fig02-vram-and-commit.svg").write_text("".join(out), encoding="utf-8")

def make_fig03_dec21_timeline():
    with open(DATA / "sanitized" / "dec21_perf_2s.csv", encoding="utf-8") as f:
        lines = [ln for ln in f if ln.strip() and not ln.startswith("#")]
    rows = list(csv.DictReader(lines))
    t_max = float(rows[-1]["qpc_rel_s"]) / 60.0

    w, h = 980, 440
    out = [svg_open(w, h, "Dec 21 41.3-minute Phase 3 live run: FPS and runtime pointer interceptions")]
    out.append(f'<text x="28" y="34" font-size="18" font-weight="700" fill="#0f172a">Figure 3 — Dec 21 Phase 3 Live Run (41.3 min, Standalone, No mods/)</text>')
    out.append(f'<text x="28" y="54" font-size="12" fill="#475569">1,231 buckets (PID 19160, launched 15 s after 1900.dmp). 67.6% ≥ 59 FPS | p50 = 59.94 FPS | upscale p50 = 0.029 ms | clean exit.</text>')

    x0, x1 = 70, 940
    # Top panel: FPS
    ty0, ty1 = 80, 232
    out.append(f'<text x="{x0}" y="74" font-size="12" font-weight="600" fill="#0f172a">Average FPS (2-second buckets)</text>')
    for fv in (0, 15, 30, 45, 60):
        yp = ty1 - (ty1 - ty0) * fv / 64.0
        out.append(f'<line x1="{x0}" y1="{yp:.1f}" x2="{x1}" y2="{yp:.1f}" stroke="#e2e8f0"/>')
        out.append(f'<text x="{x0 - 8}" y="{yp + 4:.1f}" font-size="10.5" fill="#64748b" text-anchor="end">{fv}</text>')

    # Highlight Context[Def] burst window (704.9s .. 926.0s)
    bx0 = x0 + (x1 - x0) * (704.9 / 60.0) / t_max
    bx1 = x0 + (x1 - x0) * (926.0 / 60.0) / t_max
    out.append(f'<rect x="{bx0:.1f}" y="{ty0}" width="{bx1 - bx0:.1f}" height="{ty1 - ty0}" fill="#fef3c7" opacity="0.7"/>')
    out.append(f'<text x="{(bx0 + bx1)/2:.1f}" y="{ty0 + 14}" font-size="9.5" fill="#92400e" text-anchor="middle">DefCtx burst</text>')

    fps_pts = []
    for r in rows:
        tm = float(r["qpc_rel_s"]) / 60.0
        fv = min(64.0, float(r["avg_fps"]))
        xp = x0 + (x1 - x0) * tm / t_max
        yp = ty1 - (ty1 - ty0) * fv / 64.0
        fps_pts.append(f"{xp:.1f},{yp:.1f}")
    out.append(f'<polyline fill="none" stroke="#0f766e" stroke-width="1.6" points="{" ".join(fps_pts)}"/>')

    # Bottom panel: cumulative setter_sanitized & ctx_blocked
    by0, by1 = 270, 386
    out.append(f'<text x="{x0}" y="262" font-size="12" font-weight="600" fill="#0f172a">Cumulative Invalid Pointer Interceptions (Zero VEH Fallbacks)</text>')
    smax = 110000.0
    for sv in (0, 25000, 50000, 75000, 100000):
        yp = by1 - (by1 - by0) * sv / smax
        out.append(f'<line x1="{x0}" y1="{yp:.1f}" x2="{x1}" y2="{yp:.1f}" stroke="#e2e8f0"/>')
        out.append(f'<text x="{x0 - 8}" y="{yp + 4:.1f}" font-size="10.5" fill="#64748b" text-anchor="end">{sv // 1000}k</text>')

    out.append(f'<rect x="{bx0:.1f}" y="{by0}" width="{bx1 - bx0:.1f}" height="{by1 - by0}" fill="#fef3c7" opacity="0.5"/>')

    san_pts, ctx_pts = [], []
    for r in rows:
        tm = float(r["qpc_rel_s"]) / 60.0
        xp = x0 + (x1 - x0) * tm / t_max
        ys = by1 - (by1 - by0) * min(smax, float(r["setter_sanitized"])) / smax
        yc = by1 - (by1 - by0) * min(smax, float(r["ctx_blocked"])) / smax
        san_pts.append(f"{xp:.1f},{ys:.1f}")
        ctx_pts.append(f"{xp:.1f},{yc:.1f}")
    out.append(f'<polyline fill="none" stroke="#2563eb" stroke-width="2.2" points="{" ".join(san_pts)}"/>')
    out.append(f'<polyline fill="none" stroke="#d97706" stroke-width="2.2" points="{" ".join(ctx_pts)}"/>')

    for m in range(0, 45, 5):
        if m <= t_max + 0.5:
            xp = x0 + (x1 - x0) * min(m, t_max) / t_max
            out.append(f'<text x="{xp:.1f}" y="{by1 + 17}" font-size="10.5" fill="#64748b" text-anchor="middle">{m}m</text>')

    out.append(f'<line x1="70" y1="422" x2="90" y2="422" stroke="#2563eb" stroke-width="2.4"/><text x="96" y="426" font-size="11" fill="#334155">setter[5] sanitized (102,325)</text>')
    out.append(f'<line x1="310" y1="422" x2="330" y2="422" stroke="#d97706" stroke-width="2.4"/><text x="336" y="426" font-size="11" fill="#334155">Context[Def] SRV blocked (11,382 × 0x7FF43821D73C)</text>')
    out.append(f'<text x="940" y="426" font-size="10.5" fill="#64748b" text-anchor="end">Note: daemon offline → no temp/VRAM/clock stream</text>')

    out.append(svg_close())
    (FIG / "fig03-dec21-frame-timeline.svg").write_text("".join(out), encoding="utf-8")

def make_fig04_architecture():
    w, h = 980, 410
    out = [svg_open(w, h, "Phase 3 MUXless Optimus D3D11 Architecture and Sidecar Telemetry Daemon")]
    out.append(f'<text x="28" y="34" font-size="18" font-weight="700" fill="#0f172a">Figure 4 — Phase 3 Architecture: Upscaler, Dual-Context Guards &amp; Sidecar Watchdog</text>')
    out.append(f'<text x="28" y="54" font-size="12" fill="#475569">Everything runs in user mode with zero OS registry, driver, service, or power-limit edits required for the DLL and daemon.</text>')

    def box(x, y, bw, bh, title, lines, fill="#f8fafc", stroke="#94a3b8", tcol="#0f172a"):
        s = [
            f'<rect x="{x}" y="{y}" width="{bw}" height="{bh}" rx="9" fill="{fill}" stroke="{stroke}" stroke-width="1.6"/>',
            f'<text x="{x + 12}" y="{y + 22}" font-size="12.5" font-weight="700" fill="{tcol}">{esc(title)}</text>',
        ]
        for i, ln in enumerate(lines):
            s.append(f'<text x="{x + 12}" y="{y + 42 + i*16}" font-size="10.8" font-family="{MONO}" fill="#334155">{esc(ln)}</text>')
        return "\n".join(s) + "\n"

    def arrow(x1, y1, x2, y2, col="#475569", dashed=False):
        da = ' stroke-dasharray="5,3"' if dashed else ""
        return (
            f'<line x1="{x1}" y1="{y1}" x2="{x2}" y2="{y2}" stroke="{col}" stroke-width="1.8"{da} marker-end="url(#ah)"/>\n'
        )

    out.append('<defs><marker id="ah" markerWidth="8" markerHeight="6" refX="7" refY="3" orient="auto"><polygon points="0 0, 8 3, 0 6" fill="#475569"/></marker></defs>\n')

    # Main render chain
    out.append(box(28, 86, 170, 96, "sekiro.exe (1.6.0.0)", [
        "960×540 render target",
        "Table patch @ 0x143b1d738",
        "mods/ stashed (off)",
        "No CreateFileW hook",
    ], fill="#eff6ff", stroke="#3b82f6", tcol="#1d4ed8"))

    out.append(box(228, 86, 210, 96, "dinput8.dll — Guards", [
        "7 CGView setter wrappers",
        "18 ImmCtx vtable hooks",
        "18 DefCtx vtable hooks",
        "TLS gTlsInInternalFsr",
    ], fill="#fefce8", stroke="#ca8a04", tcol="#854d0e"))

    out.append(box(468, 86, 220, 96, "d3d11.dll (10.0.26100)", [
        "MX550 2 GB (1,905 MB)",
        "Deferred command lists",
        "Caveat: valid outer ptr",
        "with NULL inner still faults",
    ], fill="#fef2f2", stroke="#dc2626", tcol="#991b1b"))

    out.append(box(718, 86, 234, 96, "Fast1Pass Upscaler v2", [
        "lowResRT: 1.98 MiB (0 HQ)",
        "0.013–0.029 ms median",
        "DXBC disk cache (38 KB)",
        "No D3DCompiler_47 resident",
    ], fill="#ecfdf5", stroke="#059669", tcol="#065f46"))

    # Display chain
    out.append(box(718, 222, 234, 78, "MUXless Scanout Path", [
        "SwapEffect=0 (no Flip/Tear)",
        "60 FPS QPC WaitableTimer",
        "Iris Xe / DWM -> 1920×1200",
    ], fill="#f1f5f9", stroke="#64748b"))

    # In-DLL Telemetry
    out.append(box(228, 222, 210, 102, "In-DLL Telemetry v2", [
        "BoundedRing (overwrite)",
        "RollingTail (18,000 cap)",
        "nth_element: 29.9 us",
        "sekiro_perf.csv (30 cols)",
        "sekiro_hitches.csv (4k cap)",
    ], fill="#f0f9ff", stroke="#0284c7", tcol="#0369a1"))

    # CrashFilter
    out.append(box(28, 222, 170, 102, "CrashFilter (Phase 3)", [
        "gCrashOwnerTid (single)",
        "Lock-free WriteFile",
        "Bypass CreateFileW hook",
        "RtlVirtualUnwind(ctx)",
        "Caveat: WER may preempt",
    ], fill="#fdf2f8", stroke="#db2777", tcol="#9d174d"))

    # Daemon sidecar
    out.append(box(468, 222, 220, 152, "Telemetry Daemon v2", [
        "CPU 11 / BelowNormal",
        "DXGI LUID + PDH (no Admin)",
        "NVML GPU T / W / Clk / VRAM",
        "Disk lat / Hard PF / Iris%",
        "Deadline-paced 2.0 s loop",
        "active_daemon.json UUID",
        "COMMIT GUARD: kill ≥12 GB",
    ], fill="#f5f3ff", stroke="#7c3aed", tcol="#5b21b6"))

    out.append(arrow(198, 134, 228, 134))
    out.append(arrow(438, 134, 468, 134))
    out.append(arrow(688, 134, 718, 134))
    out.append(arrow(835, 182, 835, 222))
    out.append(arrow(333, 182, 333, 222))
    out.append(arrow(438, 273, 468, 273, dashed=True))
    out.append(arrow(113, 182, 113, 222, dashed=True))

    out.append(f'<text x="28" y="388" font-size="11" fill="#475569">Solid arrows: frame/render data flow. Dashed arrows: out-of-band telemetry &amp; crash-path hooks. Phase 3 build SHA256: 9ABC5BA1…DD90FE (925,162 B).</text>')
    out.append(svg_close())
    (FIG / "fig04-architecture.svg").write_text("".join(out), encoding="utf-8")

def make_fig05_crash_taxonomy(manifest):
    dumps = manifest["dumps"]
    n_dumps = len(dumps)
    w, h = 1040, 128 + n_dumps * 40
    out = [svg_open(w, h, f"Taxonomy of all {n_dumps} sekiro.exe minidumps from Dec 14 to Dec 29")]
    out.append(f'<text x="28" y="34" font-size="18" font-weight="700" fill="#0f172a">Figure 5 — Cross-Dump Taxonomy: All {n_dumps} Windows Minidumps (Dec 14 – Dec 29, 2026)</text>')
    out.append(f'<text x="28" y="54" font-size="12" fill="#475569">Every dump is 50.8–51.7 MiB with RSP present and heap pages absent. Shape validation catches malformed pointers — not aligned garbage or null internal fields.</text>')

    cols = [(28, "Dump / Date"), (180, "Fault Site"), (335, "Fault VA"), (465, "Bad Register"), (635, "Outer Ptr?"), (745, "Context / Build")]
    out.append(f'<rect x="20" y="70" width="{w-40}" height="28" rx="4" fill="#f1f5f9"/>')
    for x, lbl in cols:
        out.append(f'<text x="{x}" y="89" font-size="11" font-weight="700" fill="#334155">{esc(lbl)}</text>')

    notes = {
        "sekiro.exe.10532.dmp": ("Bad shape (RCX=-1)", "setter[5], early DLL", "#fee2e2", "#991b1b"),
        "sekiro.exe.12616.dmp": ("Bad shape (RCX=-1)", "setter[5], early DLL", "#fee2e2", "#991b1b"),
        "sekiro.exe.15916.dmp": ("Bad shape (R8=0x2)", "DefCtx (unhooked), v1", "#fee2e2", "#991b1b"),
        "sekiro.exe.6392.dmp":  ("FLT_MAX bit pattern", "DefCtx (unhooked), v1", "#fee2e2", "#991b1b"),
        "sekiro.exe.14976.dmp": ("Bad ptr (0x38000000)", "DefCtx (unhooked), 96% commit", "#fee2e2", "#991b1b"),
        "sekiro.exe.388.dmp":   ("Inner NULL (RDX=0)", "DefCtx (unhooked), v2", "#fef3c7", "#92400e"),
        "sekiro.exe.6504.dmp":  ("Inner corrupt ptr", "DefCtx (unhooked), v2.1", "#fef3c7", "#92400e"),
        "sekiro.exe.1900.dmp":  ("Inner NULL (RDX=0)", "DefCtx HOOKED, no mods, P3", "#ede9fe", "#5b21b6"),
        "sekiro.exe.13008.dmp": ("Aligned bad ptr", "SRV[0] Loop1, no mods, P3", "#ede9fe", "#5b21b6"),
    }

    for i, d in enumerate(dumps):
        y = 104 + i * 40
        fn = d["file"]
        dt = d["capture_timestamp_local"][5:16].replace("T", " ")
        site = d["exception_address"]
        fva = d["fault_va"]
        regs = d["registers"]
        bad_reg = f"RCX={regs['rcx']}" if "1b5d7da" in site else (f"RDX={regs['rdx']}" if ("7b314" in site or "14c28b" in site) else f"R8={regs['r8']}")
        badge_txt, ctx_txt, bg, fg = notes.get(fn, ("Unknown", "", "#f1f5f9", "#334155"))
        if i % 2 == 1:
            out.append(f'<rect x="20" y="{y - 4}" width="{w-40}" height="38" fill="#f8fafc"/>')
        out.append(f'<text x="28" y="{y + 12}" font-size="11" font-weight="600" font-family="{MONO}" fill="#0f172a">{esc(fn)}</text>')
        out.append(f'<text x="28" y="{y + 26}" font-size="10" fill="#64748b">{esc(dt)}</text>')
        out.append(f'<text x="180" y="{y + 19}" font-size="10.8" font-family="{MONO}" fill="#1e293b">{esc(site)}</text>')
        out.append(f'<text x="335" y="{y + 19}" font-size="10.5" font-family="{MONO}" fill="#dc2626">{esc(fva)}</text>')
        out.append(f'<text x="465" y="{y + 19}" font-size="10" font-family="{MONO}" fill="#334155">{esc(bad_reg)}</text>')
        out.append(f'<rect x="626" y="{y + 4}" width="114" height="22" rx="11" fill="{bg}"/>')
        out.append(f'<text x="683" y="{y + 19}" font-size="9.0" font-weight="600" fill="{fg}" text-anchor="middle">{esc(badge_txt)}</text>')
        out.append(f'<text x="748" y="{y + 19}" font-size="10.5" fill="#334155">{esc(ctx_txt)}</text>')

    out.append(svg_close())
    (FIG / "fig05-crash-taxonomy.svg").write_text("".join(out), encoding="utf-8")

def main():
    summary = json.loads((DATA / "manifests" / "session_summary.json").read_text(encoding="utf-8"))
    manifest = json.loads((DATA / "manifests" / "crash_dumps_manifest.json").read_text(encoding="utf-8"))
    make_fig01_fps_progression(summary)
    make_fig02_vram_and_commit(summary)
    make_fig03_dec21_timeline()
    make_fig04_architecture()
    make_fig05_crash_taxonomy(manifest)
    print("FIGURES_GENERATED:")
    for p in sorted(FIG.glob("*.svg")):
        print(f"  {p.name} ({p.stat().st_size:,} B)")

if __name__ == "__main__":
    main()
