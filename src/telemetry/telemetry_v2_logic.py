"""Pure, deterministic Telemetry v2 logic (zero hardware/NVML/PDH side effects).

Documented statistical conventions:
- Percentile (p99_ms): Nearest-Rank Ceiling (Hyndman & Fan Type 1):
    idx = clamp(ceil(p * n) - 1, 0, n - 1) on ascending-sorted frame times (ms).
- 1% low FPS: 1000.0 / mean(slowest tail1 frames), tail1 = ceil(0.01 * n),
    VALID ONLY when tail1 >= 10 (i.e., n >= 901).
- 0.1% low FPS: 1000.0 / mean(slowest tail01 frames), tail01 = ceil(0.001 * n),
    VALID ONLY when tail01 >= 10 (i.e., n >= 9001).
"""
import csv
import json
import math
import pathlib
import statistics
import uuid
from typing import Dict, List, Optional, Tuple

SCHEMA_VERSION = 2
MIN_P99_SAMPLES = 30
MIN_TAIL_OBS = 10
FREEZE_THRESHOLD_MS = 1000.0
QPC_DISCONT_TOL_S = 2.0

PERF_V2_COLS = [
    'daemon_session_id', 'launch_id', 'seq_id', 'qpc_rel_s', 'qpc_discont_cnt', 'frames',
    'avg_fps', 'avg_ms', 'p99_ms', 'p99_valid',
    'one_pct_low_fps', 'low1_valid', 'point1_pct_low_fps', 'low01_valid', 'max_ms',
    'work_ms', 'upscale_ms', 'pace_wait_ms', 'present_ms', 'other_overhead_ms', 'hotkey_io_ms',
    'setter_sanitized', 'ctx_blocked', 'veh_l1', 'veh_l2', 'upscale_mode',
    'ring_overflow_cnt', 'tail_evicted_cnt', 'hitch_dropped_cnt', 'seq_overflow_cnt',
]

HITCH_V2_COLS = [
    'daemon_session_id', 'launch_id', 'frame_seq', 'qpc_rel_s', 'dt_ms', 'work_ms', 'upscale_ms',
    'pace_wait_ms', 'present_ms', 'other_overhead_ms', 'freeze_flag',
    'setter_sanitized', 'ctx_blocked', 'veh_l1', 'veh_l2', 'upscale_mode',
]

UPSCALE_MODE_NAMES = {'0': 'Fast1Pass', '1': 'FSR1_HQ_2Pass', '2': 'Off_Bilinear', '-1': 'Inactive'}


def generate_session_id() -> str:
    return str(uuid.uuid4())


def parse_meta_comment(line: str) -> Dict[str, str]:
    """Parse '# k=v;k=v' metadata lines emitted by TelemetryCore.h."""
    meta = {}
    s = line.strip()
    if not s.startswith('#'):
        return meta
    for part in s[1:].strip().split(';'):
        if '=' in part:
            k, v = part.split('=', 1)
            meta[k.strip()] = v.strip()
    return meta


def percentile_nearest_rank_ceil(sorted_asc: List[float], p: float) -> Optional[float]:
    if not sorted_asc:
        return None
    n = len(sorted_asc)
    rank = math.ceil(p * n)
    idx = 0 if rank <= 1 else min(n - 1, rank - 1)
    return sorted_asc[idx]


