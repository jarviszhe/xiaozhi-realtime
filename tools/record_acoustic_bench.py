"""Record the S3 speaker using its own microphone, without an HFP/cloud session.

This captures actual acoustic output through the normal ADC, including room
noise and clipping. Alignment evidence is separate from subjective listening.
"""
import argparse
import json
from pathlib import Path
import sys
import time
import wave

import numpy as np

from phone_design_bench import DesignBench
from record_playback_bench import samples


def match(source, output, rate=8000):
    output = output - output.mean()
    energy = float(np.dot(output, output))
    if energy < 1 or len(output) > len(source):
        return dict(score=0., offset_ms=None)
    n, m = len(source), len(output)
    size = 1 << (n + m - 1).bit_length()
    cross = np.fft.irfft(np.fft.rfft(source, size) *
                         np.conj(np.fft.rfft(output, size)), size)[:n-m+1]
    sums = np.r_[0., np.cumsum(source)]
    squares = np.r_[0., np.cumsum(source * source)]
    variance = np.maximum(1., squares[m:] - squares[:-m] -
                          (sums[m:] - sums[:-m]) ** 2 / m)
    scores = cross / np.sqrt(variance * energy)
    index = int(np.argmax(np.abs(scores)))
    return dict(score=float(scores[index]), offset_ms=index * 1000 / rate)


def main(args):
    sys.path.insert(0, str(args.gateway / 'tools'))
    from android_hfp_bench import decode_full_capture
    b = DesignBench(args)
    result = dict(scope=__doc__, result='FAIL', listening_acceptance='NOT_VERIFIED')
    try:
        phone = b.phone()
        assert phone['phase'] in (0, 4), phone
        b.send('records stop')
        b.command('ui home')
        b.command('ui click records')
        found = None
        for _ in range(12):
            found = next((v for v in b.record_state()['rows']
                          if v['id'] == args.id and v['index'] < 3), None)
            if found:
                break
            b.command('ui click records-next')
            time.sleep(.3)
        assert found, 'record not visible'
        b.tap_action(16, found['index'])
        time.sleep(.5)
        b.tap_action(23)
        time.sleep(.3)
        b.tap_action(23)
        time.sleep(.4)
        state = b.data('records status', 'RECORDS ')
        assert state['playback'] == 2, state
        permille = round(args.start_ms * 1000 / state['playback_duration_ms'])
        b.command(f'ui seek {permille}')
        time.sleep(.6)
        start = b.send(f'phone capture mic {args.seconds * 1000}')
        b.wait(start, r'PHONE_CAPTURE started .*source=mic')
        time.sleep(.25)
        b.tap_action(23)
        began = time.monotonic()
        history = []
        while time.monotonic() - began < args.seconds + .5:
            time.sleep(.8)
            current = b.data('records status', 'RECORDS ')
            history.append({k: current[k] for k in ('playback', 'position_ms',
                            'playback_max_gap_ms', 'playback_stalls', 'playback_read_max_ms')})
        b.send('phone capture stop')
        b.send('records stop')
        time.sleep(.3)
        start = b.send('phone capture dump')
        b.wait(start, '^PCM_END', timeout=90)
        log = '\n'.join(v['line'] for v in b.tail(start)) + '\n'
        (args.output / 'capture.log').write_text(log, encoding='utf8')
        pcm, capture = decode_full_capture(log)
        with wave.open(str(args.output / 's3-speaker-microphone.wav'), 'wb') as f:
            f.setnchannels(1)
            f.setsampwidth(2)
            f.setframerate(capture['rate'])
            f.writeframes(pcm)
        actual = np.frombuffer(pcm, dtype='<i2').astype(float)
        source = np.clip(samples(args.source / 'caller.wav') +
                         samples(args.source / 'assistant.wav'), -32768, 32767)
        assert capture['rate'] == 16000 and actual.size, capture
        # Use middle 8 seconds for global alignment, excluding startup. Local
        # one-second matches expose changes in delay and unreliable pickup.
        middle = actual[16000:16000*9:2]
        global_match = match(source[::2], middle)
        blocks = []
        for second in range(1, min(10, len(actual) // 16000)):
            block = actual[second*16000:(second+1)*16000:2]
            blocks.append(dict(capture_second=second, **match(source[::2], block)))
        result.update(capture=capture, replay_history=history,
                      global_match=global_match, per_second=blocks,
                      microphone_rms=float(np.sqrt(np.mean(actual * actual))),
                      microphone_peak=float(np.max(np.abs(actual))),
                      clipping_fraction=float(np.mean(np.abs(actual) >= 32760)),
                      result='CAPTURED' if abs(global_match['score']) >= .4 else 'PICKUP_UNRELIABLE')
        print(json.dumps({k: v for k, v in result.items() if k != 'replay_history'},
                         ensure_ascii=False, indent=2), flush=True)
    finally:
        b.send('phone capture stop')
        b.send('records stop')
        b.command('ui home')
        (args.output / 'result.json').write_text(
            json.dumps(result, ensure_ascii=False, indent=2), encoding='utf8')
        b.timeline.close()


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--monitor', default='http://127.0.0.1:7330')
    parser.add_argument('--gateway', type=Path, default=Path('D:/work/Bluetooth-gateway'))
    parser.add_argument('--output', required=True, type=Path)
    parser.add_argument('--source', required=True, type=Path)
    parser.add_argument('--id', required=True)
    parser.add_argument('--start-ms', type=int, default=8000)
    parser.add_argument('--seconds', type=int, default=12, choices=range(10, 31))
    main(parser.parse_args())
