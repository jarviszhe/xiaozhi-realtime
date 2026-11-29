"""Measure real Android HFP AI replies, phone recording and original cloud PCM.

Uses local Telecom calls, not a charged SIM call. S3-only serial evidence is
explicit; lack of an independent gateway serial log is not a gateway PASS.
"""
import argparse
import json
from pathlib import Path
import re
import subprocess
import sys
import time
import urllib.request
import wave

from phone_design_bench import DesignBench
from call_records_inspect import inspect


def drained_replies(rows):
    frames = [dict(re.findall(r'(\w+)=(\d+)', row['line'])) for row in rows
              if 'AI_PLAYOUT state=0 ' in row['line']]
    # Returning from a cancelled reply can log the new call's empty Idle state.
    # That transition is not an additional reply and must not fail turn counting.
    return [frame for frame in frames if int(frame.get('received', 0)) > 0]


def final_reply_drained(rows, turns, state):
    # Listening also covers the interval after the last prompt and before VAD
    # creates its reply. Do not hang up then and truncate the final response.
    return state['ai'] == '3' and len(drained_replies(rows)) == turns > 0


def recording_for_call(rows, call_id):
    # call_id restarts with gateway firmware, so cached SD list rows can refer
    # to an older call. Use only begin events captured during this bench run.
    records = set()
    for row in rows:
        match = re.search(r'call_records: begin id=([0-9a-f]{8}-[0-9a-f]{8}) call_id=(\d+) ',
                          row['line'])
        if match and int(match[2]) == call_id:
            records.add(match[1])
    if len(records) != 1:
        raise RuntimeError('expected one recording for this call, observed ' + str(len(records)))
    return records.pop()


class ControlContinuity:
    """Observe short status delays without terminating still-active media.

    Preserve every episode as evidence; this is not a control stability PASS.
    A real disconnect, AI failure or five-second stale interval still aborts.
    """
    def __init__(self, episodes):
        self.episodes = episodes
        self.pending = None

    def observe(self, state, now):
        if state['ai'] == '6' or state['ready'] != '1':
            raise RuntimeError('AI/control failed: ' + str(state))
        if state['fresh'] == '1':
            if self.pending is not None:
                self.pending.update(recovered_at=now, duration_ms=round((now-self.pending['started_at'])*1000))
                self.pending = None
            return True
        if self.pending is None:
            self.pending = {'started_at': now, 'recovered_at': None, 'duration_ms': 0}
            self.episodes.append(self.pending)
        self.pending['duration_ms'] = round((now-self.pending['started_at'])*1000)
        if self.pending['duration_ms'] >= 5000:
            raise RuntimeError('control status stale for >=5000ms: ' + str(state))
        return False