def compute_distribution_stats(samples_ms: List[float]) -> Dict[str, object]:
    if not samples_ms:
        return {
            'n': 0, 'avg_ms': None, 'avg_fps': None,
            'p99_ms': None, 'p99_valid': False,
            'one_pct_low_fps': None, 'low1_valid': False, 'low1_tail_obs': 0,
            'point1_pct_low_fps': None, 'low01_valid': False, 'low01_tail_obs': 0,
            'max_ms': None,
        }
    n = len(samples_ms)
    s = sorted(samples_ms)
    avg_ms = sum(s) / n
    p99 = percentile_nearest_rank_ceil(s, 0.99)
    tail1 = max(1, math.ceil(0.01 * n))
    low1 = None
    low1_valid = tail1 >= MIN_TAIL_OBS
    if low1_valid:
        tavg1 = sum(s[-tail1:]) / tail1
        low1 = round(1000.0 / tavg1, 2) if tavg1 > 1e-6 else 0.0

    tail01 = max(1, math.ceil(0.001 * n))
    low01 = None
    low01_valid = tail01 >= MIN_TAIL_OBS
    if low01_valid:
        tavg01 = sum(s[-tail01:]) / tail01
        low01 = round(1000.0 / tavg01, 2) if tavg01 > 1e-6 else 0.0

    return {
        'n': n,
        'avg_ms': round(avg_ms, 3),
        'avg_fps': round(1000.0 / avg_ms, 2) if avg_ms > 1e-6 else 0.0,
        'p99_ms': round(p99, 3) if p99 is not None else None,
        'p99_valid': n >= MIN_P99_SAMPLES,
        'one_pct_low_fps': low1,
        'low1_valid': low1_valid,
        'low1_tail_obs': tail1,
        'point1_pct_low_fps': low01,
        'low01_valid': low01_valid,
        'low01_tail_obs': tail01,
        'max_ms': round(s[-1], 3),
    }


def _to_float(val, default=None):
    if val in ('', None):
        return default
    try:
        v = float(val)
        return v if math.isfinite(v) else default
    except Exception:
        return default


def _to_int(val, default=0) -> int:
    fv = _to_float(val, None)
    return int(fv) if fv is not None else default


