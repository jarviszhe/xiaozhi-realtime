"""Paired phone/S3 frame timing, with optional gateway serial; no acoustic acceptance."""
import argparse
import json
from pathlib import Path
import sys
import time
import uuid

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT/'tools'))
import phone_ai_bench as b
from phone_reply_latency import analyze, validate_session

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--output', type=Path, required=True)
parser.add_argument('--turns', type=int, default=4)
parser.add_argument('--monitor', default='http://127.0.0.1:7336')
parser.add_argument('--prompts', default='question-1.wav,question-2.wav')
parser.add_argument('--gateway-port', help='Capture this gateway port through the same monitor')
parser.add_argument('--turn-interval', type=float, default=14, help='Minimum seconds between prompts')
args = parser.parse_args()
if not 1 <= args.turns <= 20:
    parser.error('--turns must be between 1 and 20')
if not 14 <= args.turn_interval <= 60:
    parser.error('--turn-interval must be between 14 and 60')
PROMPTS = args.prompts.split(',')
OUT = args.output.resolve()
OUT.mkdir(exist_ok=False)
# Several captures use an output subdirectory named "bench". Android refuses
# to overwrite a session directory, so that basename is not a session identity.
PHONE_SESSION = 'paired-' + uuid.uuid4().hex
PHONE_FOLDER = '/sdcard/Android/data/dev.gateway.hfptest/files/' + PHONE_SESSION
b.ADB = Path(r'D:/work/Bluetooth-gateway/artifacts/android-tools/platform-tools/adb.exe')
b.SERIAL = 'TPE9X18C17W07990'
b.MONITOR = args.monitor
report = {'scope': 'phone AudioTrack write completion to AudioRecord read completion; frame timing diagnostic',
          'gateway_independent_serial': 'REQUESTED' if args.gateway_port else 'NOT_REQUESTED',
          'acoustic_acceptance': 'NOT_VERIFIED', 'carrier_call': 'NOT_TESTED',
          'phone_session': PHONE_SESSION, 'turns': []}
owns = media = restore_auto = False
started = time.time()

def log(kind, **data):
    row = dict(kind=kind, time=time.time(), **data)
    with (OUT/'bench.jsonl').open('a', encoding='utf8') as f:
        f.write(json.dumps(row, ensure_ascii=False)+'\n')
    print(json.dumps(row, ensure_ascii=False), flush=True)

def drained():
    return [row for row in b.api('tail', {'port':'COM3','count':12000})
            if row['time'] >= started and 'AI_PLAYOUT state=0 ' in row['line']
            and 'received=0 ' not in row['line']]

