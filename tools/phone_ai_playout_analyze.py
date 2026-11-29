"""Compare complete same-call cloud PCM, transmitted recording and Android HFP PCM.

Waveform evidence supplements ASR. No silence removal, denoising or gap repair.
"""
import argparse
import hashlib
import json
from pathlib import Path
import wave

import numpy as np


def read(path, rate=2000):
    with wave.open(str(path), 'rb') as f:
        if f.getsampwidth() != 2 or f.getnchannels() != 1:
            raise ValueError('mono PCM16 required')
        hz = f.getframerate()
        pcm = np.frombuffer(f.readframes(f.getnframes()), dtype='<i2').astype(float)
    return np.interp(np.arange(int(len(pcm)*rate/hz))*hz/rate,
                     np.arange(len(pcm)), pcm)


def match(needle, hay):
    if len(needle) > len(hay) or len(needle) < 2:
        raise ValueError('invalid waveform lengths')
    needle = needle - needle.mean()
    energy = np.dot(needle, needle)
    if energy < 1:
        raise ValueError('silent reference')
    n, m = len(hay), len(needle)
    size = 1 << (n+m-1).bit_length()
    dots = np.fft.irfft(np.fft.rfft(hay, size)*
                       np.conj(np.fft.rfft(needle, size)), size)[:n-m+1]
    sums = np.r_[0., np.cumsum(hay)]
    squares = np.r_[0., np.cumsum(hay*hay)]
    powers = np.maximum(1., squares[m:]-squares[:-m]-(sums[m:]-sums[:-m])**2/m)
    scores = dots/np.sqrt(energy*powers)
    offset = int(np.argmax(scores))
    return offset, float(scores[offset])


def timing_continuity(rows):
    """Expose sustained timing steps, including an extended natural pause.

    Weak/quiet matches are excluded from this diagnostic, not from the audio.
    Require two stable voiced windows on each side to avoid treating one bad
    correlation peak as proof of a playback discontinuity.
    """
    trusted = [v for v in rows if v['score'] >= .75 and v['source_rms'] >= 300]
    steps = []
    for index in range(2, len(trusted)-1):
        before, after = trusted[index-2:index], trusted[index:index+2]
        left = [v['offset_ms'] for v in before]
        right = [v['offset_ms'] for v in after]
        delta = float(np.median(right)-np.median(left))
        if max(left)-min(left) <= 20 and max(right)-min(right) <= 20 and abs(delta) >= 60:
            steps.append({'before_source_ms': before[-1]['source_ms'],
                          'after_source_ms': after[0]['source_ms'],
                          'offset_change_ms': delta})
    offsets = [v['offset_ms'] for v in trusted]
    return {'trusted_window_count': len(trusted),
            'trusted_offset_spread_ms': max(offsets)-min(offsets) if offsets else None,
            'sustained_timing_steps': steps,
            'timing_scope': 'score>=0.75 RMS>=300; two stable windows each side; >=60ms step; diagnostic only'}


def compare(source, path, search_bounds_ms=None):
    rate = 2000
    target = read(path, rate)
    lo, hi = 0, len(target)-len(source)
    if search_bounds_ms is not None:
        lo = max(lo, int(search_bounds_ms[0]*rate/1000))
        hi = min(hi, int(search_bounds_ms[1]*rate/1000))
    if hi < lo:
        raise ValueError('predicted phone search window is outside capture')
    offset, score = match(source, target[lo:hi+len(source)])
    offset += lo
    rows = []
    for i in range(0, len(source)-400+1, 400):
        part = source[i:i+400]
        rms = float(np.sqrt(np.mean(part*part)))
        if rms < 100:
            continue
        lo = max(0, offset+i-400)
        hi = min(len(target), offset+i+800)
        local, local_score = match(part, target[lo:hi])
        rows.append({'source_ms': i/2, 'score': local_score,
                     'offset_ms': (lo+local-i)/2, 'source_rms': rms})
    aligned = target[offset:offset+len(source)]
    extra_quiet = run_quiet = longest_quiet = 0
    quiet_runs = []
    for i in range(0, min(len(aligned), len(source))-20+1, 20):
        if (np.sqrt(np.mean(source[i:i+20]**2)) > 100 and
                np.sqrt(np.mean(aligned[i:i+20]**2)) < 2):
            extra_quiet += 10
            run_quiet += 10
            longest_quiet = max(longest_quiet, run_quiet)
        elif run_quiet:
            quiet_runs.append({'source_start_ms': i/2-run_quiet, 'duration_ms': run_quiet})
            run_quiet = 0
    if run_quiet:
        quiet_runs.append({'source_start_ms': (i+20)/2-run_quiet, 'duration_ms': run_quiet})
    return {'path': str(path.resolve()), 'sha256': hashlib.sha256(path.read_bytes()).hexdigest(),
            'global_correlation': score, 'global_offset_ms': offset/2,
            'voiced_windows': rows, 'voiced_min_score': min(v['score'] for v in rows) if rows else None,
            'offset_spread_ms': max(v['offset_ms'] for v in rows)-min(v['offset_ms'] for v in rows) if rows else None,
            'extra_near_zero_ms_at_global_alignment': extra_quiet,
            'longest_extra_near_zero_ms': longest_quiet,
            'extra_near_zero_runs': quiet_runs,
            **timing_continuity(rows),
            'scope': 'same-response waveform; natural source pauses retained; inspect ASR separately'}


