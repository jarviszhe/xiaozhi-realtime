"""Arm both diagnostic traces, run two phone questions, retain clock bounds/dumps.

Requires fresh COM3/COM5 monitoring on port 7336 and connected phone HFP.
The trace does not alter audio packets or interpret COLLECTED as acceptance.
"""
import argparse
import json
from pathlib import Path
import subprocess
import sys
import time
import urllib.request
from phone_packet_trace import parse as parse_trace, parse_page

ROOT = Path(__file__).resolve().parents[1]
p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--output',type=Path,required=True)
p.add_argument('--turns',type=int,choices=(2,4),default=2)
p.add_argument('--prompts',default='question-1.wav,question-2-pause620-20261130.wav')
p.add_argument('--monitor',default='http://127.0.0.1:7336')
args = p.parse_args()
out = args.output.resolve()
out.mkdir(exist_ok=False)
clocks = []


def api(action,body):
    request = urllib.request.Request(args.monitor+'/'+action,json.dumps(body).encode(),
                                     {'Content-Type':'application/json'})
    with urllib.request.urlopen(request,timeout=10) as response:
        return json.load(response)


def command(port,text):
    api('command',dict(port=port,command=text))


def tail(port,count=100):
    return api('tail',dict(port=port,count=count))


def calibrate(port):
    requested = time.time_ns()/1000
    command(port,'espnow trace clock')
    deadline = time.monotonic()+5
    while time.monotonic()<deadline:
        rows = [r for r in tail(port) if r['time']*1e6 >= requested and
                r['line'].startswith('MEDIA_CLOCK us=')]
        if rows:
            row = rows[0]
            sample = dict(port=port,request_host_us=requested,received_host_us=row['time']*1e6,
                          device_us=int(row['line'].split('=')[1]))
            clocks.append(sample)
            with (out/'clock-samples.jsonl').open('a',encoding='utf8') as f:
                f.write(json.dumps(sample)+'\n')
            return
        time.sleep(.02)
    raise TimeoutError('clock marker '+port)


report = dict(scope=__doc__,bench='NOT_RUN',dumps={},clock_calibration_complete=False)
armed = []
process = None
try:
    for port in ('COM3','COM5'):
        requested = time.time()
        command(port,'espnow trace start')
        armed.append(port)
        deadline = time.monotonic()+10
        while time.monotonic()<deadline:
            rows = [r for r in tail(port) if r['time']>=requested and
                    r['line'].startswith(('MEDIA_TRACE_ARM ','MEDIA_TRACE_ERROR '))]
            if rows:
                if not rows[-1]['line'].startswith('MEDIA_TRACE_ARM '):
                    raise RuntimeError(rows[-1]['line'])
                report[port+'_arm'] = rows[-1]
                break
            time.sleep(.05)
        else:
            raise TimeoutError('arm '+port)
    for _ in range(6):
        for port in armed:
            calibrate(port)
    command_line = [sys.executable,str(ROOT/'tools/phone_paired_latency_bench.py'),
        '--output',str(out/'bench'),'--turns',str(args.turns),'--prompts',args.prompts,
        '--gateway-port','COM5','--monitor',args.monitor]
    with (out/'bench.log').open('x',encoding='utf8') as log:
        process = subprocess.Popen(command_line,stdout=log,stderr=subprocess.STDOUT,cwd=ROOT)
        report['bench_pid'] = process.pid
        while process.poll() is None:
            for port in armed:
                calibrate(port)
            # Short sleeps keep the process observable and clock sampling bounded.
            until = time.monotonic()+5
            while process.poll() is None and time.monotonic()<until:
                time.sleep(.2)
        report['bench_exit_code'] = process.returncode
    result = json.loads((out/'bench/result.json').read_text(encoding='utf8'))
    report['bench'] = result['result']
    for _ in range(6):
        for port in armed:
            calibrate(port)
    report['clock_calibration_complete'] = True
finally:
    # A clock-query failure must not dump/stop a trace while its owned call is
    # still running. The benchmark owns hangup and media cleanup in its finally.
    if process is not None and process.poll() is None:
        report['bench_exit_code'] = process.wait(timeout=240)
    (out/'clock-calibration.json').write_text(json.dumps(clocks,indent=2),encoding='utf8')
    # Dump one port at a time and validate before releasing its frozen buffer.
    # Retain failed attempts verbatim; never repair missing packet identities.
    report['dump_attempts'] = {}
    for port in armed:
        report['dumps'][port] = 'INCOMPLETE'
        report['dump_attempts'][port] = []
        offset, assembled, complete = 0, [], False
        while not complete:
            valid = None
            for attempt in range(1, 4):
                requested = time.time()
                command(port, f'espnow trace page {offset} 64')
                deadline = time.monotonic() + 20
                while time.monotonic() < deadline:
                    rows = [r for r in tail(port, 12000) if r['time'] >= requested]
                    if any(r['line'].startswith(('MEDIA_TRACE_PAGE_END ', 'MEDIA_TRACE_ERROR '))
                           for r in rows):
                        break
                    time.sleep(.1)
                path = out / f'{port}-page-{offset}-attempt-{attempt}.jsonl'
                with path.open('x', encoding='utf8') as f:
                    for row in rows:
                        f.write(json.dumps(row, ensure_ascii=False) + '\n')
                try:
                    page = parse_page(rows)
                    if page['header']['offset'] != offset:
                        raise ValueError('unexpected diagnostic page offset')
                except (ValueError, KeyError, TypeError) as exc:
                    report['dump_attempts'][port].append(dict(offset=offset, attempt=attempt,
                                                            error=str(exc)))
                    continue
                report['dump_attempts'][port].append(dict(offset=offset, attempt=attempt,
                                                        result='VALIDATED'))
                valid = page
                assembled.extend(rows)
                break
            if valid is None:
                break
            offset = valid['end']['next']
            complete = bool(valid['end']['done'])
        if complete:
            path = out / (port + '-packets.jsonl')
            with path.open('x', encoding='utf8') as f:
                for row in assembled:
                    f.write(json.dumps(row, ensure_ascii=False) + '\n')
            try:
                parse_trace(path)
            except (ValueError, KeyError, TypeError) as exc:
                report['dump_attempts'][port].append(dict(error=str(exc)))
            else:
                report['dumps'][port] = 'COLLECTED'
        command(port, 'espnow trace free')
    (out/'capture.json').write_text(json.dumps(report,ensure_ascii=False,indent=2),encoding='utf8')
    print(json.dumps(report,ensure_ascii=False,indent=2),flush=True)

if report['bench'] != 'COLLECTED' or any(value != 'COLLECTED' for value in report['dumps'].values()):
    sys.exit(1)
