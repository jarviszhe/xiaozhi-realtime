"""Validate SD replay on the real UI and codec path, without a telephone call.

Checks actual LVGL pointer hit testing, paused/stopped/playing seeks, bounded
output cadence, and codec PCM against downloaded source WAVs. This cannot
certify the physical speaker or reconstruct holes already present in a WAV.
"""
import argparse
import json
from pathlib import Path
import sys
import time
import wave

import numpy as np

from phone_design_bench import DesignBench


def samples(path):
    with wave.open(str(path), 'rb') as f:
        assert f.getframerate() == 16000 and f.getnchannels() == 1
        return np.frombuffer(f.readframes(f.getnframes()), dtype='<i2').astype(float)


def correlation(source, output):
    source = source[::2]
    output = output[::3]
    output -= output.mean()
    if np.dot(output, output) < 1:
        return dict(score=0., offset_ms=None, error='capture_has_no_signal')
    n, m = len(source), len(output)
    size = 1 << (n + m - 1).bit_length()
    corr = np.fft.irfft(np.fft.rfft(source, size) *
                        np.conj(np.fft.rfft(output, size)), size)[:n-m+1]
    sums = np.r_[0., np.cumsum(source)]
    squares = np.r_[0., np.cumsum(source * source)]
    energy = np.maximum(1., squares[m:] - squares[:-m] -
                        (sums[m:] - sums[:-m]) ** 2 / m)
    scores = corr / np.sqrt(energy * np.dot(output, output))
    index = int(np.argmax(scores))
    return dict(score=float(scores[index]), offset_ms=index / 8)


def main(args):
    sys.path.insert(0, str(args.gateway / 'tools'))
    from android_hfp_bench import decode_full_capture
    b = DesignBench(args)
    result = dict(result='FAIL', scope=__doc__, id=args.id, checks=[])

    def state():
        return b.data('records status', 'RECORDS ')

    def check(name, condition, **evidence):
        result['checks'].append(dict(name=name, passed=bool(condition), **evidence))
        print(name, 'PASS' if condition else 'FAIL', evidence, flush=True)
        if not condition:
            raise AssertionError(name)

    try:
        phone = b.phone()
        check('phone_idle', phone['phase'] in (0, 4))
        b.send('records stop')
        b.command('ui home')
        b.command('ui click records')
        found = None
        for _ in range(12):
            rows = b.record_state()['rows']
            found = next((v for v in rows if v['id'] == args.id and v['index'] < 3), None)
            if found:
                break
            b.command('ui click records-next')
            time.sleep(.4)
        check('record_visible', found is not None)
        b.tap_action(16, found['index'])
        time.sleep(.7)
        duration = state()['playback_duration_ms']
        # y=238 is seven pixels above the visible track: real enlarged hit area.
        start = b.send('ui touch raw 81 82')
        b.wait(start, 'recording_seek position_ms=')
        time.sleep(.6)
        selected = state()
        check('stopped_pointer_seek', selected['playback'] == 0 and
              abs(selected['position_ms'] - duration / 2) < duration * .04,
              position=selected['position_ms'], duration=duration)
        b.tap_action(23)
        time.sleep(.7)
        playing = state()
        check('start_preserves_seek', playing['playback'] == 1 and
              selected['position_ms'] <= playing['position_ms'] < selected['position_ms'] + 1500,
              position=playing['position_ms'])
        # Opening validates the WAV and replaces historical call-duration
        # metadata with the actual media length, including its final padding.
        duration = playing['playback_duration_ms']
        b.tap_action(23)
        time.sleep(.4)
        paused = state()
        time.sleep(.8)
        check('pause_holds_output_position', state()['position_ms'] == paused['position_ms'])
        b.drag(82, 247, 50, 247)
        time.sleep(.6)
        moved = state()
        check('paused_drag_seek', moved['playback'] == 2 and
              abs(moved['position_ms'] - duration / 4) < duration * .04,
              position=moved['position_ms'])
        b.screenshot('paused-seek.png')
        b.tap_action(23)
        time.sleep(.4)
        resumed = state()
        check('resume_preserves_seek', resumed['playback'] == 1 and
              moved['position_ms'] <= resumed['position_ms'] < moved['position_ms'] + 1200)
        # Jump during playback and match real codec-submitted PCM to the source.
        expected = np.clip(samples(args.source / 'caller.wav') +
                           samples(args.source / 'assistant.wav'), -32768, 32767)
        # Select audible source material. Silence after the conversation ends
        # is valid WAV content, but cannot establish a seek's waveform identity.
        powers = np.convolve(expected[::160] ** 2, np.ones(250), mode='valid')
        target_ms = max(0, int(np.argmax(powers)) * 10 - 700)
        target_x = 18 + round(target_ms * 128 / duration)
        b.drag(50, 247, target_x, 247)
        time.sleep(.4)
        seeked = state()
        start = b.send('phone capture 2000')
        b.wait(start, 'PHONE_CAPTURE started')
        time.sleep(2.4)
        b.send('phone capture stop')
        time.sleep(.1)
        b.tap_action(23)
        time.sleep(.3)
        start = b.send('phone capture dump')
        b.wait(start, '^PCM_END', timeout=40)
        log = '\n'.join(v['line'] for v in b.tail(start)) + '\n'
        (args.output / 'capture.log').write_text(log, encoding='utf8')
        pcm, capture = decode_full_capture(log)
        with wave.open(str(args.output / 'codec-output.wav'), 'wb') as f:
            f.setnchannels(1)
            f.setsampwidth(2)
            f.setframerate(capture['rate'])
            f.writeframes(pcm)
        match = correlation(expected, np.frombuffer(pcm, dtype='<i2').astype(float))
        check('playing_seek_changes_audio', capture['complete'] and match['score'] > .9 and
              abs(match['offset_ms'] - seeked['position_ms']) < 500,
              capture=capture, match=match, position=seeked['position_ms'])
        b.send('records stop')
        time.sleep(.4)
        b.command('ui seek 0')
        time.sleep(.6)
        b.tap_action(23)
        began = time.monotonic()
        history = []
        while time.monotonic() - began < duration / 1000 + 8:
            time.sleep(1)
            current = state()
            history.append(dict(wall_seconds=time.monotonic() - began,
                                **{k: current[k] for k in ('playback', 'position_ms',
                                    'playback_max_gap_ms', 'playback_stalls', 'playback_read_max_ms')}))
            if current['playback'] == 0:
                break
        result['continuous'] = history
        check('continuous_replay_finishes_on_time', history[-1]['playback'] == 0 and
              abs(history[-1]['wall_seconds'] - duration / 1000) < 2,
              actual=history[-1]['wall_seconds'], expected=duration / 1000)
        # This is a scheduling budget, not a measurement of the I2S DMA tail
        # or acoustic acceptance. A 52ms callback gap previously escaped the
        # 60ms counter even though users still reported audible choppiness.
        check('output_callback_gap_within_budget',
              history[-1]['playback_max_gap_ms'] <= args.max_callback_gap_ms,
              max_gap_ms=history[-1]['playback_max_gap_ms'],
              budget_ms=args.max_callback_gap_ms,
              read_max_ms=history[-1]['playback_read_max_ms'])
        result['source_metadata'] = state()['detail']
        result['acoustic_result'] = 'NOT_VERIFIED'
        result['result'] = 'PASS'
    finally:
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
    parser.add_argument('--max-callback-gap-ms', type=int, default=30)
    main(parser.parse_args())