def main(args):
    if args.all_sent_segments:
        sent = read(args.transmitted)
        # Locate speech groups in the complete transmitted track. Keep every
        # sample inside each group, including natural pauses and transport gaps.
        active = [i for i in range(0, len(sent)-200+1, 200)
                  if np.sqrt(np.mean(sent[i:i+200]**2)) > 100]
        if not active:
            raise ValueError('no voiced transmitted segments')
        groups = []
        first = last = active[0]
        for position in active[1:]:
            if position-last > 4000:
                groups.append((max(0, first-200), min(len(sent), last+400)))
                first = position
            last = position
        groups.append((max(0, first-200), min(len(sent), last+400)))
        segments = []
        anchor_ms = args.expected_offset_ms
        for start, end in groups:
            expected = start/2 + anchor_ms
            phone = compare(sent[start:end], args.phone,
                            (expected-args.search_radius_ms, expected+args.search_radius_ms))
            segments.append(dict(source_start_ms=start/2, source_end_ms=end/2, phone=phone))
            # Bound later matches near the same call timeline. Repeated prompts
            # must not all select the best single rendition elsewhere in a call.
            if len(segments) == 1:
                anchor_ms = phone['global_offset_ms']-start/2
        report = {'source': str(args.transmitted.resolve()),
                  'source_sha256': hashlib.sha256(args.transmitted.read_bytes()).hexdigest(),
                  'scope': 'all transmitted speech groups; 100ms RMS>100; split only after >2s quiet; no inner samples removed',
                  'initial_expected_offset_ms': args.expected_offset_ms,
                  'search_radius_ms': args.search_radius_ms,
                  'segments': segments}
    else:
        if not args.source:
            raise ValueError('--source required without --all-sent-segments')
        cloud = read(args.source)
        report = {'source': str(args.source.resolve()),
              'source_sha256': hashlib.sha256(args.source.read_bytes()).hexdigest(),
              'source_seconds': len(cloud)/2000,
              'transmitted': compare(cloud, args.transmitted),
              'phone': compare(cloud, args.phone)}
    # The output name must be new; never overwrite another trial's evidence.
    with args.output.open('x', encoding='utf8') as f:
        json.dump(report, f, ensure_ascii=False, indent=2)
    if args.all_sent_segments:
        print(json.dumps([dict(source_start_ms=v['source_start_ms'],
            **{k:v['phone'][k] for k in ('global_correlation', 'offset_spread_ms',
               'extra_near_zero_ms_at_global_alignment')}) for v in report['segments']], indent=2))
        return
    print(json.dumps({k: {n: v[n] for n in ('global_correlation', 'voiced_min_score',
          'offset_spread_ms', 'extra_near_zero_ms_at_global_alignment')}
          for k, v in report.items() if k in ('transmitted', 'phone')}, indent=2))


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--source', type=Path)
    p.add_argument('--all-sent-segments', action='store_true',
                   help='Compare every speech group in transmitted WAV against phone recording')
    p.add_argument('--expected-offset-ms', type=float, default=0,
                   help='Initial target-minus-source recording start offset for segment matching')
    p.add_argument('--search-radius-ms', type=float, default=3000,
                   help='Bound segment matches near the call timeline; avoid selecting repeated prompts elsewhere')
    p.add_argument('--transmitted', type=Path, required=True)
    p.add_argument('--phone', type=Path, required=True)
    p.add_argument('--output', type=Path, required=True)
    main(p.parse_args())