class PerfStreamReader:
    """Incremental byte-offset reader for sekiro_perf.csv (supports schema v2 28-col + legacy 14/7-col).

    - Never skips intermediate lines between daemon polls.
    - Buffers incomplete trailing lines until terminated by newline.
    - Tracks expected_session_id for session mismatch detection.
    - Tracks last_seq_id for duplicate suppression and missed-sequence gap accounting.
    """

    def __init__(self, expected_daemon_session_id: Optional[str] = None):
        self.expected_daemon_session_id = expected_daemon_session_id
        self.pos = 0
        self.partial = ''
        self.meta: Dict[str, str] = {}
        self.header: List[str] = []
        self.active_launch_id: Optional[str] = None
        self.seen_launch_ids = set()
        self.last_seq_id: int = 0
        self.missed_seqs_total: int = 0
        self.duplicate_seqs_total: int = 0
        self.session_mismatch_total: int = 0
        self.last_record: Optional[Dict[str, object]] = None

    def reset_for_rotation(self):
        self.pos = 0
        self.partial = ''
        self.meta = {}
        self.header = []
        self.active_launch_id = None
        self.last_seq_id = 0

    def read_new_records(self, path: pathlib.Path) -> Tuple[List[Dict[str, object]], Dict[str, object]]:
        p = pathlib.Path(path)
        events = {'rotated': False, 'session_mismatch': False, 'missed_seqs': 0, 'duplicates': 0}
        if not p.exists():
            return ([], events)

        sz = p.stat().st_size
        if sz < self.pos:
            self.reset_for_rotation()
            events['rotated'] = True
        if sz == self.pos:
            return ([], events)

        with open(p, 'rb') as fh:
            fh.seek(self.pos)
            raw = fh.read()
            self.pos = fh.tell()

        text = self.partial + raw.decode('utf-8', errors='replace')
        # Hold incomplete trailing line until '\n' arrives
        if not text.endswith('\n'):
            cut = text.rfind('\n')
            if cut == -1:
                self.partial = text
                return ([], events)
            self.partial = text[cut + 1:]
            text = text[:cut + 1]
        else:
            self.partial = ''

        out: List[Dict[str, object]] = []
        for ln in text.splitlines():
            s = ln.strip()
            if not s:
                continue
            if s.startswith('#'):
                self.meta.update(parse_meta_comment(s))
                continue
            if s.startswith('daemon_session_id,') or s.startswith('session_id,') or s.startswith('elapsed_s,'):
                self.header = [c.strip() for c in s.split(',')]
                continue
            parts = [c.strip() for c in s.split(',')]
            rec = self._parse_row(parts)
            if rec is None:
                continue
            dsid = str(rec.get('daemon_session_id', ''))
            lid = str(rec.get('launch_id', ''))
            if dsid and self.expected_daemon_session_id and dsid != self.expected_daemon_session_id:
                self.session_mismatch_total += 1
                events['session_mismatch'] = True
                rec['session_mismatch'] = 1
            else:
                rec['session_mismatch'] = 0

            seq = _to_int(rec.get('seq_id'), 0)
            if self.header and self.header[0] in ('daemon_session_id', 'session_id'):
                if self.active_launch_id and lid != self.active_launch_id:
                    self.last_seq_id = 0
                    events['rotated'] = True
                self.active_launch_id = lid
                if lid:
                    self.seen_launch_ids.add(lid)
                if seq > 0:
                    if seq <= self.last_seq_id:
                        self.duplicate_seqs_total += 1
                        events['duplicates'] += 1
                        rec['perf_is_new'] = 0
                        rec['perf_missed_seqs'] = 0
                    else:
                        missed = (seq - self.last_seq_id - 1) if self.last_seq_id > 0 else 0
                        if missed > 0:
                            self.missed_seqs_total += missed
                            events['missed_seqs'] += missed
                        self.last_seq_id = seq
                        rec['perf_is_new'] = 1
                        rec['perf_missed_seqs'] = missed
                else:
                    rec['perf_is_new'] = 1
                    rec['perf_missed_seqs'] = 0
            else:
                el = str(rec.get('qpc_rel_s', ''))
                is_new = 0 if (self.last_record and self.last_record.get('qpc_rel_s') == el) else 1
                if not is_new:
                    self.duplicate_seqs_total += 1
                    events['duplicates'] += 1
                rec['perf_is_new'] = is_new
                rec['perf_missed_seqs'] = 0

            self.last_record = rec
            out.append(rec)
        return (out, events)

    def _parse_row(self, parts: List[str]) -> Optional[Dict[str, object]]:
        if len(parts) == len(PERF_V2_COLS):
            d = dict(zip(PERF_V2_COLS, parts))
            d['upscale_mode_name'] = UPSCALE_MODE_NAMES.get(d['upscale_mode'], d['upscale_mode'])
            d['schema_version'] = 2
            return d
        if len(parts) == 14:
            return {
                'daemon_session_id': self.meta.get('daemon_session_id', 'legacy_v14'),
                'launch_id': self.meta.get('launch_id', 'legacy_v14'),
                'seq_id': '',
                'qpc_rel_s': parts[0],
                'qpc_discont_cnt': '0',
                'frames': parts[1],
                'avg_fps': parts[2],
                'avg_ms': parts[3],
                'p99_ms': parts[4],
                'p99_valid': '1' if _to_int(parts[1]) >= MIN_P99_SAMPLES else '0',
                'one_pct_low_fps': parts[5],
                'low1_valid': '0',
                'point1_pct_low_fps': '',
                'low01_valid': '0',
                'max_ms': parts[6],
                'work_ms': parts[7],
                'upscale_ms': parts[8],
                'pace_wait_ms': parts[9],
                'present_ms': parts[10],
                'other_overhead_ms': '',
                'hotkey_io_ms': '',
                'setter_sanitized': parts[11],
                'ctx_blocked': '0',
                'veh_l1': parts[12],
                'veh_l2': '0',
                'upscale_mode': parts[13],
                'upscale_mode_name': UPSCALE_MODE_NAMES.get(parts[13], parts[13]),
                'ring_overflow_cnt': '0',
                'tail_evicted_cnt': '0',
                'hitch_dropped_cnt': '0',
                'seq_overflow_cnt': '0',
                'schema_version': 14,
            }
        if len(parts) == 7:
            return {
                'daemon_session_id': self.meta.get('daemon_session_id', 'legacy_v7'),
                'launch_id': self.meta.get('launch_id', 'legacy_v7'),
                'seq_id': '',
                'qpc_rel_s': parts[0],
                'qpc_discont_cnt': '0',
                'frames': parts[1],
                'avg_fps': parts[2],
                'avg_ms': parts[3],
                'p99_ms': parts[4],
                'p99_valid': '1' if _to_int(parts[1]) >= MIN_P99_SAMPLES else '0',
                'one_pct_low_fps': parts[5],
                'low1_valid': '0',
                'point1_pct_low_fps': '',
                'low01_valid': '0',
                'max_ms': parts[6],
                'work_ms': '', 'upscale_ms': '', 'pace_wait_ms': '', 'present_ms': '',
                'other_overhead_ms': '', 'hotkey_io_ms': '',
                'setter_sanitized': '0', 'ctx_blocked': '0', 'veh_l1': '0', 'veh_l2': '0',
                'upscale_mode': '', 'upscale_mode_name': '',
                'ring_overflow_cnt': '0', 'tail_evicted_cnt': '0', 'hitch_dropped_cnt': '0', 'seq_overflow_cnt': '0',
                'schema_version': 7,
            }
        return None


