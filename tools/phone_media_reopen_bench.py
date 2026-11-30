"""Check ten local Android/HFP call reopen cycles and empty reply queues.

This covers media negotiation and cleanup, not carrier calls or speech quality.
Requires the paired monitor; retains both fresh serial logs for every cycle.
"""
import argparse
import json
from pathlib import Path
import re
import time
import phone_ai_bench as b


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--output', required=True, type=Path)
    p.add_argument('--monitor', default='http://127.0.0.1:7336')
    args = p.parse_args()
    args.output.mkdir(exist_ok=False)
    b.MONITOR = args.monitor
    b.ADB = Path('D:/work/Bluetooth-gateway/artifacts/android-tools/platform-tools/adb.exe')
    b.SERIAL = 'TPE9X18C17W07990'
    report = dict(scope=__doc__, result='FAIL', rounds=[])
    started = time.time()
    owns = restore_auto = False

    def stats():
        sent = b.command('phone ai stats')['time']
        deadline = time.monotonic()+5
        while time.monotonic() < deadline:
            for row in reversed(b.api('tail', dict(port='COM3', count=100))):
                if row['time'] >= sent and row['line'].startswith('AI_PLAYOUT active='):
                    return {k: int(v) for k, v in re.findall(r'(\w+)=(\d+)', row['line'])}
            time.sleep(.1)
        raise TimeoutError('fresh AI statistics')

    try:
        b.require_android()
        phone = b.phone_status()
        if not phone['fresh'] or phone['phase'] not in (0, 4):
            raise RuntimeError('another call is active or phone is stale')
        if not phone['flags'] & 1:
            restore_auto = True
            b.set_auto_answer(True)
        for i in range(10):
            owns = True
            b.action('calltest', 'incoming')
            deadline = time.monotonic()+35
            while time.monotonic() < deadline:
                gateway, ui = b.last_gateway(), b.last_ui()
                if (gateway['remote_fresh'] and gateway['remote_sco'] == 3 and
                    gateway['remote_rate'] == 16000 and ' ai=3 ' in ui):
                    break
                time.sleep(.3)
            else:
                raise TimeoutError('16 kHz listening cycle '+str(i+1))
            audio = stats()
            if not audio['active'] or any(audio[k] for k in ('received', 'played', 'queued_ms')):
                raise RuntimeError('nonempty fresh reply queue '+str(audio))
            active_phone = b.phone_status()
            b.action('calltest', 'end')
            deadline = time.monotonic()+15
            while time.monotonic() < deadline:
                ended, queue = b.phone_status(), stats()
                gateway_after = b.last_gateway()
                if ended['phase'] == 4 and not queue['active'] and gateway_after['remote_sco'] == 0:
                    break
                time.sleep(.3)
            else:
                raise TimeoutError('clean hangup cycle '+str(i+1))
            owns = False
            row = dict(cycle=i+1, call_id=active_phone['call_id'],
                       gateway=gateway, initial_audio=audio, after_gateway=gateway_after)
            report['rounds'].append(row)
            print('REOPEN', i+1, '16k=1 empty_queue=1 clean_hangup=1', flush=True)
            time.sleep(1)
        report['result'] = 'PASS'
    except Exception as exc:
        report['error'] = str(exc)
    finally:
        if owns:
            b.action('calltest', 'end')
        if restore_auto:
            b.set_auto_answer(False)
        for port in ('COM3', 'COM5'):
            rows = [r for r in b.api('tail', dict(port=port, count=12000)) if r['time'] >= started]
            (args.output/('serial-'+port+'.jsonl')).write_text(
                ''.join(json.dumps(r, ensure_ascii=False)+'\n' for r in rows), encoding='utf8')
        report.update(start=started, end=time.time())
        (args.output/'result.json').write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding='utf8')
        print(report['result'], report.get('error', ''), flush=True)
    return report['result'] != 'PASS'


if __name__ == '__main__':
    raise SystemExit(main())
