import json
import os
import pathlib
import sys
import tempfile
import time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent / 'src' / 'telemetry'))
import telemetry_v2_logic as t2

passed = 0
failed = 0

def check(cond, name):
    global passed, failed
    if cond:
        print(f'PASS: {name}')
        passed += 1
    else:
        print(f'FAIL: {name}')
        failed += 1

with tempfile.TemporaryDirectory() as td:
    tmp = pathlib.Path(td)

    # T1: Small-bucket p99 & tail-count threshold
    s1 = t2.compute_distribution_stats([16.67] * 13 + [1966.47])
    check(s1['p99_ms'] == 1966.47 and s1['p99_valid'] is False and s1['low1_valid'] is False and s1['low01_valid'] is False,
          'T1: n=14 p99=1966.47 nearest-rank ceil; 1% and 0.1% lows invalid (<10 tail obs)')

    # T2: 1% low valid iff tail1 >= 10 (n>=901); 0.1% low valid iff tail01 >= 10 (n>=9001)
    s900 = t2.compute_distribution_stats([16.67] * 891 + [40.0] * 9)
    s1000 = t2.compute_distribution_stats([16.67] * 990 + [40.0] * 10)
    s9000 = t2.compute_distribution_stats([16.67] * 8991 + [100.0] * 9)
    s10000 = t2.compute_distribution_stats([16.67] * 9990 + [100.0] * 10)
    check(not s900['low1_valid'] and s1000['low1_valid'] and s1000['one_pct_low_fps'] == 25.0,
          'T2a: 1% low requires >=10 tail obs (n=900 invalid, n=1000 -> 25.00 FPS)')
    check(not s9000['low01_valid'] and s10000['low01_valid'] and s10000['point1_pct_low_fps'] == 10.0,
          'T2b: 0.1% low requires >=10 tail obs (n=9000 invalid, n=10000 -> 10.00 FPS)')

    # T3 + T9: 30-col incremental collection, duplicate suppression, missed-seq gap, partial-line buffering & daemon mismatch
    check(len(t2.PERF_V2_COLS) == 30 and len(t2.HITCH_V2_COLS) == 16,
          'Schema check: PERF_V2_COLS=30, HITCH_V2_COLS=16')
    perf_p = tmp / 'sekiro_perf.csv'
    hdr = ','.join(t2.PERF_V2_COLS)
    def mk_row(dsid, lid, seq, qpc_s, frames=120, fps=60.0, p99=17.5, set_san=0, ctx_blk=0, veh1=0, veh2=0, ring_ov=0, tail_ev=0, h_drop=0, seq_ov=0):
        return f'{dsid},{lid},{seq},{qpc_s},0,{frames},{fps},16.67,{p99},1,,0,,0,18.2,16.5,0.02,0.0,0.08,0.07,0.0,{set_san},{ctx_blk},{veh1},{veh2},0,{ring_ov},{tail_ev},{h_drop},{seq_ov}'

    perf_p.write_text(
        f'# schema=2;daemon_session_id=daemon-good-0001;launch_id=launch-A-0001;qpc_freq=10000000\n{hdr}\n'
        + mk_row('daemon-good-0001', 'launch-A-0001', 1, 2.0) + '\n'
        + mk_row('daemon-good-0001', 'launch-A-0001', 2, 4.0) + '\n'
        + mk_row('daemon-good-0001', 'launch-A-0001', 3, 6.0)[:30],  # partial trailing line
        encoding='utf-8'
    )
    rdr = t2.PerfStreamReader(expected_daemon_session_id='daemon-good-0001')
    recs1, ev1 = rdr.read_new_records(perf_p)
    check(len(recs1) == 2 and recs1[0]['seq_id'] == '1' and recs1[1]['seq_id'] == '2' and not ev1['session_mismatch'],
          'T3a: Incremental reader emits seq 1 & 2 and holds incomplete trailing line 3')

    with open(perf_p, 'a', encoding='utf-8') as fh:
        fh.write(mk_row('daemon-good-0001', 'launch-A-0001', 3, 6.0)[30:] + '\n')
        fh.write(mk_row('daemon-good-0001', 'launch-A-0001', 2, 4.0) + '\n')
        fh.write(mk_row('daemon-good-0001', 'launch-A-0001', 5, 10.0) + '\n')
        fh.write(mk_row('daemon-OTHER-9999', 'launch-X-9999', 1, 2.0) + '\n')
    recs2, ev2 = rdr.read_new_records(perf_p)
    check(len(recs2) == 4 and recs2[0]['seq_id'] == '3' and recs2[1]['perf_is_new'] == 0 and recs2[2]['perf_missed_seqs'] == 1,
          'T3b: Partial line completed; duplicate seq=2 flagged perf_is_new=0; gap seq=3->5 logs missed=1')
    check(ev2['session_mismatch'] is True and recs2[3]['session_mismatch'] == 1,
          'T9: Daemon session ID mismatch detected and flagged explicitly')

    # T4: Atomic sanitization/ctx_blocked/veh_l1/veh_l2 + tail_evicted_cnt preserved uncapped
    d_rows_t4 = [
        {'sekiro_pid': 100, 'perf_is_new': 1, 'perf_elapsed_s': 20.0, 'vram_used_mb': 1200, 'avg_fps': 59.5, 'avg_ms': 16.8,
         'p99_ms': 18.0, 'setter_sanitized': 150, 'ctx_blocked': 40, 'veh_l1': 3, 'veh_l2': 7,
         'tail_evicted_cnt': 90000, 'daemon_session_id': 'daemon-t4', 'launch_id': 'launch-t4'}
    ]
    r4 = t2.generate_pid_scoped_reports(d_rows_t4, profile='gameplay')
    c4 = r4['launch_reports']['launch-t4|pid=100']['counters']
    check(c4['setter_sanitized'] == 150 and c4['ctx_blocked'] == 40 and c4['veh_l1'] == 3 and c4['veh_l2'] == 7 and c4['tail_evicted_cnt'] == 90000,
          'T4: Uncapped atomic setter_sanitized/ctx_blocked/veh_l1/veh_l2/tail_evicted_cnt preserved')

    # T5: Fixed-window background accounting (independent of dip events)
    bg = t2.FixedWindowBgTracker(window_s=10.0)
    bg.prime(0.0, {10: ('brave.exe', 100.0)})
    updated_5m = bg.maybe_update(300.0, {10: ('brave.exe', 105.0)})
    updated_dip = bg.maybe_update(310.0, {10: ('brave.exe', 105.0)})
    check(updated_5m and updated_dip and bg.last_top == [] and bg.format_top() == '',
          'T5: Fixed-window BG tracker resets on 10s window so prior quiet CPU never bleeds into dip')

    # T6: Long freeze (>5s) and explicit hitch_dropped_cnt / ring_overflow_cnt / tail_evicted_cnt / seq_overflow_cnt
    d_rows_t6 = [
        {'sekiro_pid': 200, 'perf_is_new': 1, 'perf_elapsed_s': 30.0, 'vram_used_mb': 1300, 'avg_fps': 12.0,
         'avg_ms': 83.3, 'p99_ms': 8200.0, 'max_ms': 8200.0, 'hitch_dropped_cnt': 50,
         'ring_overflow_cnt': 3, 'tail_evicted_cnt': 1200, 'seq_overflow_cnt': 1,
         'daemon_session_id': 'daemon-t6', 'launch_id': 'launch-t6'}
    ]
    h_rows_t6 = [{'daemon_session_id': 'daemon-t6', 'launch_id': 'launch-t6', 'dt_ms': 8200.0, 'freeze_flag': 1}]
    r6 = t2.generate_pid_scoped_reports(d_rows_t6, hitch_rows=h_rows_t6, profile='gameplay')
    c6 = r6['launch_reports']['launch-t6|pid=200']['counters']
    check(r6['launch_reports']['launch-t6|pid=200']['max_ms_max'] == 8200.0 and c6['freeze_count'] == 1
          and c6['hitch_dropped_cnt'] == 50 and c6['ring_overflow_cnt'] == 3 and c6['tail_evicted_cnt'] == 1200
          and c6['seq_overflow_cnt'] == 1,
          'T6: 8200ms long freeze and explicit hitch/ring/tail/seq overflow counts preserved')

    # T7: Stale crash forensics rejected
    stale_f = tmp / 'last_crash_forensics.log'
    stale_f.write_text('launch_id=old-launch\n[CRASH] old\n', encoding='utf-8')
    old_t = time.time() - 3600
    os.utime(stale_f, (old_t, old_t))
    fst, ftx = t2.check_forensics_freshness(stale_f, time.time() - 60, 'new-launch')
    check(fst == 'stale_ignored' and ftx == '', 'T7: Stale forensics file rejected by mtime < session_start')

    # T7b: Launch ID mismatch forensics rejected even when mtime is fresh
    fresh_mismatch = tmp / 'mismatch_forensics.log'
    fresh_mismatch.write_text('launch_id=other-launch\n[CRASH] other\n', encoding='utf-8')
    fst2, ftx2 = t2.check_forensics_freshness(fresh_mismatch, time.time() - 60, 'new-launch')
    check(fst2 == 'session_mismatch_ignored' and ftx2 == '', 'T7b: Fresh forensics with wrong launch_id rejected')

    # T7c: Matching launch_id forensics accepted
    fresh_ok = tmp / 'match_forensics.log'
    fresh_ok.write_text('launch_id=new-launch\n[CRASH] matched\n', encoding='utf-8')
    fst3, ftx3 = t2.check_forensics_freshness(fresh_ok, time.time() - 60, 'new-launch')
    check(fst3 == 'matched_current_session' and 'matched' in ftx3, 'T7c: Fresh forensics matching launch_id accepted')

    # T8: Multi-PID split & duplicate suppression in report
    d_rows_t8 = [
        {'sekiro_pid': 111, 'perf_is_new': 1, 'perf_elapsed_s': 20.0, 'vram_used_mb': 1100, 'avg_fps': 60.0, 'daemon_session_id': 'd1', 'launch_id': 'lA'},
        {'sekiro_pid': 111, 'perf_is_new': 0, 'perf_elapsed_s': 20.0, 'vram_used_mb': 1100, 'avg_fps': 10.0, 'daemon_session_id': 'd1', 'launch_id': 'lA'},
        {'sekiro_pid': 222, 'perf_is_new': 1, 'perf_elapsed_s': 25.0, 'vram_used_mb': 1200, 'avg_fps': 45.0, 'daemon_session_id': 'd1', 'launch_id': 'lB'},
    ]
    r8 = t2.generate_pid_scoped_reports(d_rows_t8, profile='gameplay')
    check(set(r8['launch_reports'].keys()) == {'lA|pid=111', 'lB|pid=222'}
          and r8['launch_reports']['lA|pid=111']['active_unique_rows'] == 1
          and r8['launch_reports']['lA|pid=111']['fps']['mean'] == 60.0
          and r8['launch_reports']['lB|pid=222']['fps']['mean'] == 45.0,
          'T8: Multi-PID report splits launches cleanly and excludes duplicate perf_is_new=0')

    # T10: Empty-session and short-session reporting
    r_empty = t2.generate_pid_scoped_reports([], profile='gameplay')
    r_short = t2.generate_pid_scoped_reports(
        [{'sekiro_pid': 333, 'perf_is_new': 1, 'perf_elapsed_s': 5.0, 'vram_used_mb': 400, 'avg_fps': 50.0, 'launch_id': 'lShort'}],
        profile='all_active'
    )
    check(r_empty['status'] == 'empty_session' and r_short['launch_reports']['lShort|pid=333']['status'] == 'short_session',
          'T10: Empty-session returns empty_session; 1-row all_active session returns short_session')

    # T11: Legacy 14-col backward compatibility (read-only)
    leg_p = tmp / 'legacy14.csv'
    leg_p.write_text(
        'elapsed_s,frames,avg_fps,avg_ms,p99_ms,one_pct_low_fps,max_ms,work_ms,upscale_ms,pace_wait_ms,present_ms,sanitize_cnt,veh_cnt,upscale_mode\n'
        '20.00,120,60.01,16.664,17.332,57.70,17.616,16.562,0.019,0.000,0.081,3,1,0\n',
        encoding='utf-8'
    )
    lr = t2.PerfStreamReader()
    lrecs, _ = lr.read_new_records(leg_p)
    check(len(lrecs) == 1 and lrecs[0]['setter_sanitized'] == '3' and lrecs[0]['veh_l1'] == '1' and lrecs[0]['upscale_mode_name'] == 'Fast1Pass',
          'T11: Legacy 14-col CSV parsed without losing sanitize_cnt/veh_cnt')

    # T12: Multi-launch under 1 daemon with SAME reused OS PID (4242) -> 2 separate launch_reports entries
    d_rows_t12 = [
        {'sekiro_pid': 4242, 'perf_is_new': 1, 'perf_elapsed_s': 20.0, 'vram_used_mb': 1200, 'avg_fps': 59.0, 'daemon_session_id': 'd-shared-01', 'launch_id': 'launch-001'},
        {'sekiro_pid': 4242, 'perf_is_new': 1, 'perf_elapsed_s': 22.0, 'vram_used_mb': 1250, 'avg_fps': 60.0, 'daemon_session_id': 'd-shared-01', 'launch_id': 'launch-001'},
        {'sekiro_pid': 4242, 'perf_is_new': 1, 'perf_elapsed_s': 20.0, 'vram_used_mb': 1400, 'avg_fps': 42.0, 'daemon_session_id': 'd-shared-01', 'launch_id': 'launch-002'},
    ]
    r12 = t2.generate_pid_scoped_reports(d_rows_t12, profile='gameplay')
    check(set(r12['launch_reports'].keys()) == {'launch-001|pid=4242', 'launch-002|pid=4242'}
          and r12['launch_reports']['launch-001|pid=4242']['fps']['mean'] == 59.5
          and r12['launch_reports']['launch-002|pid=4242']['fps']['mean'] == 42.0,
          'T12: Multi-launch with reused PID=4242 stays strictly separated in launch_reports (zero merging)')

    # T13: Atomic active_daemon.json write leaves valid JSON and no stray .tmp file
    ad_p = tmp / 'telemetry_logs' / 'active_daemon.json'
    t2.write_active_daemon_json_atomic(ad_p, 'daemon-atomic-001', 9876, 1700005555.9)
    parsed = json.loads(ad_p.read_text(encoding='utf-8'))
    leftovers = list(ad_p.parent.glob('*.tmp'))
    check(parsed['daemon_session_id'] == 'daemon-atomic-001' and parsed['daemon_pid'] == 9876
          and parsed['daemon_started_epoch_s'] == 1700005555 and len(leftovers) == 0,
          'T13: write_active_daemon_json_atomic produces valid JSON and leaves zero .tmp files')

    # T14: PerfStreamReader resets seq_id cleanly on launch_id switch under same daemon
    ml_p = tmp / 'multi_launch_perf.csv'
    ml_p.write_text(
        f'{hdr}\n'
        + mk_row('d-shared-01', 'launch-001', 1, 2.0) + '\n'
        + mk_row('d-shared-01', 'launch-001', 2, 4.0) + '\n'
        + mk_row('d-shared-01', 'launch-002', 1, 2.0) + '\n'
        + mk_row('d-shared-01', 'launch-002', 2, 4.0) + '\n',
        encoding='utf-8'
    )
    mr = t2.PerfStreamReader(expected_daemon_session_id='d-shared-01')
    mrecs, mev = mr.read_new_records(ml_p)
    check(len(mrecs) == 4 and all(r['perf_is_new'] == 1 for r in mrecs)
          and mr.duplicate_seqs_total == 0 and not mev['session_mismatch']
          and mr.seen_launch_ids == {'launch-001', 'launch-002'},
          'T14: PerfStreamReader resets seq_id on launch_id switch without false duplicate suppression')

print(f'\nPY_TELEMETRY_SUMMARY: PASS={passed} FAIL={failed}')
sys.exit(0 if failed == 0 else 1)
