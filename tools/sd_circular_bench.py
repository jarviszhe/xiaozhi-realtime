"""Real S3 SD retention/summary acceptance using the existing Android local call.

Requires the serial monitor and enabled diagnostic HTTP access. Does not format,
fill, or explicitly delete the card. Retention is exercised by normal recordings.
This certifies storage, not acoustic speech quality or carrier calls.
"""
import argparse
import json
from pathlib import Path
import re
import struct
import subprocess
import time
import urllib.request

from touch_input_bench import Bench
from call_records_inspect import inspect


class StorageBench(Bench):
    def headers(self, record_id):
        checks = []
        for name in ('caller.wav', 'assistant.wav'):
            base = f'http://{self.args.host}/api/test/record-file?id={record_id}&file={name}'
            with urllib.request.urlopen(base, timeout=10) as response:
                total = int(response.headers['X-File-Size'])
                data = response.read()
            if (data[:4] != b'RIFF' or data[8:16] != b'WAVEfmt '
                    or struct.unpack_from('<HHI', data, 20) != (1, 1, 16000)
                    or struct.unpack_from('<I', data, 40)[0] + 44 != total
                    or struct.unpack_from('<I', data, 4)[0] + 8 != total):
                raise RuntimeError('invalid WAV header/length: ' + name)
            with urllib.request.urlopen(base+f'&offset={total-2}', timeout=10) as response:
                if len(response.read()) != 2:
                    raise RuntimeError('unreadable WAV tail: ' + name)
            (self.output/(name+'.prefix')).write_bytes(data)
            checks.append({'file': name, 'bytes': total, 'scope': 'header, length, tail'})
        return checks

    def data(self, command, prefix):
        start = self.send(command)
        return json.loads(self.wait(start, '^' + re.escape(prefix))['line'][len(prefix):])

    def android(self, command):
        result = subprocess.run([self.args.adb, '-s', self.args.phone, 'shell', 'am', 'start',
            '-n', 'dev.gateway.calltest/.MainActivity', '--es', 'command', command],
            capture_output=True, text=True, encoding='utf8', timeout=20)
        if result.returncode:
            raise RuntimeError(result.stdout + result.stderr)

    def hfp(self, command):
        extra = ['--ez', 'call_media', 'true', '--ei', 'seconds', str(self.args.seconds+45),
                 '--ei', 'rate', '16000', '--ei', 'frequency', '0', '--es', 'session',
                 self.output.name, '--ei', 'volume_percent', '80'] if command == 'start' else []
        result = subprocess.run([self.args.adb, '-s', self.args.phone, 'shell', 'am', 'start',
            '-n', 'dev.gateway.hfptest/.MainActivity', '--es', 'command', command, *extra],
            capture_output=True, text=True, encoding='utf8', timeout=20)
        if result.returncode:
            raise RuntimeError(result.stdout + result.stderr)

    def phase(self, phase, timeout=20):
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            value = self.data('phone status', 'PHONE ')
            if value['fresh'] and value['phase'] == phase:
                return value
            time.sleep(.2)
        raise TimeoutError(f'phone phase {phase}')

    def run(self, args):
        self.args = args
        report = {'scope': 'SD circular retention and actual cloud summary; acoustic NOT_RUN',
                  'samples': [], 'result': 'FAIL'}
        started = False
        try:
            before = self.data('records status', 'RECORDS ')
            report['before'] = before
            if not before['mounted'] or not before['circular_enabled']:
                raise RuntimeError('card/circular storage unavailable')
            gateway = self.data('gateway status', 'GATEWAY ')
            report['gateway'] = gateway
            if not gateway['ready'] or not gateway['remote_fresh'] or gateway['remote_hfp'] != 3:
                raise RuntimeError('gateway/HFP unavailable')
            phone = self.data('phone status', 'PHONE ')
            if not phone['fresh'] or phone['phase'] not in (0, 4):
                raise RuntimeError('phone is busy')
            started = True
            self.android('incoming' if args.continuous_media else 'reference')
            active_phone = self.phase(3)
            if args.continuous_media:
                self.hfp('start')
                time.sleep(3)
            start = time.monotonic()
            while time.monotonic() - start < args.seconds:
                state = self.data('records status', 'RECORDS ')
                phone = self.phase(3, timeout=3)
                report['samples'].append({'elapsed': time.monotonic()-start, 'records': state,
                                          'phone': phone})
                if state['save'] == 'failed':
                    raise RuntimeError('recording failed')
                print('STORAGE_SAMPLE', round(time.monotonic()-start), state['free_bytes'],
                      state['recycled_records'], state['save'], flush=True)
                time.sleep(min(5, max(0, args.seconds-(time.monotonic()-start))))
            self.android('end')
            if args.continuous_media:
                self.hfp('stop')
            self.phase(4)
            end = time.monotonic() + 15
            while time.monotonic() < end:
                state = self.data('records status', 'RECORDS ')
                if (state['records'] and state['save'] in ('saved', 'incomplete')
                        and state['records'][0]['call_id'] == active_phone['call_id']
                        and (not before['records'] or
                             state['records'][0]['id'] != before['records'][0]['id'])):
                    break
                time.sleep(.3)
            else:
                raise TimeoutError('finalized recording')
            record_id = state['records'][0]['id']
            report['after'] = state
            report['record_id'] = record_id
            if args.expect_recycle and state['recycled_records'] <= before['recycled_records']:
                raise RuntimeError('call never crossed recycling threshold')
            end = time.monotonic() + args.summary_timeout
            while time.monotonic() < end:
                url = f'http://{args.host}/api/test/record-file?id={record_id}&file=meta.json'
                with urllib.request.urlopen(url, timeout=10) as response:
                    meta = json.load(response)
                report['metadata'] = meta
                if meta['summary_state'] == 'complete':
                    if meta.get('summary_model') != 'qwen3.8-flash' or not meta['summary']:
                        raise RuntimeError('wrong/empty summary model')
                    break
                if meta['summary_state'] == 'failed':
                    raise RuntimeError('cloud summary failed: ' + meta['error'])
                print('SUMMARY_WAIT', meta['summary_state'], flush=True)
                time.sleep(4)
            else:
                raise TimeoutError('actual cloud summary')
            if args.headers_only:
                report['wav_checks'] = self.headers(record_id)
            elif inspect(args.host, record_id, self.output/'record'):
                raise RuntimeError('record export/header/transcript validation')
            if not meta['audio_available'] or meta['dropped_frames'] or meta['text_drops']:
                raise RuntimeError('recording unavailable or storage queue drops')
            report['result'] = 'PASS'
        except Exception as error:
            report['error'] = str(error)
            raise
        finally:
            if started:
                try:
                    self.android('end')
                    if args.continuous_media:
                        self.hfp('stop')
                except Exception as error:
                    report['cleanup_error'] = str(error)
            (self.output/'result.json').write_text(json.dumps(report, ensure_ascii=False, indent=2),
                                                 encoding='utf8')
            self.timeline.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--monitor', default='http://127.0.0.1:7330')
    parser.add_argument('--host', required=True)
    parser.add_argument('--adb', required=True)
    parser.add_argument('--phone', required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--seconds', type=int, default=50)
    parser.add_argument('--summary-timeout', type=int, default=360)
    parser.add_argument('--expect-recycle', action='store_true')
    parser.add_argument('--headers-only', action='store_true',
                        help='For long calls, validate WAV headers/lengths/tails without full export')
    parser.add_argument('--continuous-media', action='store_true',
                        help='Use the long-running HFP app; buffered reference mode is limited to 60s')
    args = parser.parse_args()
    StorageBench(args.monitor, args.output).run(args)


if __name__ == '__main__':
    main()
