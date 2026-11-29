"""Run real phone playout with bursty cloud PCM and the fixed 20ms phone clock."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
CXX = os.environ.get("PHONE_AI_CXX") or shutil.which("c++") or shutil.which("g++")


@unittest.skipUnless(CXX, "requires a native C++ compiler (PHONE_AI_CXX)")
class PhoneAiPlayoutTests(unittest.TestCase):
    def test_unsent_speech_is_retained_until_submission_or_bounded_expiry(self):
        self.run_code(r'''
#include "phone_ai_audio.h"
#include "phone_media_submission.h"
#include <cassert>
#include <cstring>
#include <vector>
int main() {
    PhoneMediaSubmission pending;PhoneMediaSubmission::Storage storage{};
    uint8_t packet[672]{};
    assert(!pending.Hold(packet,sizeof(packet),0)); // no implicit allocation
    pending.Attach(&storage);
    for(unsigned i=0;i<sizeof(packet);++i)packet[i]=i;
    assert(pending.Hold(packet,sizeof(packet),0));
    assert(!pending.Hold(packet,1,1000)); // never overwrite unsent media
    packet[0]=99;
    assert(pending.data()[0]==0 && pending.bytes()==672);
    assert(!pending.Due(9999) && pending.Due(10000));
    pending.Failed(10000);assert(!pending.Due(19999) && pending.Due(20000));
    assert(!pending.Expired(79999) && pending.Expired(80000) && !pending.Due(80000));
    pending.Reset();assert(!pending.active() && !pending.Due(90000));
    assert(!pending.Hold(packet,673,100000) && !pending.active());
    // Actual PCM ring + 20ms clock. A 30ms transmit failure must not pop
    // another frame, reorder recording commits, pad PCM, or stop RX work.
    std::vector<int16_t> memory(480*4),source(480*4),actual;
    for(unsigned i=0;i<source.size();++i)source[i]=1+i;
    PhonePcmRing ring;ring.Attach(memory.data(),memory.size());
    assert(ring.Push(source.data(),source.size()));
    PhoneMediaClock clock;int16_t frame[480];unsigned received_iterations=0,attempts=0;
    for(int64_t now=0;now<200000;now+=10000) {
        ++received_iterations;
        if(pending.active()) {
            assert(!pending.Expired(now));
            if(pending.Due(now)) {
                ++attempts;
                if(now<30000)pending.Failed(now);
                else {
                    // Test packet holds a whole 20ms 16kHz frame (640 bytes).
                    std::memcpy(frame,pending.data(),640);
                    actual.insert(actual.end(),frame,frame+320);pending.Reset();
                }
            }
            continue;
        }
        if(ring.size() && clock.Due(now)) {
            assert(ring.Pop(frame,320)==320);clock.Sent(now);
            if(now==0)assert(pending.Hold(reinterpret_cast<const uint8_t*>(frame),640,now));
            else actual.insert(actual.end(),frame,frame+320);
        }
    }
    assert(attempts==3 && received_iterations==20 && actual==source && !pending.active());
    assert(pending.Hold(packet,10,300000));pending.Reset(); // call epoch cancellation
    assert(!pending.active());
    puts("PASS playout bounded media submission and exact PCM commits");
}
''')

    def test_initial_delivery_recovers_without_retaining_a_stale_high_target(self):
        self.run_code(r'''
#include "phone_ai_audio.h"
#include <cassert>
#include <cstdio>
#include <vector>
int main() {
    // An initial slow chunk is followed by catch-up. Keeping its maximum
    // target forever waits for another whole chunk despite a restored reserve.
    // Representative timing fixture; not an exact recording of a cloud trace.
    const int arrivals[]={0,570,900,1080,1530,1800,2070,2340,2610,2880,
                          3150,3420,3690,3960,4230,4500,4770,5040,5310,5580,5850};
    std::vector<int16_t> memory(24000*30),source(21*7680),actual;
    for(size_t i=0;i<source.size();++i)source[i]=1+i%30000;
    PhoneAiPlayout q;q.Attach(memory.data(),memory.size());q.Begin();
    unsigned chunk=0;int16_t out[480];
    for(int ms=0;ms<15000;ms+=10) {
        while(chunk<21 && arrivals[chunk]<=ms) {
            assert(q.Push(source.data()+chunk*7680,7680,int64_t(ms)*1000));
            if(++chunk==21)q.Finish();
        }
        if(ms%20==0) {
            auto before=q.stats().played;
            q.Pop(out,int64_t(ms)*1000);
            actual.insert(actual.end(),out,out+q.stats().played-before);
        }
        if(q.drained())break;
    }
    printf("initial catch-up start_ms=%u target_ms=%u underruns=%u\n",
           q.stats().first_play_delay_ms,q.target_ms(),q.stats().underruns);
    assert(q.stats().first_play_delay_ms<=1100);
    assert(q.stats().underruns==0 && q.stats().refill_frames==0);
    assert(q.drained() && actual==source);
    puts("PASS playout initial catch-up");
}
''')

    def test_small_startup_shortfall_does_not_wait_an_entire_cloud_chunk(self):
        self.run_code(r'''
#include "phone_ai_audio.h"
#include <cassert>
#include <cstdio>
#include <vector>
int main() {
    // The failed reopening had a 1304ms adaptive target but already held
    // 1280ms audio at ~970ms. Waiting for the next 320ms cloud chunk added
    // ~150ms just to cover a 24ms reserve shortfall.
    const int arrivals[]={0,492,770,970,1120,1480,1800,2100,2420,2700,
                          3020,3340,3660,3980,4300,4620,4940,5260,5580,5900,6220};
    std::vector<int16_t> memory(24000*30), source(21*7680), actual;
    for(size_t i=0;i<source.size();i++) source[i]=1+i%30000;
    PhoneAiPlayout q;q.Attach(memory.data(),memory.size());q.Begin();
    unsigned chunk=0;int16_t out[480];
    for(int ms=0;ms<15000;ms+=10) {
        while(chunk<21 && arrivals[chunk]<=ms) {
            assert(q.Push(source.data()+chunk*7680,7680,int64_t(ms)*1000));
            if(++chunk==21)q.Finish();
        }
        if(ms%20==0) {
            auto before=q.stats().played;
            q.Pop(out,int64_t(ms)*1000);
            actual.insert(actual.end(),out,out+q.stats().played-before);
        }
        if(q.drained())break;
    }
    printf("startup shortfall start_ms=%u target_ms=%u underruns=%u\n",
           q.stats().first_play_delay_ms,q.target_ms(),q.stats().underruns);
    assert(q.stats().first_play_delay_ms<=1000);
    assert(q.stats().underruns==0 && q.stats().refill_frames==0);
    assert(q.drained() && actual==source);
    puts("PASS playout startup shortfall");
}
''')

    def test_mid_reply_delivery_slowdown_preserves_speech_with_short_start(self):
        self.run_code(r'''
#include "phone_ai_audio.h"
#include <cassert>
#include <cstdio>
#include <vector>
int main() {
    // Representative of the real failed third reply: early 320ms chunks,
    // then slower arrival around its third second. No source packets removed.
    const int arrivals[]={0,220,650,980,1300,1630,2420,2740,2950,3160,
                          3560,3770,3980,4240,4930,5140,5350,5560,5770,5980,6190};
    std::vector<int16_t> memory(24000*30), source(21*7680), actual;
    for(size_t i=0;i<source.size();i++) source[i]=1+i%30000;
    PhoneAiPlayout q;q.Attach(memory.data(),memory.size());q.Begin();
    unsigned chunk=0;int16_t out[480];
    for(int ms=0;ms<15000;ms+=10) {
        while(chunk<21 && arrivals[chunk]<=ms) {
            assert(q.Push(source.data()+chunk*7680,7680,int64_t(ms)*1000));
            if(++chunk==21)q.Finish();
        }
        if(ms%20==0) {
            auto before=q.stats().played;
            q.Pop(out,int64_t(ms)*1000);
            actual.insert(actual.end(),out,out+q.stats().played-before);
        }
        if(q.drained())break;
    }
    printf("slowdown start_ms=%u underruns=%u refill_ms=%u played=%u\n",
           q.stats().first_play_delay_ms,q.stats().underruns,q.stats().refill_frames*20,q.stats().played);
    assert(q.stats().underruns==0 && q.stats().refill_frames==0);
    assert(q.stats().first_play_delay_ms<=1000);
    assert(q.drained() && actual==source);
    puts("PASS playout slowdown");
}
''')

    def test_bursts_slow_delivery_partial_tail_refill_and_reply_reset(self):
        code = r'''
#include "phone_ai_audio.h"
#include <cassert>
#include <cstdio>
#include <vector>
using Frame=PhoneAiPlayout::Frame;
void replay(int interval_ms, int chunk_samples, int total_samples, bool healthy) {
    std::vector<int16_t> storage(24000*30), source(total_samples), actual;
    for(int i=0;i<total_samples;i++) source[i]=1+i%30000;
    PhoneAiPlayout q; q.Attach(storage.data(),storage.size()); q.Begin();
    int next=0; int16_t output[480]; bool done=false; int starts=0;
    for(int ms=0;ms<30000;ms+=20) {
        if(next<total_samples && ms>=int(next/chunk_samples)*interval_ms) {
            int n=std::min(chunk_samples,total_samples-next);
            assert(q.Push(source.data()+next,n,int64_t(ms)*1000)); next+=n;
            if(next==total_samples) {q.Finish();done=true;}
        }
        auto before=q.stats().played;
        auto result=q.Pop(output,int64_t(ms)*1000);
        auto n=q.stats().played-before;
        if(result==Frame::Audio) {
            if(!before) starts=ms;
            actual.insert(actual.end(),output,output+n);
            for(unsigned i=n;i<480;i++) assert(output[i]==0);
        } else {
            assert(n==0); for(auto x:output) assert(x==0);
        }
        if(done && q.drained()) break;
    }
    assert(actual==source); // no samples lost, reordered or synthetic silence inside PCM
    assert(q.stats().tail_padding==(480-source.size()%480)%480);
    if(healthy) {assert(q.stats().underruns==0);assert(starts<=640);}
    else {assert(q.stats().underruns==0);assert(q.target_ms()>640);}
    printf("replay interval=%d start=%d underruns=%u refill_ms=%u target=%u\n",
        interval_ms,starts,q.stats().underruns,q.stats().refill_frames*20,q.target_ms());
}
int main() {
    replay(320,7680,111361,true);
    replay(460,7680,111361,false);
    const int base_frames=PhoneAiPlayout::kBaseMs/20;
    const int64_t base_us=PhoneAiPlayout::kBaseMs*1000;
    std::vector<int16_t> storage(50000), input(base_frames*480+1,1234);
    PhoneAiPlayout q; q.Attach(storage.data(),storage.size());q.Begin();
    assert(q.Push(input.data(),input.size(),0));
    int16_t out[480];
    for(int i=0;i<base_frames;i++)assert(q.Pop(out,i*20000)==Frame::Audio);
    assert(q.size()==1); // incomplete source frame must wait, not get consumed/padded
    assert(q.Pop(out,base_us)==Frame::Refill);
    assert(q.stats().underruns==1 && q.stats().tail_padding==0 && q.size()==1);
    assert(q.Push(input.data(),1000,base_us+60000));
    assert(q.Pop(out,base_us+80000)==Frame::Refill && q.size()==1001);
    q.Finish();
    for(int i=0;i<3;i++)assert(q.Pop(out,base_us+100000+i*20000)==Frame::Audio);
    assert(q.drained() && q.stats().played==input.size()+1000 && q.stats().tail_padding==439);
    assert(q.Pop(out,base_us+180000)==Frame::Idle);
    q.Begin(); // new response clears the old frame, completion and timing
    assert(!q.drained() && q.stats().played==0 && q.target_ms()==PhoneAiPlayout::kBaseMs);
    assert(q.Push(input.data(),320,1000000));q.Finish();
    assert(q.Pop(out,1000000)==Frame::Audio && out[0]==1234 && out[319]==1234 && out[320]==0);
    assert(q.drained());
    q.Begin();assert(!q.Push(input.data(),storage.size()+1,0));assert(q.size()==0);
    q.Reset();assert(q.Pop(out,0)==Frame::Idle && !q.Push(input.data(),10,0));
    puts("PASS playout continuity and lifecycle");
}
'''
        self.run_code(code)

    def test_abort_stops_audio_preserves_evidence_and_does_not_leak_to_new_reply(self):
        self.run_code(r'''
#include "phone_ai_audio.h"
#include <cassert>
#include <cstdio>
#include <vector>
int main() {
    std::vector<int16_t> memory(24000*30),pcm(24000,1234);
    PhoneAiPlayout q;q.Attach(memory.data(),memory.size());q.Begin();
    assert(q.Push(pcm.data(),pcm.size(),1000000));
    int16_t out[480];assert(q.Pop(out,1400000)==PhoneAiPlayout::Frame::Audio);
    const auto before=q.stats();
    q.Abort();assert(q.size()==0);
    assert(q.stats().received==before.received && q.stats().played==before.played);
    assert(q.stats().first_play_delay_ms==before.first_play_delay_ms);
    assert(q.Pop(out,1420000)==PhoneAiPlayout::Frame::Idle);
    for(auto v:out)assert(v==0);
    assert(!q.Push(pcm.data(),480,1440000));
    assert(memory[0]==1234 && memory[pcm.size()-1]==1234);
    q.Abort();assert(q.stats().received==before.received);
    q.Begin();assert(q.size()==0 && q.stats().received==0 && q.stats().played==0);
    assert(q.Pop(out,2000000)==PhoneAiPlayout::Frame::Idle);
    puts("PASS playout abort preserves diagnostic PCM, clears pending audio");
}
''')

    def test_time_diverse_media_copies_recover_bursts_and_clear_call_history(self):
        self.run_code(r'''
#include "phone_media_redundancy.h"
#include <array>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <set>
int main() {
    PhoneMediaRedundancy r;
    PhoneMediaRedundancy::Storage memory;
    r.Attach(&memory);
    std::set<uint32_t> repaired, baseline;
    unsigned copies=0;
    // 80ms contiguous erasures in each 500ms period, then isolated loss.
    // A copy has an independent transmission time but identical wire bytes.
    for(uint32_t tick=0;tick<100;++tick) {
        const bool lost=tick%25<4 || tick%25==15;
        std::array<uint8_t,196> packet{};
        for(unsigned j=0;j<packet.size();++j)packet[j]=uint8_t(tick+j);
        if(!lost){baseline.insert(tick);repaired.insert(tick);}
        for(uint32_t delay:{3u,6u}) {
            auto* p=r.Find(tick-delay,int64_t(tick)*20000);
            if(!p)continue;
            assert(p->bytes==packet.size());
            for(unsigned j=0;j<packet.size();++j)assert(p->data[j]==uint8_t(p->sequence+j));
            if(!lost)repaired.insert(p->sequence);
            ++copies;
        }
        assert(r.Remember(tick,packet.data(),packet.size(),int64_t(tick)*20000));
    }
    assert(baseline.size()<94 && copies<=200);
    for(uint32_t n=0;n<94;++n)assert(repaired.count(n));
    // Stalled tasks must not replay expired speech; invalid inputs do not
    // consume a slot. Epoch reset prevents a previous call from leaking.
    assert(!r.Find(99,99*20000-1));
    assert(!r.Find(99,99*20000+180001));
    uint8_t data[197]{};
    assert(!r.Remember(100,data,sizeof(data),2000000));
    assert(r.Find(99,2000000));
    r.Reset();assert(!r.Find(99,2000000));
    for(uint32_t i=0;i<7;++i)assert(r.Remember(UINT32_MAX-3+i,data,32,3000000+i*20000));
    assert(r.Find(UINT32_MAX-3,3120000));assert(r.Find(2,3120000));
    r.Attach(nullptr);assert(!r.Find(2,3120000));assert(!r.Remember(1,data,32,3200000));
    puts("PASS playout time-diverse repair, wire identity and epoch reset");
}
''')

    def run_code(self, code):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            source, exe = path / "test.cc", path / "test.exe"
            source.write_text(code, encoding="utf8")
            command = [CXX]
            if Path(CXX).name.lower() in ("zig", "zig.exe"):
                command += ["c++"]
            build = subprocess.run(command + ["-std=c++17", "-O2", "-UNDEBUG", "-Wall",
                "-Wextra", "-Werror", "-I", str(ROOT / "main"), str(source), "-o", str(exe)],
                capture_output=True, text=True, timeout=180)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(exe)], capture_output=True, text=True, timeout=15)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("PASS playout", result.stdout)


if __name__ == "__main__":
    unittest.main()
