"""Exercise the real bounded callback handoff, including reentrant failure."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
CC = os.environ.get("CC") or shutil.which("cc") or shutil.which("gcc")


@unittest.skipUnless(CC, "requires a native C11 compiler")
class GatewayAllocationDiagnosticsTests(unittest.TestCase):
    def test_callback_is_bounded_and_keeps_unread_evidence(self):
        with tempfile.TemporaryDirectory() as directory:
            build = Path(directory)
            (build / "freertos").mkdir()
            stubs = {
                "esp_heap_caps.h": """
                    #include <stddef.h>
                    #include <stdint.h>
                    typedef int esp_err_t;
                    #define ESP_OK 0
                    #define MALLOC_CAP_8BIT 4
                    #define MALLOC_CAP_INTERNAL 8
                    #define MALLOC_CAP_SPIRAM 16
                    typedef void (*esp_alloc_failed_hook_t)(size_t,uint32_t,const char*);
                    static esp_alloc_failed_hook_t hook;
                    static int heap_queries;
                    static int heap_caps_register_failed_alloc_callback(esp_alloc_failed_hook_t f) {hook=f;return 0;}
                    static size_t heap_caps_get_free_size(uint32_t c) {++heap_queries;return c;}
                    static size_t heap_caps_get_minimum_free_size(uint32_t c) {++heap_queries;return c;}
                    static size_t heap_caps_get_largest_free_block(uint32_t c) {++heap_queries;return c;}
                """,
                "esp_timer.h": "static int64_t now_us; static int64_t esp_timer_get_time(void) {return now_us;}",
                "esp_log.h": "static void log_event(void);\n#define ESP_LOGW(...) log_event()\n",
                "freertos/FreeRTOS.h": "static int in_isr; static int xPortInIsrContext(void) {return in_isr;}",
                "freertos/task.h": 'static const char* pcTaskGetName(void* ignored) {(void)ignored;return "wifi";}',
            }
            for name, content in stubs.items():
                (build / name).write_text(content, encoding="utf8")
            source = build / "check.c"
            source.write_text(r'''
#include <assert.h>
#include <stdint.h>
#include <string.h>
static size_t copy_text(char* dst,const char* src,size_t cap) {
    size_t n=strlen(src), k=n<cap-1?n:cap-1;memcpy(dst,src,k);dst[k]=0;return n;
}
#define strlcpy copy_text
#include "gateway_alloc_diagnostics.h"
static unsigned logged; static int reenter;
static void log_event(void) {
    ++logged;
    if(reenter) {reenter=0;hook(99,8,"nested");}
}
int main(void) {
    gateway_alloc_diag_start(); assert(hook);
    for(unsigned i=0;i<6;++i) hook(100+i,12,"heap_caps_malloc");
    assert(atomic_load(&s_alloc_failure_total)==6);
    assert(atomic_load(&s_alloc_failure_dropped)==2);
    assert(!logged && !heap_queries); // no logger/heap traversal in callback.
    for(unsigned i=0;i<4;++i) {
        assert(s_alloc_failures[i].bytes==100+i);
        assert(!strcmp(s_alloc_failures[i].task,"wifi"));
    }
    gateway_alloc_diag_poll();assert(logged==4);
    now_us=100;hook(77,16,"external");gateway_alloc_diag_poll();assert(logged==4);
    now_us=1000000;reenter=1;gateway_alloc_diag_poll();assert(logged==6);
    for(unsigned i=0;i<4;++i)assert(atomic_load(&s_alloc_failures[i].state)==0);
    now_us=2000000;in_isr=1;hook(88,12,"irq");
    assert(!strcmp(s_alloc_failures[0].task,"isr"));
    gateway_alloc_diag_poll();assert(logged==7);
    assert(atomic_load(&s_alloc_failure_total)==9);
}
''', encoding="utf8")
            binary = build / "check.exe"
            subprocess.run([CC, "-std=c11", f"-I{build}", f"-I{ROOT / 'main'}",
                            str(source), "-o", str(binary)], check=True, capture_output=True)
            subprocess.run([str(binary)], check=True, capture_output=True)


if __name__ == "__main__":
    unittest.main()
