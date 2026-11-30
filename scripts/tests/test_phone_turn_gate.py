"""Exercise the actual phone continuation gate with its bounded PCM source."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
CXX = os.environ.get('PHONE_AI_CXX') or shutil.which('c++')


@unittest.skipUnless(CXX, 'requires native C++ compiler')
class PhoneTurnGateTests(unittest.TestCase):
    def test_continuation_never_emits_speculative_pcm_and_seal_is_final(self):
        code = r'''
#include "realtime/phone_turn_gate.h"
#include "realtime/response_tracker.h"
#include "realtime/reply_latency.h"
#include "phone_ai_audio.h"
#include <cassert>
#include <vector>
int main() {
    PhoneTurnGate g;
    assert(!g.AcceptsReply());
    assert(g.SpeechStarted());
    assert(!g.AcceptsReply());
    g.SpeechStopped(1200000);
    assert(g.AcceptsReply());
    assert(!g.CanRelease(1999999,true));
    assert(!g.CanRelease(2000000,false)); // zero audio cannot seal the question
    assert(!g.CanRelease(9000000,false));
    assert(g.CanRelease(2000000,true));
    // A 620 ms pause resumes before the protected 800 ms boundary.
    assert(g.SpeechStarted());
    assert(!g.CanRelease(3000000,true));
    assert(!g.AcceptsReply()); // a late response.created cannot become playable
    g.SpeechStopped(3000000);
    assert(!g.CanRelease(3799999,true));
    assert(g.CanRelease(3800000,true));
    g.Seal();
    assert(!g.SpeechStarted()); // half duplex after release remains explicit
    assert(!g.CanRelease(9000000,true));
    g.Reset();
    assert(g.SpeechStarted());

    // Reproduce hardware ordering: resumed PCM arrived, but speech_started
    // trails the old response's otherwise eligible release by a few ms.
    g.InputVoice(1000000);g.SpeechStopped(1300000);
    g.InputVoice(1900000);
    assert(!g.CanRelease(2100000,true));
    assert(!g.CanRelease(2699999,true));
    assert(g.CanRelease(2700000,true));
    g.Reset();g.SpeechStarted();g.SpeechStopped(3000000);
    assert(g.CanRelease(3800000,true)); // reset cannot retain previous voice

    std::vector<int16_t> storage(24000*2), first(24000,1500), second(24000,3000);
    int16_t frame[480];
    PhoneAiPlayout p;p.Attach(storage.data(),storage.size());p.Begin();p.Hold();
    assert(!p.ReadyForPlayback(1000000));
    assert(p.Push(first.data(),7680,1000000));
    assert(!p.ReadyForPlayback(1100000)); // one delta cannot seal source prefill
    assert(p.Push(first.data()+7680,first.size()-7680,1100000));p.Finish();
    assert(p.ReadyForPlayback(1100000)); // independent of the hold gate
    for(int64_t t=1000000;t<4000000;t+=20000) {
        assert(p.Pop(frame,t)==PhoneAiPlayout::Frame::Prefill);
        for(auto sample:frame) assert(sample==0);
    }
    assert(p.stats().played==0 && p.size()==24000);
    p.Abort();p.Begin();p.Hold(); // no cancelled PCM can enter the next reply
    assert(p.Push(second.data(),second.size(),5000000));p.Finish();p.Release();
    assert(p.Pop(frame,5020000)==PhoneAiPlayout::Frame::Audio);
    for(auto sample:frame) assert(sample==3000);
    assert(p.stats().played==480);

    RealtimeResponseTracker r;r.Start("old");r.Invalidate();r.Start("new");
    assert(!r.Accepts("old") && !r.Finish("old") && r.Accepts("new"));
    RealtimeReplyLatency timing;RealtimeReplyLatency::Snapshot s;
    auto turn=timing.Begin();timing.Sent(turn,15,true,1000000);
    timing.SpeechStopped(1200000);timing.Created(1250000);
    assert(timing.FirstAudio(1500000,1500001,s));
    timing.ContinueInput();timing.Sent(turn,15,true,2000000);
    timing.Sent(turn,0,true,2100000);timing.SpeechStopped(2200000);
    timing.Created(2250000);assert(timing.FirstAudio(2500000,2500001,s));
    assert(s.last_voice_us[1]==2000000 && s.vad_us==2200000);
    assert(s.first_audio_us==2500000 && s.turn==turn);
}
'''
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            source, exe = root/'test.cc', root/'test.exe'
            source.write_text(code, encoding='utf8')
            build = subprocess.run([CXX, '-std=c++17', '-O2', '-UNDEBUG', '-Wall', '-Wextra',
                                    '-Werror', '-I', str(ROOT/'main'), str(source), '-o', str(exe)],
                                   capture_output=True, text=True, timeout=180)
            self.assertEqual(build.returncode, 0, build.stdout+build.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=10)
            self.assertEqual(run.returncode, 0, run.stdout+run.stderr)