class FixedWindowBgTracker:
    """Computes exact per-process CPU% over fixed windows (default 10.0s), independent of dip events."""

    def __init__(self, window_s: float = 10.0):
        self.window_s = window_s
        self.prev_ts: Optional[float] = None
        self.prev_cpu_s: Dict[int, float] = {}
        self.last_dt_s: float = 0.0
        self.last_top: List[Tuple[float, str]] = []  # [(cpu_pct, name), ...]

    def prime(self, now_ts: float, proc_cpu_totals: Dict[int, Tuple[str, float]]):
        self.prev_ts = now_ts
        self.prev_cpu_s = {pid: tot for pid, (_, tot) in proc_cpu_totals.items()}
        self.last_dt_s = 0.0
        self.last_top = []

    def maybe_update(self, now_ts: float, proc_cpu_totals: Dict[int, Tuple[str, float]], exclude_pids=()) -> bool:
        if self.prev_ts is None:
            self.prime(now_ts, proc_cpu_totals)
            return False
        dt = now_ts - self.prev_ts
        if dt < self.window_s:
            return False
        excl = set(exclude_pids)
        out = []
        for pid, (nm, tot) in proc_cpu_totals.items():
            if pid in excl or pid not in self.prev_cpu_s:
                continue
            d = tot - self.prev_cpu_s[pid]
            if d > 0.0:
                pct = round(100.0 * d / dt, 2)
                if pct >= 0.5:
                    out.append((pct, nm))
        self.prev_ts = now_ts
        self.prev_cpu_s = {pid: tot for pid, (_, tot) in proc_cpu_totals.items()}
        self.last_dt_s = round(dt, 2)
        self.last_top = sorted(out, reverse=True)[:3]
        return True

    def format_top(self) -> str:
        if not self.last_top:
            return ''
        pct, nm = self.last_top[0]
        return f'{nm}:{pct:.1f}%/{self.last_dt_s:.1f}s'


def check_forensics_freshness(
    forensics_path: Optional[pathlib.Path],
    session_start_epoch_s: Optional[float],
    expected_session_id: Optional[str] = None,
) -> Tuple[str, str]:
    """Return (status, text). Rejects stale crash_forensics files from prior sessions."""
    if not forensics_path or not pathlib.Path(forensics_path).exists():
        return ('none_for_session', '')
    fp = pathlib.Path(forensics_path)
    mtime = fp.stat().st_mtime
    if session_start_epoch_s is not None and mtime < session_start_epoch_s:
        return ('stale_ignored', '')
    txt = fp.read_text(encoding='utf-8', errors='replace').strip()
    if expected_session_id:
        if 'launch_id=' in txt:
            if f'launch_id={expected_session_id}' not in txt:
                return ('session_mismatch_ignored', '')
        elif 'session_id=' in txt:
            if f'session_id={expected_session_id}' not in txt:
                return ('session_mismatch_ignored', '')
    return ('matched_current_session', txt)


