"""Exercise the production wrapper against a preempting TX queue consumer.

The mock models the reviewed binary's construct/unlock/enqueue sequence;
it is a lock-order regression, not proof of a radio-driver root cause.
"""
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
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
typedef void* SemaphoreHandle_t;
typedef unsigned TickType_t;
#define pdMS_TO_TICKS(ms) ((ms)/10)
#define pdTRUE 1
#define ESP_ERR_NO_MEM 0x101
static unsigned depth, calls, rejects;
static int next_result;
static int allow_lock=1;
static int lock_object;
void* g_wifi_global_lock=&lock_object;
typedef struct Node { struct Node* next; } Node;
static Node *first, **last=&first, node;
static void consume(void) {
    if(depth || !first)return;
    first=first->next;
    if(!first)last=&first;
}
static int xSemaphoreTakeRecursive(SemaphoreHandle_t lock, TickType_t wait) {
    assert(lock==&lock_object && wait>0 && wait<=2);
    if(!allow_lock){++rejects;return 0;}++depth;return 1;
}
static int xSemaphoreGiveRecursive(SemaphoreHandle_t lock) {
    assert(lock==&lock_object && depth);--depth;return 1;
}
int __real_ieee80211_send_action_vendor_spec(uintptr_t a,uintptr_t b,uintptr_t c,
                                           uintptr_t d,uintptr_t e,uintptr_t f) {
    assert(a==1 && b==0xaabbccdd && c==0x87654321 && d==204 && e==1 && f==0xfedcba98);
    ++calls;
    // construct acquires/releases the same recursive Wi-Fi mutex.
    assert(xSemaphoreTakeRecursive(g_wifi_global_lock,1));
    assert(xSemaphoreGiveRecursive(g_wifi_global_lock));
    if(next_result)return next_result;
    // Consumer attempts to run after head insertion but before tail update.
    // Without the outer level it empties the head, then enqueue writes a
    // stale tail pointer, orphaning subsequent frames.
    node.next=NULL;*last=&node;consume();last=&node.next;
    return 0;
}
#include "SOURCE"
static int send(int guarded) {
    return guarded ? __wrap_ieee80211_send_action_vendor_spec(1,0xaabbccdd,0x87654321,204,1,0xfedcba98)
                   : __real_ieee80211_send_action_vendor_spec(1,0xaabbccdd,0x87654321,204,1,0xfedcba98);
}
int main(void) {
    // Negative control must reproduce the corrupt head/tail relationship.
    assert(send(0)==0 && !first && last!=&first);
    first=NULL;last=&first;
    assert(send(1)==0 && first==&node && !depth);
    consume();assert(!first && last==&first);
    next_result=0x3012;assert(send(1)==next_result && !depth);
    next_result=0x3002;assert(send(1)==next_result && !depth);
    const unsigned prior=calls;
    allow_lock=0;assert(send(1)==ESP_ERR_NO_MEM && calls==prior && !depth && rejects==1);
    g_wifi_global_lock=NULL;assert(send(1)==ESP_ERR_NO_MEM && calls==prior && rejects==1);
    puts("PASS preempting consumer, recursive ownership, return values, bounded rejection, ABI forwarding");
}
'''


@unittest.skipUnless(CC, "requires ESPNOW_TEST_CC or native C compiler")
class EspnowTxGuardTests(unittest.TestCase):
    def test_guard_keeps_queue_insertion_atomic_against_consumer(self):
        source = Path(os.environ.get("ESPNOW_GUARD_SOURCE", ROOT / "main/espnow_tx_guard.c"))
        with tempfile.TemporaryDirectory() as directory:
            temp = Path(directory)
            for name in ("esp_err.h", "freertos/FreeRTOS.h", "freertos/semphr.h"):
                header = temp / name
                header.parent.mkdir(parents=True, exist_ok=True)
                header.write_text("", encoding="utf8")
            test = temp / "test.c"
            test.write_text(HARNESS.replace("SOURCE", source.as_posix()), encoding="utf8")
            command = [CC]
            if Path(CC).name.lower() in ("zig", "zig.exe"):
                command.append("cc")
            exe = temp / "test.exe"
            build = subprocess.run(command + ["-std=c11", "-O2", "-UNDEBUG", "-Wall", "-Wextra",
                "-Werror", "-I", str(temp), str(test), "-o", str(exe)],
                capture_output=True, text=True, timeout=180)
            self.assertEqual(build.returncode, 0, build.stdout+build.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=10)
            self.assertEqual(run.returncode, 0, run.stdout+run.stderr)
            self.assertIn("PASS preempting consumer", run.stdout)


if __name__ == "__main__":
    unittest.main()
