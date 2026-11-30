"""Validate authenticated-session consumer watermarks; no audio acceptance claim."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
CXX = os.environ.get('PHONE_AI_CXX') or shutil.which('c++') or shutil.which('g++')


@unittest.skipUnless(CXX, 'requires a native C++ compiler (PHONE_AI_CXX)')
class PhonePlayoutFeedbackTests(unittest.TestCase):
    def test_status_scope_freshness_credit_and_wrap(self):
        # Header is independent of the implementation's private readers. The
        # payload uses the existing HFAP STATUS network-byte-order contract.
        source = r'''
#include "phone_playout_feedback.h"
#include <array>
#include <cassert>
#include <cstdint>
static void put(uint8_t* p,uint32_t n) {
    p[0]=n>>24;p[1]=n>>16;p[2]=n>>8;p[3]=n;
}
int main() {
    std::array<uint8_t,40> p={0x48,0x46,0x41,0x50,1,8,1,1,
        0,0,0,0,0,0,0,0x7b,0,0,0,1,0,0,0,1,0,0,0,0,0x1f,0x40,0,8};
    put(p.data()+32,3200);put(p.data()+36,3200);
    PhonePlayoutFeedback q;q.Reset(123,1,8000);
    assert(!q.Fresh(0) && !q.ReadyToShare(0) && !q.Passed(0));
    assert(q.Accept(p.data(),40,40,1000));
    assert(q.Fresh(301000) && !q.Fresh(301001) && !q.Fresh(999));
    assert(q.ReadyToShare(1000) && q.Allows(44,1000) && !q.Allows(45,1000));
    assert(q.Allows(75,301001) && !q.Allows(76,301001));
    assert(q.Passed(20) && !q.Passed(21));
    assert(!q.Accept(p.data(),40,40,2000)); // duplicate STATUS cannot refresh lease
    assert(!q.Accept(p.data(),39,40,2000));
    auto bad=p;bad[24]=1;assert(!q.Accept(bad.data(),40,40,2000));
    for(unsigned byte:{4u,5u,6u,7u,15u,19u,28u,31u}) {
        bad=p;bad[byte]^=0x40;assert(!q.Accept(bad.data(),40,40,2000));
    }
    put(p.data()+20,2);put(p.data()+32,3199);
    assert(!q.Accept(p.data(),40,40,2000)); // reordered consumer
    put(p.data()+32,6401);put(p.data()+36,0);
    assert(!q.Accept(p.data(),40,40,2000)); // consumer beyond sent media
    put(p.data()+32,3360);put(p.data()+36,3041);
    assert(!q.Accept(p.data(),40,40,2000)); // queue beyond outstanding samples
    put(p.data()+36,3040);assert(q.Accept(p.data(),40,40,2000));
    assert(q.Passed(21) && !q.Fresh(302001));
    q.Reset(124,1,8000);assert(!q.Accept(p.data(),40,40,3000));
    q.Reset(123,2,8000);assert(!q.Accept(p.data(),40,40,3000));
    q.Reset(123,1,16000);assert(!q.Accept(p.data(),40,40,3000));
    q.Reset();assert(!q.Accept(p.data(),40,40,3000));

    q.Reset(123,1,8000);
    uint32_t next=UINT32_MAX/160+20, consumed=next*160-3200;
    put(p.data()+20,UINT32_MAX);put(p.data()+32,consumed);put(p.data()+36,3200);
    assert(q.Accept(p.data(),40,next,4000));
    put(p.data()+20,1);put(p.data()+32,consumed+160);put(p.data()+36,3040);
    assert(q.Accept(p.data(),40,next,5000));
    assert(q.Passed(next-19) && !q.Passed(next));
    put(p.data()+20,0);assert(!q.Accept(p.data(),40,next,6000));
    assert(q.consumed_samples()==consumed+160 && q.queued_samples()==3040);


}
'''
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder)
            cc, exe = path/'test.cc', path/'test.exe'
            cc.write_text(source, encoding='utf8')
            command = [CXX]
            if Path(CXX).name.lower() in ('zig', 'zig.exe'):
                command.append('c++')
            build = subprocess.run(command + ['-std=c++17', '-O2', '-UNDEBUG', '-Wall',
                '-Wextra', '-Werror', '-I', str(ROOT/'main'), str(cc), '-o', str(exe)],
                capture_output=True, text=True, timeout=180)
            self.assertEqual(build.returncode, 0, build.stdout+build.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=15)
            self.assertEqual(run.returncode, 0, run.stdout+run.stderr)


if __name__ == '__main__':
    unittest.main()
