"""Measure phone API frame latency using one elapsedRealtimeNanos clock.

Input: Android HFP diagnostic app --ez frame_timing true, build 20261130-7+.
This is AudioTrack accepted-write to AudioRecord returned-read timing, not
Bluetooth RF packet timing, model delta arrival, or calibrated mouth-to-ear.
Silent PCM continues to flow but does not advance the last voiced-write marker.
"""
import argparse
import json
import math
import re
from pathlib import Path
import struct
import wave

RECORD = struct.Struct('>qqqqii')


def frames(path):
    raw = path.read_bytes()
    if len(raw) % RECORD.size:
        raise ValueError(f'Truncated frame timing: {path}')
    result = []
    offset = 0
    previous = -1
    for sample, begin, end, squares, count, peak in RECORD.iter_unpack(raw):
        if sample != offset or count <= 0 or begin > end or begin < previous or squares < 0:
            raise ValueError(f'Invalid frame timing at sample {sample}: {path}')
        result.append(dict(sample=sample, begin=begin, end=end, count=count,
                           rms=math.sqrt(squares/count), peak=peak))
        offset += count
        previous = end
    if not result:
        raise ValueError(f'Empty frame timing: {path}')
    return result


def first_sustained(rows, threshold, count=3):
    for i in range(len(rows)-count+1):
        group = rows[i:i+count]
        if all(row['rms'] >= threshold for row in group) and all(
                b['sample'] == a['sample']+a['count'] for a, b in zip(group, group[1:])):
            return group[0]
    return None


def validate_session(events, expected_session, require_complete=False):
    # The app creates its log before writing session_request. A live startup
    # poll can see that empty file; final recording validation stays strict.
    if not events and not require_complete:
        return False
    sessions = [row for row in events if row.get('event') == 'session_request']
    if len(sessions) != 1 or sessions[0].get('session') != expected_session:
        raise ValueError('Phone recording belongs to a different session')
    if not sessions[0].get('frame_timing'):
        raise ValueError('Session did not enable frame timing')
    errors = [row for row in events if row.get('event') in (
        'error', 'capture_error', 'playback_error', 'stop_error')]
    if errors:
        raise ValueError('Phone media session failed: ' + str(errors))
    if require_complete:
        ended = [row for row in events if row.get('event') == 'session_end']
        if len(ended) != 1 or not ended[0].get('threads_joined'):
            raise ValueError('Phone media recording did not finish')
    return any(row.get('event') == 'media_started' for row in events)


def analyze(phone, expected_session=None):
    events = [json.loads(line) for line in (phone/'events.jsonl').read_text(encoding='utf8').splitlines()]
    if expected_session is not None and not validate_session(events, expected_session, require_complete=True):
        raise ValueError('Phone media never started')
    session = next(row for row in events if row['event'] == 'session_request')
    if not session.get('frame_timing'):
        raise ValueError('Session did not enable frame timing')
    starts = [row['elapsed_ms']*1_000_000 for row in events if row['event'] == 'speech_started']
    tx = frames(phone/'playback-timing.bin')
    rx = frames(phone/'capture-timing.bin')
    if (phone/'downlink.pcm').stat().st_size != sum(row['count'] for row in tx)*2:
        raise ValueError('Playback timing does not cover the saved PCM')
    with wave.open(str(phone/'uplink.wav')) as audio:
        if audio.getframerate() != session['rate'] or audio.getnframes() != sum(row['count'] for row in rx):
            raise ValueError('Capture timing does not cover the saved WAV')
    result = dict(scope=__doc__, clock='phone elapsedRealtimeNanos, both directions',
                  session=session.get('session'),
                  rate=session['rate'], frame_ms=20, thresholds_pcm16=[50,100,200,500],
                  start='completion of last above-threshold AudioTrack.write in this prompt',
                  end='completion of first above-threshold AudioRecord.read after start',
                  route_missing=any(row.get('event') == 'route' and not row.get('valid') for row in events),
                  session_errors=[row for row in events if row['event'] in (
                      'error','capture_error','playback_error','stop_error')], turns=[])
    for index, begin in enumerate(starts):
        end = starts[index+1] if index+1 < len(starts) else max(rx[-1]['end'],tx[-1]['end'])+1
        turn = dict(index=index+1, measurements=[])
        for threshold in result['thresholds_pcm16']:
            voiced = [row for row in tx if begin <= row['end'] < end and row['rms'] >= threshold]
            if not voiced:
                turn['measurements'].append(dict(threshold=threshold,error='no voiced write'))
                continue
            last = voiced[-1]
            candidates = [row for row in rx if last['end'] <= row['end'] < end]
            first = next((row for row in candidates if row['rms'] >= threshold),None)
            confirmed = first_sustained(candidates,threshold)
            measurement = dict(threshold=threshold,last_voiced_write_ns=last['end'],
                               last_voiced_sample_end=last['sample']+last['count'])
            if first:
                measurement.update(first_voiced_read_ns=first['end'],first_voiced_sample=first['sample'],
                                   wait_ms=round((first['end']-last['end'])/1e6,3))
            if confirmed:
                measurement['sustained_onset_wait_ms'] = round((confirmed['end']-last['end'])/1e6,3)
            if not first or not confirmed:
                measurement['error'] = 'missing first or sustained received voice'
            turn['measurements'].append(measurement)
        result['turns'].append(turn)
    return result


