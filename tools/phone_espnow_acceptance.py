"""Check the fixed ESP-NOW/SCO gates from one complete call's retained logs.

This does not certify acoustic quality, carrier calls, SD files or latency.
"""
import argparse
import hashlib
import json
from pathlib import Path
import re
from phone_packet_trace import text_hash

GATE_KEYS = ('audio', 'rate', 'generation', 'raw_frames', 'raw_bad', 'raw_drop',
             'layout_rejected', 'codec_errors', 'tx_errors', 'uptime_ms',
             'wifi_ready', 'wifi_association_paused', 'network_mode')


def checked_state(line):
    pattern = 'SCO_GATE ' + ' '.join(k + r'=\d+' for k in GATE_KEYS) + r' hash=\d+'
    if not re.fullmatch(pattern, line):
        raise ValueError('corrupt checked snapshot')
    payload, checksum = line.rsplit(' hash=', 1)
    if text_hash(payload) != int(checksum):
        raise ValueError('checked snapshot checksum mismatch')
    return {k: int(v) for k, v in re.findall(r'(\w+)=(\d+)', payload)}


def assess(gateway, s3, minimum_seconds=60, require_checked=False):
    errors = []
    states = []
    invalid = 0
    checked = any(r['line'].startswith('SCO_GATE ') for r in gateway)
    if require_checked and not checked:
        errors.append('checked_status_missing')
    legacy_invalid = 0
    if any(r['line'].startswith('SCO_GATE_ERROR') for r in gateway):
        errors.append('checked_status_format_failed')
    for row in gateway:
        if checked and row['line'].startswith('SCO_GATE '):
            try:
                states.append((row['time'], checked_state(row['line'])))
            except (ValueError, TypeError):
                invalid += 1
        if row['line'].startswith('STATUS '):
            try:
                state = json.loads(row['line'][7:])
                if not checked:
                    states.append((row['time'], state))
            except (ValueError, TypeError):
                legacy_invalid += 1
                if not checked:
                    invalid += 1
    if invalid:
        errors.append('corrupt_status_evidence')
    active = [(t, s) for t, s in states if s['audio'] in (2, 3)]
    report = dict(scope=__doc__, result='FAIL', errors=errors, invalid_status_lines=invalid,
                  active_status_samples=len(active), minimum_seconds=minimum_seconds,
                  status_source='checked_sco_snapshot' if checked else 'legacy_status_json',
                  supplemental_legacy_invalid_lines=legacy_invalid,
                  checked_status_required=require_checked)
    if not active:
        errors.append('no_active_sco_evidence')
        return report
    first_active, last_active = active[0][0], active[-1][0]
    generations = {s.get('generation') for _, s in active}
    if None in generations or len(generations) != 1:
        errors.append('missing_or_changed_sco_generation')
    if any(first_active < t < last_active and s['audio'] not in (2, 3)
           for t, s in states):
        errors.append('multiple_calls_or_sco_gap_in_interval')
    before = [(t, s) for t, s in states if t < first_active and s['audio'] == 0]
    after = [(t, s) for t, s in states if t > last_active and s['audio'] == 0]
    if not before or not after:
        errors.append('missing_same_call_idle_counter_endpoints')
        return report
    first, last = before[-1][1], after[0][1]
    keys = ('raw_frames', 'raw_bad', 'raw_drop', 'layout_rejected', 'codec_errors', 'tx_errors')
    delta = {key: last[key] - first[key] for key in keys}
    report['counter_delta'] = delta
    if last['uptime_ms'] <= first['uptime_ms'] or any(v < 0 for v in delta.values()):
        errors.append('counter_reset_or_reboot')
    frames, bad = delta['raw_frames'], delta['raw_bad']
    report['sco_raw_bad_percent'] = 100 * bad / frames if frames > 0 else None
    if frames <= 0 or bad < 0 or bad * 100 >= frames:
        errors.append('sco_bad_frames_not_strictly_below_one_percent')
    for key in keys[2:]:
        if delta[key]:
            errors.append(key)
    elapsed = last_active - first_active
    report['observed_active_span_seconds'] = elapsed
    if elapsed < max(0, minimum_seconds - 10):
        errors.append('insufficient_active_duration')
    if any(s['rate'] != 16000 or s['audio'] != 3 for _, s in active):
        errors.append('actual_16khz_msbc_not_continuous')
    if any(s['wifi_ready'] or not s.get('wifi_association_paused') for _, s in active):
        errors.append('gateway_associated_during_call')
    if any(not s['network_mode'] for _, s in active):
        errors.append('media_authority_not_ready')
    for (ta, a), (tb, b) in zip(active, active[1:]):
        if tb < ta or tb - ta > 10:
            errors.append('active_status_gap')
        if b['raw_frames'] <= a['raw_frames'] or b['raw_bad'] < a['raw_bad']:
            errors.append('active_counter_stall_or_reset')
    for role, rows in (('gateway', gateway), ('s3', s3)):
        if not any('ESPNOW_CONTROL heartbeat ' in row['line'] for row in rows):
            errors.append(role + '_espnow_heartbeat_missing')
        for row in rows:
            if any(token in row['line'] for token in ('ESPNOW_CONTROL stale;',
                   'authenticated control ready', 'Guru Meditation', 'CORRUPT HEAP',
                   'HMAC_FAILURE', 'send callback delayed;')):
                errors.append(role + '_control_or_runtime_failure')
                break
    report['errors'] = sorted(set(errors))
    report['result'] = 'ESP_NOW_SCO_GATE_PASS' if not errors else 'FAIL'
    return report


def load(path, start, end):
    rows = [json.loads(line) for line in path.read_text(encoding='utf8').splitlines()]
    return [r for r in rows if start <= r['time'] <= end]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--gateway-log', required=True, type=Path)
    parser.add_argument('--s3-log', required=True, type=Path)
    parser.add_argument('--start', required=True, type=float)
    parser.add_argument('--end', required=True, type=float)
    parser.add_argument('--minimum-seconds', type=float, default=60)
    parser.add_argument('--require-checked', action='store_true',
                        help='Reject legacy-only evidence for firmware with SCO_GATE snapshots')
    parser.add_argument('--output', required=True, type=Path)
    args = parser.parse_args()
    if args.end <= args.start or args.minimum_seconds < 10:
        parser.error('requires a complete call interval and at least 10 seconds')
    report = assess(load(args.gateway_log, args.start, args.end),
                    load(args.s3_log, args.start, args.end), args.minimum_seconds,
                    require_checked=args.require_checked)
    report['inputs'] = {str(p): hashlib.sha256(p.read_bytes()).hexdigest()
                        for p in (args.gateway_log, args.s3_log)}
    report['interval'] = dict(start=args.start, end=args.end)
    with args.output.open('x', encoding='utf8') as f:
        json.dump(report, f, ensure_ascii=False, indent=2)
    print(json.dumps(report, ensure_ascii=False, indent=2))
    return report['result'] == 'FAIL'


if __name__ == '__main__':
    raise SystemExit(main())