try:
    b.require_android()
    if b.phone_status()['phase'] not in (0, 4):
        raise RuntimeError('Another call is active')
    report['gateway_before'] = b.last_gateway()
    if not report['gateway_before']['ready'] or not report['gateway_before']['remote_fresh']:
        raise RuntimeError('Wireless gateway is not ready')
    if report['gateway_before']['remote_hfp'] != 3:
        raise RuntimeError('HFP service connection is not complete; do not start a call yet')
    if args.gateway_port:
        b.command('status', args.gateway_port)
        b.command('wifi status', args.gateway_port)
    if not b.phone_status()['flags'] & 1:
        restore_auto = True
        b.set_auto_answer(True)
    owns = True
    b.action('calltest', 'incoming')
    deadline = time.monotonic()+35
    while time.monotonic() < deadline:
        state, gateway = b.last_ui(), b.last_gateway()
        if ' ai=3 ' in state and gateway['remote_fresh'] and gateway['remote_sco'] in (2, 3):
            break
        time.sleep(.5)
    else:
        raise TimeoutError('New call did not establish AI listening and SCO')
    for service in ('audio', 'media.audio_policy', 'telecom'):
        (OUT/('android-'+service+'.txt')).write_text(b.adb('shell','dumpsys',service),encoding='utf8')
    media = True
    b.action('hfptest','start','--ez','call_media','true','--ez','frame_timing','true',
             '--ei','seconds',str(int(max(200,args.turns*max(35,args.turn_interval)+40))),'--ei','rate','16000','--ei','frequency','0',
             '--es','session',PHONE_SESSION,'--ei','volume_percent','80')
    deadline = time.monotonic()+10
    while time.monotonic() < deadline:
        try:
            raw = b.adb('shell','cat',PHONE_FOLDER+'/events.jsonl')
        except RuntimeError:
            time.sleep(.2)
            continue
        events = [json.loads(line) for line in raw.splitlines() if line.strip()]
        if validate_session(events, PHONE_SESSION):
            report['phone_media_started'] = True
            break
        time.sleep(.2)
    else:
        raise TimeoutError('New phone media session did not start')
    log('media_started', ui=state)
    time.sleep(3)
    for index in range(args.turns):
        prompt = PROMPTS[index%len(PROMPTS)]
        prior = len(drained())
        prompt_start = time.monotonic()
        b.action('hfptest','speak','--es','wav',prompt)
        report['turns'].append(dict(index=index,prompt=prompt,time=time.time()))
        log('prompt',index=index,prompt=prompt)
        time.sleep(12)
        deadline = time.monotonic()+25
        while time.monotonic() < deadline:
            state = b.last_ui()
            if ' ai=6 ' in state:
                raise RuntimeError('Cloud session failed: '+state)
            if ' ai=3 ' in state and len(drained()) > prior:
                break
            time.sleep(.5)
        else:
            raise TimeoutError('No completed reply for turn '+str(index))
        log('reply_drained',index=index,ui=state)
        time.sleep(max(2, args.turn_interval-(time.monotonic()-prompt_start))
                   if index+1 < args.turns else 2)
    report['transcripts'] = b.transcripts()
    report['gateway_after'] = b.last_gateway()
    b.command('phone ai stats')
    report['result'] = 'COLLECTED'
except Exception as exc:
    report.update(result='FAIL', error=str(exc))
    log('error', error=str(exc))
finally:
    if owns:
        try:
            b.action('calltest','end')
            time.sleep(3)
        except Exception as exc:
            report['hangup_error'] = str(exc)
    if media:
        try:
            b.action('hfptest','stop')
            time.sleep(3)
            report['pull'] = b.adb('pull',PHONE_FOLDER,str(OUT/'phone'))
            events = [json.loads(line) for line in (OUT/'phone/events.jsonl').read_text(encoding='utf8').splitlines()]
            if not validate_session(events, PHONE_SESSION):
                raise RuntimeError('Pulled phone recording never started')
            phone_timing = analyze(OUT/'phone', expected_session=PHONE_SESSION)
            if len(phone_timing['turns']) != len(report['turns']) or not report['turns']:
                raise RuntimeError('Phone stimulus count does not match this benchmark')
            report['phone_recording_session_verified'] = True
        except Exception as exc:
            report['media_cleanup_error'] = str(exc)
            report['result'] = 'FAIL'
    if restore_auto:
        try:
            b.set_auto_answer(False)
        except Exception as exc:
            report['restore_error'] = str(exc)
    report['serial'] = b.api('tail', {'port':'COM3','count':12000})
    report['serial'] = [row for row in report['serial'] if row['time'] >= started]
    if args.gateway_port:
        try:
            rows = b.api('tail', {'port':args.gateway_port,'count':12000})
            report['gateway_serial'] = [row for row in rows if row['time'] >= started]
            report['gateway_independent_serial'] = 'CAPTURED' if report['gateway_serial'] else 'EMPTY'
        except Exception as exc:
            report['gateway_independent_serial'] = 'ERROR'
            report['gateway_capture_error'] = str(exc)
    try:
        report['after_ui'] = b.last_ui()
        report['after_phone'] = b.phone_status()
    except Exception as exc:
        report['after_status_error'] = str(exc)
    (OUT/'result.json').write_text(json.dumps(report,ensure_ascii=False,indent=2),encoding='utf8')
    log('finished',result=report['result'])

if report['result'] != 'COLLECTED':
    sys.exit(1)

