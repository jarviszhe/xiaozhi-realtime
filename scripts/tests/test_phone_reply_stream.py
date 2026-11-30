"""Exercise the actual wireless reply sender/receiver with independent clocks."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
CXX = os.environ.get('PHONE_AI_CXX') or shutil.which('c++')

@unittest.skipUnless(CXX, 'requires native C++ compiler')
class PhoneReplyStreamTests(unittest.TestCase):
    def test_staging_retransmission_flow_control_clocks_and_session_isolation(self):
        source = r'''
#include "phone_reply_sender.h"
#include "phone_ai_audio.h"
#include <cassert>
#include <vector>
#include <array>
#include <cstdio>
#include <memory>

int main() {
  auto storage=std::make_unique<reply_storage_t>();
  auto history=std::make_unique<PhoneReplySender::Storage>();
  for(unsigned rate:{8000u,16000u}) {
    reply_stream_t r{};reply_reset(&r,storage.get(),123,7,rate);
    PhoneReplySender s;s.Attach(history.get());s.Reset(123,7,rate);
    const uint32_t base=UINT32_MAX-100;
    s.Begin(41,base,1000000);
    uint8_t wire[208], bad[208], pcm[640];
    int16_t input[320];for(unsigned i=0;i<320;++i)input[i]=(i%40)*100-2000;
    auto deliver=[&](const uint8_t* w,size_t n,int64_t t) {
      reply_packet_t p{};assert(reply_parse(w,n,&p));return reply_accept(&r,&p,t);
    };
    auto feedback=[&](int64_t t) {
      reply_packet_t p{};p.op=REPLY_STATUS;p.session=123;p.generation=7;p.rate=rate;
      p.token=r.token;p.sequence=r.received_next;p.value=r.play_next;
      p.detail=reply_state(&r)|(r.queued_samples/(rate/50)<<16);
      auto n=reply_encode(&p,wire,sizeof(wire));assert(s.Accept(wire,n,t));
    };
    size_t n=s.Control(wire,sizeof(wire),true,false,false,1000000);
    assert(n==40 && deliver(wire,n,1000000));feedback(1000000);
    std::vector<uint8_t> reference;
    uint8_t index=32;
    // Lose an initial packet, and deliver later packets before its retry.
    std::array<uint8_t,208> lost{};size_t lost_bytes=0;
    for(unsigned frame=0;frame<16;++frame) {
      n=s.Audio(input,wire,sizeof(wire),&index,1010000+frame*1000);
      assert(n>40);
      uint8_t decoded[640];assert(ima_adpcm_decode(wire+40,n-40,rate/50,decoded,sizeof(decoded)));
      reference.insert(reference.end(),decoded,decoded+rate/50*2);
      if(frame==0) {lost_bytes=n;memcpy(lost.data(),wire,n);}
      else assert(deliver(wire,n,1010000+frame*1000));
    }
    assert(!s.CanSend(1100000)); // bounded unacknowledged history
    assert(!reply_pull(&r,pcm,rate==16000?120:60,1100000));
    for(auto byte:pcm) (void)byte;
    assert(r.played_samples==0); // staged data cannot speak
    auto retry=s.Retry(1100000);assert(retry && retry->bytes==lost_bytes);
    assert(!memcmp(retry->wire,lost.data(),lost_bytes));
    assert(deliver(retry->wire,retry->bytes,1100000));feedback(1100000);
    assert(s.CanSend(1100000) && r.received_next==base+16);
    // A short completed reply starts below the normal reservoir target.
    n=s.Control(wire,sizeof(wire),false,true,false,1200000);
    assert(deliver(wire,n,1200000));feedback(1200000);
    n=s.Control(wire,sizeof(wire),false,true,false,1300000);
    assert(deliver(wire,n,1300000));feedback(1300000);
    std::vector<uint8_t> actual;
    for(int64_t t=1300000;t<3000000 && !(reply_state(&r)&REPLY_DRAINED);t+=7500) {
      const auto count=reply_pull(&r,pcm,rate==16000?120:60,t);
      actual.insert(actual.end(),pcm,pcm+count*2);
    }
    assert(actual==reference && r.underruns==0);
    feedback(3000000);assert(s.drained());
    // Duplicate BEGIN/DONE cannot replay a completed reply.
    reply_packet_t p{};p.op=REPLY_BEGIN;p.session=123;p.generation=7;p.rate=rate;
    p.token=41;p.sequence=base;assert(reply_accept(&r,&p,3100000));
    assert(!reply_pull(&r,pcm,120,3100000));
    // Cancellation after data was sent, but before COMMIT, stays silent.
    s.Begin(42,base+32,3200000);
    n=s.Control(wire,sizeof(wire),true,false,false,3200000);assert(deliver(wire,n,3200000));
    feedback(3200000);n=s.Audio(input,wire,sizeof(wire),&index,3210000);
    assert(deliver(wire,n,3210000));
    n=s.Control(wire,sizeof(wire),true,false,true,3300000);assert(deliver(wire,n,3300000));
    assert(!reply_pull(&r,pcm,120,3300000));
    p.op=REPLY_COMMIT;p.token=42;p.sequence=base+32;
    assert(!reply_accept(&r,&p,3400000)); // late commit cannot undo cancellation
    p.op=REPLY_BEGIN;p.token=41;p.sequence=base;
    assert(!reply_accept(&r,&p,3400000)); // older reply cannot replace new reply
    p.token=43;p.generation=8;
    assert(!reply_accept(&r,&p,3400000)); // new/old media generations are isolated
    // Malformed/truncated/oversized frames are rejected before copying PCM.
    memcpy(bad,lost.data(),lost_bytes);
    reply_packet_t parsed{};assert(!reply_parse(bad,lost_bytes-1,&parsed));
    bad[5]=1;assert(!reply_parse(bad,lost_bytes,&parsed));
    assert(!reply_parse(bad,4,&parsed));
  }
  // Five minutes: 7.5 ms consumer, bursty cloud source, occasional packet loss,
  // 350 ms delivery stalls, repeated ACKs, bounded backpressure. Compare every
  // delivered sample against independently decoded transmitted frames.
  reply_stream_t r{};reply_reset(&r,storage.get(),555,9,16000);
  PhoneReplySender s;s.Attach(history.get());s.Reset(555,9,16000);s.Begin(1,0,1000000);
  std::vector<int16_t> source_memory(24000*30), chunk(24000*2,1700);
  PhoneAiPlayout source;source.Attach(source_memory.data(),source_memory.size());source.Begin();source.Hold();
  uint8_t wire[208],pcm[640],index=32;int16_t frame[480],converted[320];
  PhoneRateConverter fir;assert(fir.Configure(24000,16000));
  uint32_t supplied=0;const uint32_t total=24000*300;
  std::vector<uint8_t> expected,actual;
  uint32_t dropped=UINT32_MAX;
  for(int64_t t=1000000;t<310000000;t+=2500) {
    if((t-1000000)%80000==0 && supplied<total && source.size()<24000*4) {
      unsigned count=std::min<uint32_t>(3840,total-supplied);
      assert(source.Push(chunk.data(),count,t));supplied+=count;
      if(supplied==total)source.Finish();
    }
    if((t-1000000)%10000==0) {
      const bool stalled=t%17000000>=8000000 && t%17000000<8350000;
      auto n=s.Control(wire,sizeof(wire),t<1800000,source.drained(),false,t);
      reply_packet_t p{};
      if(n && !stalled){assert(reply_parse(wire,n,&p));assert(reply_accept(&r,&p,t));}
      for(unsigned burst=0;burst<4 && s.CanSend(t);++burst) {
        if(source.PopForward(frame,t)!=PhoneAiPlayout::Frame::Audio)break;
        assert(fir.Process(frame,480,converted,320));
        n=s.Audio(converted,wire,sizeof(wire),&index,t);assert(n);
        uint8_t decoded[640];assert(ima_adpcm_decode(wire+40,n-40,320,decoded,sizeof(decoded)));
        expected.insert(expected.end(),decoded,decoded+640);
        assert(reply_parse(wire,n,&p));
        if(!stalled && (p.sequence%97!=5 || p.sequence==dropped))assert(reply_accept(&r,&p,t));
        else dropped=p.sequence;
      }
      if(auto retry=s.Retry(t);retry && !stalled) {
        assert(reply_parse(retry->wire,retry->bytes,&p));assert(reply_accept(&r,&p,t));
      }
      if(!stalled) {
        p={};p.op=REPLY_STATUS;p.session=555;p.generation=9;p.rate=16000;
        p.token=r.token;p.sequence=r.received_next;p.value=r.play_next;p.detail=reply_state(&r)|(r.queued_samples/320<<16);
        n=reply_encode(&p,wire,sizeof(wire));assert(s.Accept(wire,n,t));
      }
    }
    if((t-1000000)%7500==0) {
      const auto count=reply_pull(&r,pcm,120,t);actual.insert(actual.end(),pcm,pcm+count*2);
    }
    if(s.drained())break;
    assert(!s.failed(t));
    assert(r.queued_samples<=REPLY_SLOTS*320);
  }
  assert(s.drained() && source.stats().received==total && source.stats().played==total);
  assert(expected==actual && r.underruns==0 && r.rejected==0);
  std::printf("PASS five minutes samples=%u first_delay_ms=%u underruns=%u duplicates=%u\n",r.played_samples,r.first_delay_ms,r.underruns,r.duplicate);
}
'''
        with tempfile.TemporaryDirectory() as folder:
            source_path = Path(folder)/'reply.cc'
            exe = Path(folder)/'reply.exe'
            source_path.write_text(source,encoding='utf8')
            build = subprocess.run([CXX,'-std=c++17','-O2','-UNDEBUG','-Wall','-Wextra','-Werror',
                '-I',str(ROOT/'main'),str(source_path),'-o',str(exe)],
                capture_output=True,text=True,timeout=180)
            self.assertEqual(build.returncode,0,build.stdout+build.stderr)
            run = subprocess.run([str(exe)],capture_output=True,text=True,timeout=90)
            self.assertEqual(run.returncode,0,run.stdout+run.stderr)

if __name__ == '__main__':
    unittest.main()
