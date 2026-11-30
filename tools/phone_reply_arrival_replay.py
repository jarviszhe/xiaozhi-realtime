"""Replay gateway packet arrival times through the production reply reservoir.

This is a supply/buffering experiment, not an audio or RF acceptance test.
COMMIT is assumed at the first received frame (conservative for underflow).
DONE is assumed 50 ms after the last first reception. Sweep all 15 consumer
phases at 0.5 ms steps; the SCO consumer requests 120 samples every 7.5 ms.
Only explicitly selected, committed sequence ranges are replayed. Cancelled
and cleanup sequences remain excluded and are reported, never called loss.
"""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--trace', required=True, type=Path)
    p.add_argument('--range', action='append', required=True, dest='ranges',
                   help='committed sequence range, start:end exclusive')
    p.add_argument('--output', required=True, type=Path)
    p.add_argument('--cxx', default=os.environ.get('PHONE_AI_CXX', 'c++'))
    args = p.parse_args()
    packets = {}
    identities = set()
    for line in args.trace.read_text(encoding='utf8').splitlines():
        text = json.loads(line)['line']
        if not text.startswith('MEDIA_PACKET '):
            continue
        fields = {k: int(v) for k, v in re.findall(r'(\w+)=(\d+)', text)}
        if fields['dir'] != 0 or not fields.get('rx'):
            continue
        identities.add((fields['sid'], fields['gen']))
        packets[fields['seq']] = fields['r']
    if len(identities) != 1:
        raise ValueError('select a trace containing one received call generation')
    source = r'''
#include "phone_reply_stream.h"
#include <algorithm>
#include <cstdio>
#include <memory>
#include <utility>
#include <vector>
int main() {
  auto storage=std::make_unique<reply_storage_t>();
  unsigned cases=0;std::scanf("%u",&cases);
  for(unsigned k=0;k<cases;++k) {
    unsigned first=0,count=0;std::scanf("%u%u",&first,&count);
    std::vector<std::pair<long long,unsigned>> arrivals;
    for(unsigned i=0;i<count;++i){long long t=0;unsigned seq=0;std::scanf("%lld%u",&t,&seq);arrivals.emplace_back(t,seq);}
    std::sort(arrivals.begin(),arrivals.end());
    auto origin=arrivals.front().first;
    for(auto &a:arrivals)a.first-=origin;
    int16_t samples[320];for(auto &v:samples)v=1600;
    uint8_t payload[164],pcm[640],index=32;
    auto bytes=ima_adpcm_encode(samples,320,1,payload,sizeof(payload),&index);
    for(unsigned target:{600u,800u,1000u,1200u})for(unsigned phase=0;phase<7500;phase+=500) {
      reply_stream_t s{};reply_reset(&s,storage.get(),1,1,16000);
      reply_packet_t p{};p.session=1;p.generation=1;p.rate=16000;p.token=1;p.sequence=first;p.op=REPLY_BEGIN;
      if(!reply_accept(&s,&p,0))return 2;
      s.target_ms=target;p.op=REPLY_COMMIT;if(!reply_accept(&s,&p,0))return 3;
      size_t next=0;bool done=false;
      const auto end=arrivals.back().first+count*20000LL+3000000;
      for(long long t=phase;t<end;t+=7500) {
        while(next<arrivals.size() && arrivals[next].first<=t) {
          p.op=REPLY_AUDIO;p.sequence=arrivals[next].second;p.payload=payload;p.bytes=bytes;
          reply_accept(&s,&p,arrivals[next].first);++next;
        }
        if(!done && t>=arrivals.back().first+50000) {
          p.op=REPLY_DONE;p.sequence=first+count;p.payload=nullptr;p.bytes=0;
          done=reply_accept(&s,&p,t);
        }
        reply_pull(&s,pcm,120,t);
        if(reply_state(&s)&REPLY_DRAINED)break;
      }
      std::printf("%u %u %u %u %u %u %u\n",k,target,phase,s.first_delay_ms,s.underruns,s.played_samples,s.rejected);
    }
  }
}
'''
    selected = set()
    inputs = [str(len(args.ranges))]
    for text in args.ranges:
        first, end = map(int, text.split(':'))
        if not 0 < end-first <= 10000:
            raise ValueError('invalid range')
        rows = [(packets[seq], seq) for seq in range(first, end)]
        selected.update(range(first, end))
        inputs.append(f'{first} {end-first}')
        inputs.extend(f'{t} {seq}' for t, seq in rows)
    with tempfile.TemporaryDirectory() as folder:
        cpp, exe = Path(folder)/'replay.cc', Path(folder)/'replay.exe'
        cpp.write_text(source, encoding='utf8')
        subprocess.run([args.cxx, '-std=c++17', '-O2', '-Wall', '-Wextra', '-Werror',
                        '-I', str(ROOT/'main'), str(cpp), '-o', str(exe)], check=True)
        run = subprocess.run([str(exe)], input='\n'.join(inputs), text=True,
                             capture_output=True, check=True, timeout=60)
    results = []
    for line in run.stdout.splitlines():
        k, target, phase, delay, underruns, played, rejected = map(int, line.split())
        results.append(dict(sequence_range=args.ranges[k], target_ms=target,
                            consumer_phase_us=phase, first_delay_ms=delay,
                            underruns=underruns, played_samples=played, rejected=rejected))
    report = dict(scope=__doc__, source=str(args.trace.resolve()), rate=16000,
                  excluded_received_sequences=sorted(packets.keys()-selected), results=results)
    args.output.write_text(json.dumps(report, indent=2), encoding='utf8')
    for target in (600, 800, 1000, 1200):
        rows = [r for r in results if r['target_ms'] == target]
        print(json.dumps(dict(target_ms=target, cases=len(rows),
            max_underruns=max(r['underruns'] for r in rows),
            max_rejected=max(r['rejected'] for r in rows),
            first_delay_range_ms=[min(r['first_delay_ms'] for r in rows),
                                  max(r['first_delay_ms'] for r in rows)])))


if __name__ == '__main__':
    main()
