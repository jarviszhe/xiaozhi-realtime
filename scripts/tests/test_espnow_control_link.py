"""Compile the production management state machine; no RF claim is made here."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
CC = os.environ.get("ESPNOW_TEST_CC") or shutil.which("cc") or shutil.which("gcc")

HARNESS = r'''
#include <assert.h>
#include <stdio.h>
#include "espnow_control_link.h"
static const uint8_t a[16] = {1}, b[16] = {2}, c[16] = {3};
static gm_now_packet_t next(gm_now_link_t* link, int64_t time) {
    gm_now_packet_t p = {0};
    assert(gm_now_next(link,time,&p));
    return p;
}
static void handshake(gm_now_link_t* host, gm_now_link_t* gateway, int64_t time) {
    gm_now_packet_t hello = next(host,time);
    assert(hello.type==GM_NOW_HELLO);
    assert(!gm_now_receive(gateway,&hello,time+1,b));
    gm_now_packet_t challenge = next(gateway,time+1);
    assert(challenge.type==GM_NOW_CHALLENGE);
    assert(!gm_now_receive(host,&challenge,time+2,c));
    gm_now_packet_t auth = next(host,time+2);
    assert(auth.type==GM_NOW_AUTH);
    assert(gm_now_receive(gateway,&auth,time+3,c));
    gm_now_packet_t ready = next(gateway,time+3);
    assert(ready.type==GM_NOW_READY);
    assert(gm_now_receive(host,&ready,time+4,c));
    assert(gm_now_fresh(host,time+4) && gm_now_fresh(gateway,time+4));
}
int main(void) {
    gm_now_link_t host,gateway;
    gm_now_init(&host,true,a,0);gm_now_init(&gateway,false,b,0);
    handshake(&host,&gateway,0);
    gm_now_packet_t ping = next(&host,5);
    assert(ping.type==GM_NOW_PING && ping.sequence==1);
    assert(gm_now_receive(&gateway,&ping,6,c));
    gm_now_packet_t pong = next(&gateway,6);
    assert(gm_now_receive(&host,&pong,7,c));
    assert(!gm_now_receive(&host,&pong,100,c));
    assert(host.heartbeat_ms==7);
    assert(!gm_now_receive(&gateway,&ping,100,c));
    assert(gateway.heartbeat_ms==6);
    // Lost response: retransmit the same identity, never re-execute a command.
    ping=next(&host,305);assert(ping.sequence==2);
    assert(gm_now_receive(&gateway,&ping,306,c));
    pong=next(&gateway,306);
    gm_now_packet_t retry=next(&host,605);assert(retry.sequence==2);
    assert(!gm_now_receive(&gateway,&retry,606,c));
    gm_now_packet_t repaired=next(&gateway,606);
    assert(repaired.sequence==2 && gm_now_receive(&host,&repaired,607,c));
    assert(!gm_now_receive(&host,&pong,608,c));
    // Wrong epochs, unsolicited future responses and stale PINGs cannot advance.
    ping=next(&host,905);assert(ping.sequence==3);
    gm_now_packet_t invalid=ping;invalid.client[0]^=8;
    assert(!gm_now_receive(&gateway,&invalid,906,c));
    invalid=ping;invalid.server[0]^=8;
    assert(!gm_now_receive(&gateway,&invalid,906,c));
    invalid=pong;invalid.sequence=4;
    assert(!gm_now_receive(&host,&invalid,906,c));
    assert(!gm_now_receive(&gateway,&retry,907,c));
    assert(gateway.received==2 && gateway.heartbeat_ms==306);
    // Replayed AUTH cannot keep a failed peer fresh.
    invalid=ping;invalid.type=GM_NOW_AUTH;invalid.sequence=0;
    assert(!gm_now_receive(&gateway,&invalid,2307,c));
    assert(!gm_now_fresh(&gateway,2307));
    assert(!gm_now_fresh(&host,2607));
    gm_now_packet_t expired={0};
    assert(!gm_now_next(&host,6607,&expired) && host.restart);
    // Missing handshake responses are recoverable with bounded periodic retry.
    gm_now_init(&host,true,c,7000);gm_now_init(&gateway,false,b,7000);
    gm_now_packet_t hello=next(&host,7000), ignored={0};
    assert(!gm_now_next(&host,7001,&ignored));
    retry=next(&host,7300);assert(!memcmp(hello.client,retry.client,16));
    assert(!gm_now_receive(&gateway,&retry,7301,b));
    gm_now_packet_t challenge=next(&gateway,7301);
    assert(!gm_now_receive(&gateway,&retry,7302,c));
    repaired=next(&gateway,7302);assert(!memcmp(challenge.server,repaired.server,16));
    assert(!gm_now_receive(&host,&repaired,7303,c));
    gm_now_packet_t auth=next(&host,7303);
    assert(gm_now_receive(&gateway,&auth,7304,c));
    ignored=next(&gateway,7304); // Drop READY.
    retry=next(&host,7603);assert(retry.type==GM_NOW_AUTH);
    assert(!gm_now_receive(&gateway,&retry,7604,c));
    repaired=next(&gateway,7604);
    assert(gm_now_receive(&host,&repaired,7605,c));
    // Counter exhaustion changes epoch instead of wrapping replay protection.
    host.sent=UINT32_MAX;host.awaiting=false;host.next_send_ms=0;
    assert(!gm_now_next(&host,7606,&ignored) && host.restart);
    puts("PASS management loss recovery, epoch isolation, duplicates, deadlines, exhaustion");
}
'''


@unittest.skipUnless(CC, "requires ESPNOW_TEST_CC or a native C compiler")
class EspnowControlLinkTests(unittest.TestCase):
    def test_production_state_machine(self):
        with tempfile.TemporaryDirectory() as directory:
            temp = Path(directory)
            source = temp / "test.c"
            source.write_text(HARNESS, encoding="utf8")
            exe = temp / "test.exe"
            cmd = [CC]
            if Path(CC).name.lower() in ("zig", "zig.exe"):
                cmd.append("cc")
            result = subprocess.run(cmd + ["-std=c11", "-O2", "-UNDEBUG", "-Wall", "-Wextra",
                "-Werror", "-I", str(ROOT / "main"), str(source), "-o", str(exe)],
                capture_output=True, text=True, timeout=180)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            result = subprocess.run([str(exe)], capture_output=True, text=True, timeout=10)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("PASS management", result.stdout)

    def test_cross_repository_protocol_matches(self):
        peer = ROOT.parent / "Bluetooth-gateway/main"
        for name in ("espnow_control_link.h", "espnow_manager_impl.h", "espnow_media.h",
                     "espnow_media.c"):
            self.assertEqual((ROOT / "main" / name).read_bytes(), (peer / name).read_bytes(), name)


if __name__ == "__main__":
    unittest.main()
