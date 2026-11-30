"""Compare complete committed reply offers with same-call phone PCM.

The original version-2 assistant WAV remains intact, including cancelled offers.
Ranges must come from same-call gateway BEGIN/DRAINED/CANCELLED evidence. This
checks digital waveform continuity, not acoustic routing or carrier acceptance.
"""
import argparse
import hashlib
import json
from pathlib import Path
import numpy as np
from phone_ai_playout_analyze import read, compare


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--record', type=Path, required=True)
    p.add_argument('--phone', type=Path, required=True)
    p.add_argument('--latency', type=Path, required=True)
    p.add_argument('--range', action='append', required=True, dest='ranges')
    p.add_argument('--cancelled', action='append', default=[])
    p.add_argument('--output', type=Path, required=True)
    args = p.parse_args()
    meta = json.loads((args.record/'meta.json').read_text(encoding='utf8'))
    if meta.get('audio_tap_version') != 2 or meta['assistant_gap_samples'] or meta['dropped_frames']:
        raise ValueError('requires version-2 contiguous offer tap with no SD drops')
    latency = json.loads(args.latency.read_text(encoding='utf8'))
    if len(latency['turns']) != len(args.ranges):
        raise ValueError('one committed range required for each phone stimulus')
    source_path = args.record/'assistant.wav'
    source = read(source_path)
    # MediaClock anchors the first offered sequence at a rounded 20 ms boundary.
    origin_ms = meta['assistant_first_media_ms']//20*20
    report = dict(scope=__doc__, original=str(source_path.resolve()),
                  original_sha256=hashlib.sha256(source_path.read_bytes()).hexdigest(),
                  source_origin_ms=origin_ms, cancelled_offers=[], committed=[])
    for text in args.cancelled:
        first, end = map(int, text.split(':'))
        report['cancelled_offers'].append(dict(sequence_range=text,
            source_start_ms=origin_ms+first*20, source_end_ms=origin_ms+end*20,
            scope='retained in original WAV; excluded from audible-reply comparison only'))
    for text, turn in zip(args.ranges, latency['turns']):
        first, end = map(int, text.split(':'))
        start_ms, end_ms = origin_ms+first*20, origin_ms+end*20
        clip = source[start_ms*2:end_ms*2]
        if len(clip) != (end-first)*40:
            raise ValueError('offer range outside source WAV')
        voiced = next(i/2 for i in range(0, len(clip)-39, 40)
                      if np.sqrt(np.mean(clip[i:i+40]**2)) >= 100)
        marker = next(m for m in turn['measurements'] if m['threshold'] == 100)
        predicted_ms = marker['first_voiced_sample']/16-voiced
        result = compare(clip, args.phone, (predicted_ms-400, predicted_ms+400))
        report['committed'].append(dict(sequence_range=text, source_start_ms=start_ms,
            source_end_ms=end_ms, preserved_samples_16k=(end-first)*320,
            phone_waveform=result))
    with args.output.open('x', encoding='utf8') as stream:
        json.dump(report, stream, indent=2)
    print(json.dumps([dict(sequence_range=r['sequence_range'],
        **{k:r['phone_waveform'][k] for k in ('global_correlation',
             'trusted_offset_spread_ms', 'extra_near_zero_ms_at_global_alignment',
             'sustained_timing_steps')}) for r in report['committed']], indent=2))


if __name__ == '__main__':
    main()
