"""Check the input transform against independent panel corner/flush vectors."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
CXX = os.environ.get("PHONE_AI_CXX") or shutil.which("c++") or shutil.which("g++")


@unittest.skipUnless(CXX, "requires PHONE_AI_CXX native compiler")
class WaveshareTouchTests(unittest.TestCase):
    def test_native_corners_inverse_display_and_invalid_samples(self):
        code = r'''
#include "touch_coordinates.h"
#include <cassert>
#include <climits>
#include <cstdio>
int main() {
    // Native portrait corners and centre are independent controller vectors.
    const int vectors[][4] = {{0,0,0,319},{319,0,0,0},
        {0,479,479,319},{319,479,479,0},{159,240,240,160}};
    for (auto& v:vectors) {
        int x=-1,y=-1; assert(waveshare_touch::Map(v[0],v[1],x,y));
        assert(x==v[2] && y==v[3]);
    }
    unsigned old_invalid=0;
    // Exhaustively invert the physical 90-degree flush, not the mapper.
    for (int uy=0;uy<320;++uy) for(int ux=0;ux<480;++ux) {
        const int panel_x=320-uy-1, panel_y=ux;
        int x=-1,y=-1;
        assert(waveshare_touch::Map(panel_x,panel_y,x,y));
        assert(x==ux && y==uy);
        // Reproduce the removed component flags (mirrors before swap).
        unsigned short old_x=320-panel_y,old_y=480-panel_x;
        if(old_x>=480 || old_y>=320) ++old_invalid;
    }
    assert(old_invalid>100000); // before: most logical pixels unreachable
    const int bad[][2]={{-1,0},{0,-1},{320,0},{0,480},{65535,65535},
        {INT_MIN,0},{0,INT_MAX}};
    for(auto& v:bad) { int x=12,y=34;
        assert(!waveshare_touch::Map(v[0],v[1],x,y));
        assert(x==12 && y==34); // reject without wrapping or moving pointer
    }
    printf("PASS roundtrip=153600 old_out_of_range=%u\n",old_invalid);
}
'''
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder)
            source, exe = path / "touch.cc", path / "touch.exe"
            source.write_text(code, encoding="utf8")
            command = [CXX]
            if Path(CXX).stem.lower() == "zig":
                command.append("c++")
            result = subprocess.run(command + ["-std=c++17", "-UNDEBUG", "-Wall", "-Wextra",
                "-Werror", "-I", str(ROOT / "main/boards/waveshare/esp32-s3-touch-lcd-3.5b"),
                str(source), "-o", str(exe)], capture_output=True, encoding="utf8", timeout=180)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            result = subprocess.run([str(exe)], capture_output=True, encoding="utf8", timeout=10)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
