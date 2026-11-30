"""Compile the firmware timing state; silent/failed/stale sends cannot move it."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
CXX = os.environ.get('PHONE_AI_CXX') or shutil.which('c++')


@unittest.skipUnless(CXX, 'requires native C++ compiler')
class RealtimeReplyLatencyTests(unittest.TestCase):
    def test_endpoints_thresholds_turn_isolation_and_first_packet_latch(self):
        code = r'''
#include "realtime/reply_latency.h"
#include <cassert>
#include <cstdio>
int main() {
    const uint8_t zero[]={0,0,0,0}, negative[]={0,128,0,128};
    const uint8_t level100[]={100,0,156,255}, malformed[]={1};
    assert(!RealtimeReplyLatency::VoiceMask(zero,sizeof(zero)));
    assert(RealtimeReplyLatency::VoiceMask(level100,sizeof(level100))==3);
    assert(RealtimeReplyLatency::VoiceMask(negative,sizeof(negative))==15);
    assert(!RealtimeReplyLatency::VoiceMask(malformed,sizeof(malformed)));
    RealtimeReplyLatency t;RealtimeReplyLatency::Snapshot s;
    auto first=t.Begin();t.Sent(first,15,true,1000000);
    t.Sent(first,0,true,2000000); // trailing silence does not reset start
    t.Sent(first,15,false,2100000); // failed write is not submitted audio
    t.SpeechStopped(2200000);t.Created(2300000);
    assert(t.FirstAudio(3000000,3010000,s));
    assert(s.last_voice_us[1]==1000000 && s.vad_us==2200000);
    assert(s.first_audio_us-s.last_voice_us[1]==2000000);
    assert(s.created_us==2300000 && s.decoded_us==3010000);
    t.Sent(first,15,true,3100000); // later data cannot rewrite first-reply snapshot
    assert(!t.FirstAudio(3300000,3310000,s));
    // A short continuation can finish before its speech_started arrives.
    // Cancelling the held reply must recover that already submitted endpoint.
    t.Sent(first,3,true,3200000);
    t.Sent(first,15,false,3400000);
    t.Sent(first,0,true,3500000);
    t.ContinueInput();t.SpeechStopped(3600000);t.Created(3700000);
    assert(t.FirstAudio(4000000,4010000,s));
    assert(s.last_voice_us[0]==3200000 && s.last_voice_us[1]==3200000);
    assert(s.last_voice_us[2]==3100000 && s.last_voice_us[3]==3100000);
    t.Sent(first,15,true,4020000);
    auto second=t.Begin();
    t.Sent(first,15,true,4000000); // late completion from previous turn
    t.Created(4100000);assert(t.FirstAudio(4200000,4210000,s));
    assert(s.turn==second && !s.last_voice_us[1] && !s.vad_us);
    t.ContinueInput();t.Created(4300000);assert(t.FirstAudio(4400000,4410000,s));
    assert(!s.last_voice_us[1]); // Begin must discard old pending endpoints too
    t.Begin();t.Stop();t.Created(5000000);
    assert(!t.FirstAudio(6000000,6010000,s)); // closed connection
    puts("PASS reply timing endpoints and isolation");
}
'''
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory)/'timing.cc'
            exe = Path(directory)/'timing.exe'
            source.write_text(code)
            compiler = [CXX]
            if Path(CXX).name.lower() in ('zig','zig.exe'):
                compiler += ['c++']
            result = subprocess.run(compiler+['-std=c++17','-O2','-UNDEBUG','-Wall','-Wextra','-Werror',
                '-I',str(ROOT/'main'),str(source),'-o',str(exe)],capture_output=True,text=True,timeout=180)
            self.assertEqual(result.returncode,0,result.stdout+result.stderr)
            result = subprocess.run([str(exe)],capture_output=True,text=True,timeout=10)
            self.assertEqual(result.returncode,0,result.stdout+result.stderr)
            self.assertIn('PASS reply timing',result.stdout)
