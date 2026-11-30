"""Summarize same-call forwarding counters without equating SCO and ESP-NOW loss."""
import argparse
import json
from pathlib import Path
import re


def fields(line):
    return {k: int(v) for k, v in re.findall(r'(\w+)=(\d+)', line)}


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--result', type=Path, required=True)
    p.add_argument('--latency', type=Path, required=True)
    p.add_argument('--output', type=Path, required=True)
    args = p.parse_args()
    run = json.loads(args.result.read_text(encoding='utf8'))
    latency = json.loads(args.latency.read_text(encoding='utf8'))
    rows = run['gateway_serial']
    status = [json.loads(r['line'][7:]) for r in rows if r['line'].startswith('STATUS ')]
    if not status or status[0]['audio'] != 0 or status[-1]['audio'] != 0:
        raise ValueError('requires same-call idle counter endpoints')
    first, last = status[0], status[-1]
    if last['uptime_ms'] < first['uptime_ms']:
        raise ValueError('gateway rebooted during call')
    counters = ('raw_frames', 'raw_bad', 'raw_drop', 'codec_errors', 'layout_rejected',
                'hfp_tx_packets', 'tx_errors', 'udp_tx_packets', 'udp_tx_errors',
                'jitter_overrun_events', 'jitter_discarded_packets', 'jitter_skipped_samples')
    delta = {key: last[key]-first[key] for key in counters}
    if any(value < 0 for value in delta.values()):
        raise ValueError('counter reset during call')
    drained, cancelled = {}, {}
    for row in rows:
        if 'gateway: REPLY_STREAM ' not in row['line']:
            continue
        data = fields(row['line'])
        if data['state'] & 32:
            drained[data['token']] = data
        if data['state'] & 8 and not data['state'] & 32:
            cancelled[data['token']] = data
    radio = []
    for row in rows:
        if row['line'].startswith('ESPNOW_MEDIA '):
            radio.append(dict(time=row['time'], **json.loads(row['line'][13:])))
    waits = [next(m['wait_ms'] for m in turn['measurements'] if m['threshold'] == 100)
             for turn in latency['turns']]
    ordered = sorted(waits)
    index = max(0, (95*len(ordered)+99)//100-1)
    faults = [r for r in run['serial']+rows if any(s in r['line'] for s in (
        'Guru Meditation', 'assert failed', 'CORRUPT HEAP', 'PHONE_AI failure=',
        'CODEC_GUARD failed', 'allocate_dma_buf: not enough mem'))]
    report = dict(scope=__doc__, result=run['result'], phone_turns=len(waits),
        phone_wait_rms100_ms=dict(mean=sum(waits)/len(waits), minimum=min(waits),
            maximum=max(waits), p95_nearest_rank=ordered[index]),
        s3_mean_ms=latency['s3_comparison']['mean_ms'],
        sco_counter_delta=delta,
        sco_raw_bad_percent=100*delta['raw_bad']/delta['raw_frames'],
        drained_replies=list(drained.values()), cancelled_replies=list(cancelled.values()),
        gateway_underruns=sum(r['underruns'] for r in drained.values()),
        cancelled_played_samples=sum(r['played'] for r in cancelled.values()),
        negotiated_rates=sorted({s['rate'] for s in status if s['audio'] in (2, 3)}),
        gateway_internal_minimum_observed=min(s['internal_free'] for s in status),
        gateway_internal_largest_minimum_observed=min(s['internal_largest'] for s in status),
        espnow_snapshots=radio, faults=faults,
        acoustic_acceptance=run['acoustic_acceptance'], carrier_call=run['carrier_call'])
    with args.output.open('x', encoding='utf8') as stream:
        json.dump(report, stream, ensure_ascii=False, indent=2)
    print(json.dumps({k:v for k,v in report.items() if k not in (
        'drained_replies', 'cancelled_replies', 'espnow_snapshots')}, ensure_ascii=False, indent=2))


if __name__ == '__main__':
    main()
