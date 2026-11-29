"""Compile production heartbeat scheduling, deadlines and replay bounds."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
CC = os.environ.get("CC") or shutil.which("cc") or shutil.which("gcc")


@unittest.skipUnless(CC, "requires a native C11 compiler")
class GatewayControlWindowTests(unittest.TestCase):
    def test_bounded_pipeline_preserves_deadline_and_order(self):
        code = r'''
#include "gateway_control_window.h"
#include <assert.h>
#include <stdio.h>
int main(void) {
    gateway_control_window_t w;
    gateway_control_window_init(&w,0,500);
    assert(!gateway_control_ack(&w,1,0));
    for(unsigned i=1;i<=8;++i) {
        assert(gateway_control_next(&w,(i-1)*500)==i);
        assert(gateway_control_sent(&w,i,(i-1)*500));
        assert(!gateway_control_next(&w,(i-1)*500));
    }
    assert(w.maximum_pending==8 && !gateway_control_next(&w,4000));
    assert(!gateway_control_ack(&w,2,4000));
    assert(gateway_control_ack(&w,1,4000));
    assert(!gateway_control_ack(&w,1,4000));
    assert(gateway_control_sent(&w,9,4000));
    assert(!gateway_control_expired(&w,6499));
    assert(gateway_control_expired(&w,6500));
    assert(!gateway_control_ack(&w,2,6500));
    assert(!gateway_control_next(&w,6500));
    // A following frame every 500ms gives TCP three duplicate-ACK
    // opportunities by 1500ms after one lost segment. Stop-and-wait
    // would submit none. This fixture tests scheduling, not a radio model.
    gateway_control_window_init(&w,0,500);
    unsigned following=0;
    for(unsigned t=0;t<=1500;t+=10) {
        unsigned seq=gateway_control_next(&w,t);
        if(seq) {assert(gateway_control_sent(&w,seq,t));if(seq>1)++following;}
    }
    assert(following==3 && !gateway_control_expired(&w,1500));
    for(unsigned seq=1;seq<=4;++seq) assert(gateway_control_ack(&w,seq,1550));
    assert(!gateway_control_pending(&w));
    // No catch-up burst after the owner was descheduled.
    assert(gateway_control_sent(&w,5,3000));
    assert(!gateway_control_next(&w,3000));
    gateway_control_window_init(&w,100,2000);
    assert(gateway_control_sent(&w,1,100));
    assert(!gateway_control_next(&w,2099));
    assert(gateway_control_next(&w,2100)==2);
    // Rehandshake at sequence exhaustion; never reuse sequence zero.
    w.sent=w.acknowledged=UINT32_MAX;
    assert(!gateway_control_next(&w,5000));
    assert(!gateway_control_ack(&w,0,5000));
    gateway_control_window_init(&w,7000,500);
    assert(gateway_control_next(&w,7000)==1 && !gateway_control_pending(&w));
    puts("bounded heartbeat: ordering, deadlines, credits, loss scheduling, reset passed");
}
'''
        with tempfile.TemporaryDirectory() as directory:
            build = Path(directory)
            source = build / "check.c"
            source.write_text(code, encoding="utf8")
            binary = build / "check.exe"
            subprocess.run([CC, "-std=c11", "-Wall", "-Wextra", "-Werror",
                            f"-I{ROOT / 'main'}", str(source), "-o", str(binary)],
                           check=True, capture_output=True)
            result = subprocess.run([str(binary)], check=True, capture_output=True, text=True)
            self.assertIn("reset passed", result.stdout)


if __name__ == "__main__":
    unittest.main()