def run(args):
    sys.path.insert(0, str(args.gateway / 'tools'))
    from android_hfp_bench import decode_full_capture
    b = DesignBench(args)
    began = time.time()
    report = {'result': 'FAIL', 'scope': __doc__, 'turns': [],
              'gateway_independent_serial': 'NOT_AVAILABLE', 'started_at': began,
              'quiet_reply_seconds': args.quiet_reply_seconds, 'control_stale_episodes': []}
    control = ControlContinuity(report['control_stale_episodes'])
    owns = media = changed_auto = False

    def ui():
        return b.status('ui status', 'UI_STATUS')

    def media_action(command, *extra):
        result = subprocess.run([args.adb, '-s', args.phone, 'shell', 'am', 'start',
            '-n', 'dev.gateway.hfptest/.MainActivity', '--es', 'command', command, *extra],
            capture_output=True, text=True, encoding='utf8', errors='replace', timeout=20)
        if result.returncode:
            raise RuntimeError('Android media command failed: ' + command)

    def gateway_api(path, **body):
        request = urllib.request.Request(args.gateway_monitor.rstrip('/')+'/'+path,
            json.dumps({'port': 'COM5', **body}).encode(), {'Content-Type': 'application/json'})
        with urllib.request.urlopen(request, timeout=10) as response:
            return json.load(response)

    try:
        if args.gateway_monitor:
            for command in ('status', 'wifi status'):
                gateway_api('command', command=command)
            report['gateway_independent_serial'] = 'REQUESTED'
        ready = subprocess.run([args.adb, '-s', args.phone, 'shell', 'echo', 'PLAYOUT_READY'],
            capture_output=True, text=True, encoding='utf8', timeout=15)
        if ready.returncode or ready.stdout.strip() != 'PLAYOUT_READY':
            raise RuntimeError('ADB shell unavailable')
        phone = b.phone()
        if phone['phase'] not in (0, 4):
            raise RuntimeError('a call is already active')
        report['before'] = b.data('records status', 'RECORDS ')
        gateway = b.data('gateway status', 'GATEWAY ')
        report['gateway_before'] = gateway
        if not gateway['ready'] or not gateway['remote_fresh'] or gateway['remote_hfp'] != 3:
            raise RuntimeError('authenticated gateway/HFP not ready')
        if not phone['flags'] & 1:
            changed_auto = True
            b.send('phone auto on')
            end = time.monotonic() + 8
            while not b.phone()['flags'] & 1:
                if time.monotonic() > end:
                    raise TimeoutError('auto-answer confirmation')
                time.sleep(.2)
        owns = True
        b.android('incoming')
        active = b.phone(3, timeout=25)
        report['call_id'] = active['call_id']
        end = time.monotonic() + 30
        while ui()['ai'] != '3':
            if time.monotonic() > end:
                raise TimeoutError('AI listening')
            time.sleep(.5)
        report['gateway_active'] = b.data('gateway status', 'GATEWAY ')
        if not report['gateway_active']['remote_fresh'] or report['gateway_active']['remote_sco'] != 3:
            raise RuntimeError('active HFP SCO media not confirmed')
        marker = b.send('phone ai stats')
        initial = b.wait(marker, '^AI_PLAYOUT active=')['line']
        report['ai_before_prompt'] = dict(re.findall(r'(\w+)=(\d+)', initial))
        if any(report['ai_before_prompt'].get(key) != '0'
               for key in ('received', 'played', 'queued_ms')):
            raise RuntimeError('new call inherited audio before the first prompt')
        audio_state = subprocess.run([args.adb, '-s', args.phone, 'shell', 'dumpsys', 'audio'],
            capture_output=True, text=True, encoding='utf8', errors='replace', timeout=20)
        (args.output/'android-audio-state.txt').write_text(audio_state.stdout, encoding='utf8')
        media = True
        media_action('start', '--ez', 'call_media', 'true', '--ei', 'seconds', str(args.seconds+90),
            '--ei', 'rate', '16000', '--ei', 'frequency', '0', '--es', 'session', args.output.name,
            '--ei', 'volume_percent', '80')
        time.sleep(2)
        start = time.monotonic()
        next_turn = start
        while time.monotonic() - start < args.seconds:
            state = ui()
            control_fresh = control.observe(state, time.time())
            if control_fresh and state['ai'] == '3' and time.monotonic() >= next_turn:
                number = len(report['turns'])
                prompts = getattr(args, 'prompts', ('question-1.wav', 'question-2.wav'))
                prompt = prompts[number % len(prompts)]
                media_action('speak', '--es', 'wav', prompt)
                report['turns'].append({'time': time.time(), 'prompt': prompt})
                print('PLAYOUT_TURN', number, prompt, flush=True)
                next_turn = time.monotonic() + 28
                if args.quiet_reply_seconds:
                    # Isolate potentially intrusive UI/heap inspection from
                    # production playback. Serial capture continues throughout.
                    time.sleep(min(30, max(0, args.quiet_reply_seconds)))
            time.sleep(1)
        end = time.monotonic() + 40
        while not final_reply_drained(b.tail(began), len(report['turns']), ui()):
            if time.monotonic() > end:
                raise TimeoutError('final reply drain')
            time.sleep(.5)
        b.send('phone ai stats')
        report['gateway_after_media'] = b.data('gateway status', 'GATEWAY ')
        b.command('ui transcripts')
        report['result'] = 'COLLECTED'
    except Exception as exc:
        report['error'] = str(exc)
    finally:
        if owns:
            try:
                b.android('end')
                b.phone(4, timeout=15)
            except Exception as exc:
                report['cleanup_error'] = str(exc)
        if media:
            try:
                media_action('stop')
                time.sleep(2)
                pulled = subprocess.run([args.adb, '-s', args.phone, 'pull',
                    '/sdcard/Android/data/dev.gateway.hfptest/files/' + args.output.name,
                    str(args.output/'phone')], capture_output=True, text=True,
                    encoding='utf8', errors='replace', timeout=30)
                report['phone_pull_returncode'] = pulled.returncode
            except Exception as exc:
                report['phone_pull_error'] = str(exc)
        if owns:
            try:
                time.sleep(2)
                marker = b.send('phone ai source dump')
                finished = b.wait(marker, '^(PCM_END|AI_SOURCE_ERROR)', timeout=210)
                if finished['line'].startswith('AI_SOURCE_ERROR'):
                    raise RuntimeError(finished['line'])
                rows = b.tail(marker)
                raw = '\n'.join(row['line'] for row in rows) + '\n'
                (args.output/'cloud-source-capture.log').write_text(raw, encoding='utf8')
                pcm, capture = decode_full_capture(raw)
                report['cloud_capture'] = capture
                if not capture['complete']:
                    raise RuntimeError('cloud PCM export incomplete')
                with wave.open(str(args.output/'cloud-source-24000.wav'), 'wb') as f:
                    f.setnchannels(1); f.setsampwidth(2); f.setframerate(24000); f.writeframes(pcm)
            except Exception as exc:
                report['export_error'] = 'cloud source: ' + str(exc)
            try:
                # Export transport evidence even if the independent cloud dump
                # is unavailable; neither failure should erase the other path.
                record_id = recording_for_call(b.tail(began), report['call_id'])
                report['record_id'] = record_id
                b.wait(began, r'call_records: end id=' + re.escape(record_id) + ' ', timeout=60)
                inspect(args.host, record_id, args.output/'record')
                exported = json.loads((args.output/'record'/'inspection.json').read_text(encoding='utf8'))
                required = {'meta.json', 'caller.wav', 'assistant.wav'}
                if not required.issubset(exported['files']):
                    raise RuntimeError('required SD audio evidence export failed')
                report['optional_export_errors'] = exported['errors']
            except Exception as exc:
                report['export_error'] = (report.get('export_error', '') + '; record: ' + str(exc)).lstrip('; ')
        if changed_auto:
            b.send('phone auto off')
            end = time.monotonic() + 8
            while b.phone()['flags'] & 1:
                if time.monotonic() > end:
                    report['cleanup_error'] = 'auto-answer restore not confirmed'
                    break
                time.sleep(.2)
        rows = b.tail(began)
        (args.output/'device-serial.jsonl').write_text(
            ''.join(json.dumps(row, ensure_ascii=False)+'\n' for row in rows), encoding='utf8')
        report['playout_events'] = [v for v in rows if 'AI_PLAYOUT ' in v['line']]
        report['reply_audio_frames'] = drained_replies(report['playout_events'])
        report['no_reply_underruns'] = bool(report['reply_audio_frames']) and all(
            v['underruns'] == '0' and v['refill_ms'] == '0' and v['received'] == v['played']
            for v in report['reply_audio_frames'])
        report['all_turns_drained'] = len(report['reply_audio_frames']) == len(report['turns']) > 0
        report['first_play_delay_limit_ms'] = args.max_startup_ms
        report['startup_within_limit'] = bool(report['reply_audio_frames']) and all(
            int(v['first_delay_ms']) <= args.max_startup_ms for v in report['reply_audio_frames'])
        report['s3_media_events'] = [v for v in rows if 'phone_bridge:' in v['line'] and
            any(mark in v['line'] for mark in (' gaps=', 'UDP stopped', ' tx_errors='))]
        if args.gateway_monitor:
            try:
                gateway_rows = [v for v in gateway_api('tail', count=12000) if v['time'] >= began]
                if not any(v['line'].startswith('STATUS ') for v in gateway_rows):
                    raise RuntimeError('no fresh gateway status in capture')
                if not any(v['line'].startswith('WIFI ') for v in gateway_rows):
                    raise RuntimeError('no fresh gateway Wi-Fi configuration in capture')
                (args.output/'gateway-serial.jsonl').write_text(
                    ''.join(json.dumps(v, ensure_ascii=False)+'\n' for v in gateway_rows), encoding='utf8')
                report['gateway_independent_serial'] = 'CAPTURED_NOT_AUDIO_ACCEPTANCE'
            except Exception as exc:
                report['gateway_capture_error'] = str(exc)
        if report['result'] == 'COLLECTED' and (report.get('export_error') or
                report.get('cleanup_error') or report.get('gateway_capture_error') or not report['no_reply_underruns'] or
                not report['all_turns_drained'] or not report['startup_within_limit']):
            report['result'] = 'FAIL'
        (args.output/'result.json').write_text(json.dumps(report, ensure_ascii=False, indent=2),
                                             encoding='utf8')
        print('PLAYOUT_RESULT', report['result'], 'replies', len(report['reply_audio_frames']),
              'underrun_free', report['no_reply_underruns'], flush=True)
    return report['result'] != 'COLLECTED'


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--output', required=True, type=Path)
    p.add_argument('--host', required=True)
    p.add_argument('--adb', required=True)
    p.add_argument('--phone', required=True)
    p.add_argument('--gateway', type=Path, default=Path('D:/work/Bluetooth-gateway'))
    p.add_argument('--monitor', default='http://127.0.0.1:7330')
    p.add_argument('--gateway-monitor', help='Optional separate COM5 monitor API, e.g. http://127.0.0.1:7331')
    p.add_argument('--seconds', type=int, default=40)
    p.add_argument('--prompts', nargs='+', default=['question-1.wav', 'question-2.wav'],
                   help='Non-looping WAV files already staged in the Android test app directory')
    p.add_argument('--max-startup-ms', type=int, default=1000,
                   help='Maximum added wait after first cloud audio, not total cloud response latency')
    p.add_argument('--quiet-reply-seconds', type=float, default=0,
                   help='Diagnostic A/B: pause UI polling after a prompt, at most 30s')
    raise SystemExit(run(p.parse_args()))