def write_active_daemon_json_atomic(path: pathlib.Path, daemon_session_id: str, daemon_pid: int, started_epoch_s: float):
    """Write active_daemon.json atomically via PID-scoped temp file + os.replace."""
    import os
    p = pathlib.Path(path)
    p.parent.mkdir(parents=True, exist_ok=True)
    tmp = p.with_name(f'{p.name}.{daemon_pid}.tmp')
    payload = {
        'daemon_session_id': daemon_session_id,
        'daemon_pid': int(daemon_pid),
        'daemon_started_epoch_s': int(started_epoch_s),
    }
    tmp.write_text(json.dumps(payload, indent=2) + '\n', encoding='utf-8')
    os.replace(tmp, p)


def generate_pid_scoped_reports(
    daemon_rows: List[Dict[str, object]],
    perf_rows: Optional[List[Dict[str, object]]] = None,
    hitch_rows: Optional[List[Dict[str, object]]] = None,
    forensics_path: Optional[pathlib.Path] = None,
    session_start_epoch_s: Optional[float] = None,
    expected_launch_id: Optional[str] = None,
    profile: str = 'gameplay',
) -> Dict[str, object]:
    """Produce structured reports keyed strictly by (launch_id, sekiro_pid) so OS PID reuse
    or multi-launch daemon runs NEVER merge separate gameplay sessions."""
    by_key: Dict[str, List[Dict[str, object]]] = {}
    for r in daemon_rows:
        pid = _to_int(r.get('sekiro_pid'), 0)
        if pid <= 0:
            continue
        is_new = _to_int(r.get('perf_is_new'), 1) if 'perf_is_new' in r and r['perf_is_new'] not in ('', None) else 1
        if is_new != 1:
            continue
        fps = _to_float(r.get('avg_fps'), 0.0) or 0.0
        if fps <= 0.0:
            continue
        if profile == 'gameplay':
            el = _to_float(r.get('perf_elapsed_s'), _to_float(r.get('qpc_rel_s'), 0.0)) or 0.0
            vram = _to_float(r.get('vram_used_mb'), None)
            if el < 15.0:
                continue
            if vram is not None and vram >= 0 and vram < 900.0:
                continue
        lid = str(r.get('launch_id') or r.get('session_id') or f'legacy_pid_{pid}')
        key = f'{lid}|pid={pid}'
        by_key.setdefault(key, []).append(r)

    forensics_status, forensics_txt = check_forensics_freshness(
        forensics_path, session_start_epoch_s, expected_launch_id
    )

    if not by_key:
        return {
            'schema_version': SCHEMA_VERSION,
            'profile': profile,
            'status': 'empty_session',
            'forensics_status': forensics_status,
            'launch_reports': {},
        }

    launch_reports = {}
    for key, rows in sorted(by_key.items()):
        lid, pid_part = key.split('|pid=', 1)
        fps_vals = [_to_float(r.get('avg_fps')) for r in rows if _to_float(r.get('avg_fps')) is not None]
        avg_ms_vals = [_to_float(r.get('avg_ms')) for r in rows if _to_float(r.get('avg_ms')) is not None]
        p99_vals = [_to_float(r.get('p99_ms')) for r in rows if _to_float(r.get('p99_ms')) is not None]
        low1_vals = [_to_float(r.get('one_pct_low_fps')) for r in rows if _to_float(r.get('one_pct_low_fps')) is not None and _to_int(r.get('low1_valid'), 1) == 1]
        low01_vals = [_to_float(r.get('point1_pct_low_fps')) for r in rows if _to_float(r.get('point1_pct_low_fps')) is not None and _to_int(r.get('low01_valid'), 1) == 1]
        maxms_vals = [_to_float(r.get('max_ms')) for r in rows if _to_float(r.get('max_ms')) is not None]
        vram_vals = [_to_float(r.get('vram_used_mb')) for r in rows if (_to_float(r.get('vram_used_mb')) or -1) >= 0]

        setter_san = max((_to_int(r.get('setter_sanitized', r.get('crashfix_sanitized', 0))) for r in rows), default=0)
        ctx_blk = max((_to_int(r.get('ctx_blocked', 0)) for r in rows), default=0)
        veh_l1 = max((_to_int(r.get('veh_l1', r.get('crashfix_veh', 0))) for r in rows), default=0)
        veh_l2 = max((_to_int(r.get('veh_l2', 0)) for r in rows), default=0)
        missed_seqs = sum(_to_int(r.get('perf_missed_seqs', 0)) for r in rows)
        ring_ov = max((_to_int(r.get('ring_overflow_cnt', 0)) for r in rows), default=0)
        tail_ev = max((_to_int(r.get('tail_evicted_cnt', 0)) for r in rows), default=0)
        hitch_drop = max((_to_int(r.get('hitch_dropped_cnt', 0)) for r in rows), default=0)
        seq_ov = max((_to_int(r.get('seq_overflow_cnt', 0)) for r in rows), default=0)
        qpc_discont = max((_to_int(r.get('qpc_discont_cnt', 0)) for r in rows), default=0)
        daemon_sids = sorted({str(r.get('daemon_session_id', '')) for r in rows if r.get('daemon_session_id')})

        h_for_launch = [
            h for h in (hitch_rows or [])
            if (str(h.get('launch_id') or h.get('session_id') or '') in ('', lid))
        ]
        freeze_cnt = sum(1 for h in h_for_launch if _to_int(h.get('freeze_flag'), 0) == 1 or (_to_float(h.get('dt_ms'), 0.0) or 0.0) >= FREEZE_THRESHOLD_MS)

        ge59 = sum(1 for v in fps_vals if v >= 59.0)
        ge55 = sum(1 for v in fps_vals if v >= 55.0)
        p99_med = round(statistics.median(p99_vals), 3) if p99_vals else None
        status = 'ok' if len(rows) >= 10 else 'short_session'

        launch_reports[key] = {
            'status': status,
            'launch_id': lid,
            'sekiro_pid': int(pid_part),
            'daemon_session_ids': daemon_sids,
            'active_unique_rows': len(rows),
            'fps': {
                'min': round(min(fps_vals), 2) if fps_vals else None,
                'p50': round(statistics.median(fps_vals), 2) if fps_vals else None,
                'mean': round(statistics.mean(fps_vals), 2) if fps_vals else None,
                'ge_59_pct': round(100.0 * ge59 / len(fps_vals), 1) if fps_vals else None,
                'ge_55_pct': round(100.0 * ge55 / len(fps_vals), 1) if fps_vals else None,
            },
            'avg_ms_mean': round(statistics.mean(avg_ms_vals), 3) if avg_ms_vals else None,
            'p99_ms_p50': p99_med,
            'one_pct_low_p50': round(statistics.median(low1_vals), 2) if low1_vals else None,
            'point1_pct_low_p50': round(statistics.median(low01_vals), 2) if low01_vals else None,
            'max_ms_max': round(max(maxms_vals), 3) if maxms_vals else None,
            'vram_max_mb': round(max(vram_vals), 1) if vram_vals else None,
            'counters': {
                'setter_sanitized': setter_san,
                'ctx_blocked': ctx_blk,
                'veh_l1': veh_l1,
                'veh_l2': veh_l2,
                'perf_missed_seqs': missed_seqs,
                'ring_overflow_cnt': ring_ov,
                'tail_evicted_cnt': tail_ev,
                'hitch_dropped_cnt': hitch_drop,
                'seq_overflow_cnt': seq_ov,
                'qpc_discont_cnt': qpc_discont,
                'hitch_count': len(h_for_launch),
                'freeze_count': freeze_cnt,
            },
            'forensics_status': forensics_status,
            'forensics_excerpt': forensics_txt[:1000] if forensics_txt else '',
        }

    return {
        'schema_version': SCHEMA_VERSION,
        'profile': profile,
        'status': 'ok',
        'forensics_status': forensics_status,
        'launch_reports': launch_reports,
    }