def compare_s3(phone_report, serial):
    """Subtract paired durations; never subtract unsynchronized absolute clocks."""
    cloud, outputs, gateway, cancelled = [], {}, {}, {}
    forward_tokens = set()
    for row in serial:
        line = row['line']
        fields = {key:int(value) for key,value in re.findall(r'(\w+)=(-?\d+)',line)}
        if 'S3_REPLY_LATENCY ' in line:
            cloud.append(fields)
        elif 'S3_REPLY_OUTPUT ' in line:
            if fields['token'] in outputs:
                raise ValueError('Duplicate first S3 output token')
            outputs[fields['token']] = fields
            if 'endpoint=forward_ready' in line:
                forward_tokens.add(fields['token'])
        elif 'S3_REPLY_GATEWAY ' in line:
            if fields['token'] in gateway:
                raise ValueError('Duplicate gateway observation token')
            gateway[fields['token']] = fields
        elif 'S3_REPLY_CANCELLED ' in line:
            if fields.get('preplay') != 1 or fields.get('played') != 0:
                raise ValueError('Cancellation does not prove zero source playback')
            if fields['token'] in cancelled:
                raise ValueError('Duplicate cancelled reply token')
            cancelled[fields['token']] = fields
    if set(cancelled) & (set(outputs) - forward_tokens | set(gateway)):
        raise ValueError('Cancelled reply has output; cannot pair this call')
    cancelled_forward = {token: row for token, row in outputs.items() if token in cancelled}
    outputs = {token: row for token, row in outputs.items() if token not in cancelled}
    # Keep every cancellation in the report. Only an explicitly held reply
    # with zero consumed source samples can be absent from the phone's turns.
    cancelled_cloud = [row for row in cloud if row['token'] in cancelled]
    cloud = [row for row in cloud if row['token'] not in cancelled]
    if len(cloud) != len(phone_report['turns']) or not cloud:
        raise ValueError('Phone/S3 turn count mismatch or missing timing')
    if len({row['token'] for row in cloud}) != len(cloud):
        raise ValueError('Duplicate S3 reply token')
    if len({row['token'] >> 32 for row in cloud}) != 1:
        raise ValueError('S3 cloud connection changed during the measurement')
    if gateway and set(gateway) != {row['token'] for row in cloud}:
        raise ValueError('Incomplete or unmatched gateway observations')
    result = dict(scope='Paired same-call durations; S3 cloud interval includes VAD, Internet and model. '
                  'Residual includes both phone audio APIs, both wireless bridge directions and buffers. '
                  'No absolute phone/S3 clock subtraction or pure RF/model latency claim.',turns=[])
    if cancelled:
        result['cancelled_before_playback'] = list(cancelled.values())
        result['cancelled_cloud_timing'] = cancelled_cloud
        result['cancelled_forward_endpoints'] = cancelled_forward
    if gateway:
        result['gateway_observation_scope'] = (
            'S3 same-clock observation that the gateway consumer passed the first voiced frame end. '
            'Includes 100 ms STATUS sampling, return queueing and packet processing. '
            'Concealment also advances the consumer; this is neither a delivery acknowledgement '
            'nor the phone voice endpoint. The remaining duration is an observation residual, '
            'not an independently measured phone stage.')
    for phone, s3 in zip(phone_report['turns'],cloud):
        measurement = next(row for row in phone['measurements'] if row['threshold'] == 100)
        if 'error' in measurement or s3['tx100_us'] <= 0:
            raise ValueError('Missing valid input or reply endpoint')
        if s3['token'] not in outputs:
            raise ValueError('Missing first valid S3 output')
        first = s3['first_audio_us']
        output = outputs[s3['token']]['ready_us']
        if not s3['tx100_us'] <= s3['vad_us'] <= s3['created_us'] <= first <= output:
            raise ValueError('S3 endpoint order is inconsistent')
        cloud_ms = (first-s3['tx100_us'])/1000
        playout_ms = (output-first)/1000
        outside_ms = measurement['wait_ms']-cloud_ms
        row = dict(turn=phone['index'],token=s3['token'],phone_wait_ms=measurement['wait_ms'],
                   s3_cloud_wait_ms=round(cloud_ms,3),
                   s3_input_to_vad_ms=round((s3['vad_us']-s3['tx100_us'])/1000,3),
                   s3_vad_to_first_audio_ms=round((first-s3['vad_us'])/1000,3),
                   s3_receive_to_decoded_ms=round((s3['decoded_us']-first)/1000,3),
                   s3_receive_to_voiced_output_ready_ms=round(playout_ms,3),
                   outside_cloud_interval_ms=round(outside_ms,3),
                   remaining_bridge_and_phone_ms=round(outside_ms-playout_ms,3))
        if row['remaining_bridge_and_phone_ms'] < 0:
            raise ValueError('Negative residual; inspect turn pairing and endpoint thresholds')
        if gateway:
            observed = gateway[s3['token']]
            # The bridge logs ready_us with a second esp_timer read. Keep the
            # reference used for this observation rather than mixing endpoints.
            ready = observed['first_ready_us']
            if abs(ready-output) > 1000 or observed['observed_us'] < ready:
                raise ValueError('Gateway observation does not match first output')
            observed_ms = (observed['observed_us']-ready)/1000
            row['s3_output_to_gateway_observed_ms'] = round(observed_ms,3)
            row['gateway_observation_residual_ms'] = round(
                outside_ms-playout_ms-observed_ms,3)
        result['turns'].append(row)
    result['mean_ms'] = {key:round(sum(row[key] for row in result['turns'])/len(result['turns']),3)
                         for key in result['turns'][0] if key.endswith('_ms')}
    return result


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--phone',type=Path,required=True)
    parser.add_argument('--output',type=Path,required=True)
    parser.add_argument('--s3-result',type=Path,
                        help='Same-call diagnostic result.json containing serial rows')
    args = parser.parse_args()
    same_call = (json.loads(args.s3_result.read_text(encoding='utf8'))
                 if args.s3_result else None)
    report = analyze(args.phone, expected_session=(same_call.get('phone_session')
                                                   if same_call else None))
    if same_call:
        report['s3_comparison'] = compare_s3(report, same_call['serial'])
    with args.output.open('x',encoding='utf8') as f:
        json.dump(report,f,ensure_ascii=False,indent=2)
    print(json.dumps(report,ensure_ascii=False,indent=2))
