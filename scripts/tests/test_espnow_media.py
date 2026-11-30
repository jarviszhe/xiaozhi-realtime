"""Run the real ESP-NOW sender against a deterministic queue/radio scheduler.

This tests ownership and draining, not radio timing or acoustic quality.
Set ESPNOW_TEST_CC to a native C compiler (Zig is supported). The optional
ESPNOW_TEST_SOURCE runs the same test against the paired gateway source.
"""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
CC = os.environ.get("ESPNOW_TEST_CC") or shutil.which("cc") or shutil.which("gcc")

STUB = r'''
#pragma once
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stdio.h>
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_ERR_NO_MEM 1
#define ESP_ERR_INVALID_STATE 2
#define ESP_ERR_INVALID_ARG 3
#define ESP_ERR_WIFI_POST 0x3012
#define MALLOC_CAP_SPIRAM 1u
#define MALLOC_CAP_8BIT 2u
#define MALLOC_CAP_INTERNAL 4u
#define ESP_NOW_KEY_LEN 16
#define WIFI_IF_STA 0
#define WIFI_PHY_MODE_11G 0
#define WIFI_PHY_RATE_6M 0
#define MACSTR "%02x:%02x:%02x:%02x:%02x:%02x"
#define MAC2STR(m) (m)[0],(m)[1],(m)[2],(m)[3],(m)[4],(m)[5]
typedef int wifi_second_chan_t;
typedef struct { uint8_t peer_addr[6]; int channel, ifidx; bool encrypt; uint8_t lmk[16]; } esp_now_peer_info_t;
typedef struct { int phymode, rate; } esp_now_rate_config_t;
typedef struct { const uint8_t* src_addr; } esp_now_recv_info_t;
typedef struct { int unused; } esp_now_send_info_t;
typedef enum { ESP_NOW_SEND_SUCCESS, ESP_NOW_SEND_FAIL } esp_now_send_status_t;
typedef void (*recv_cb_t)(const esp_now_recv_info_t*, const uint8_t*, int);
typedef void (*send_cb_t)(const esp_now_send_info_t*, esp_now_send_status_t);
typedef int BaseType_t;
typedef unsigned TickType_t;
typedef struct { unsigned slots, bytes, read, count; uint8_t* data; } StaticQueue_t;
typedef StaticQueue_t* QueueHandle_t;
typedef void* TaskHandle_t;
typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(p) ((void)(p))
#define portEXIT_CRITICAL(p) ((void)(p))
#define pdTRUE 1
#define pdPASS 1
#define pdMS_TO_TICKS(ms) ((ms)/10)
#define portMAX_DELAY UINT32_MAX
#define eSetBits 0
static void mock_log(const char* tag, const char* fmt, ...) { (void)tag; (void)fmt; }
#define ESP_LOGI mock_log
#define ESP_LOGW mock_log
#define ESP_LOGE mock_log
static const char* esp_err_to_name(int error) { (void)error; return "mock"; }
static int64_t esp_timer_get_time(void);
static void* heap_caps_malloc(size_t, uint32_t);
static void heap_caps_free(void*);
static unsigned heap_caps_get_free_size(uint32_t caps) { (void)caps; return 100000; }
static unsigned heap_caps_get_minimum_free_size(uint32_t caps) { return heap_caps_get_free_size(caps); }
static unsigned heap_caps_get_largest_free_block(uint32_t caps) { return heap_caps_get_free_size(caps); }
static QueueHandle_t xQueueCreateStatic(unsigned, unsigned, uint8_t*, StaticQueue_t*);
static int xQueueSend(QueueHandle_t, const void*, unsigned);
static int xQueueReceive(QueueHandle_t, void*, unsigned);
static unsigned uxQueueMessagesWaiting(QueueHandle_t q) { return q->count; }
static int xTaskCreate(void (*)(void*), const char*, unsigned, void*, unsigned, TaskHandle_t*);
static int xTaskNotify(TaskHandle_t, uint32_t, int);
static int xTaskNotifyWait(uint32_t, uint32_t, uint32_t*, TickType_t);
static void vTaskDelay(unsigned);
static unsigned uxTaskGetStackHighWaterMark(TaskHandle_t task) { (void)task; return 2000; }
static int esp_wifi_get_channel(uint8_t* c, wifi_second_chan_t* s) { *c=8; *s=0; return 0; }
static int esp_now_init(void) { return 0; }
static int esp_now_deinit(void) { return 0; }
static int esp_now_set_pmk(const uint8_t* key) { (void)key; return 0; }
static int esp_now_add_peer(const esp_now_peer_info_t* p) { (void)p; return 0; }
static int esp_now_set_peer_rate_config(const uint8_t* p, const esp_now_rate_config_t* r) { (void)p; (void)r; return 0; }
static int esp_now_register_recv_cb(recv_cb_t cb) { (void)cb; return 0; }
static int esp_now_register_send_cb(send_cb_t cb);
static int esp_now_send(const uint8_t*, const uint8_t*, size_t);
'''

HARNESS = r'''
#include <setjmp.h>
#include "SOURCE"
static int64_t now_us;
static uint32_t notifications;
static void (*worker)(void*);
static send_cb_t callback;
static jmp_buf idle;
static unsigned allocations, attempts[256], delivered[256], delivered_count;
static unsigned status_revision, controls, management_revision, call_count;
static bool task_fail, pending, timeout_once, inject, immediate_callback;
static unsigned pending_id;
static esp_now_send_status_t pending_result;
static int64_t esp_timer_get_time(void) { return now_us; }
static void* heap_caps_malloc(size_t n, uint32_t caps) {
    assert(caps == (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    void* p=malloc(n); if(p)++allocations; return p;
}
static void heap_caps_free(void* p) { if(p)--allocations; free(p); }
static QueueHandle_t xQueueCreateStatic(unsigned slots, unsigned bytes, uint8_t* data, StaticQueue_t* q) {
    *q=(StaticQueue_t){.slots=slots,.bytes=bytes,.data=data}; return q;
}
static int xQueueSend(QueueHandle_t q, const void* p, unsigned wait) {
    assert(!wait); if(q->count==q->slots)return 0;
    memcpy(q->data+((q->read+q->count)%q->slots)*q->bytes,p,q->bytes); ++q->count; return 1;
}
static int xQueueReceive(QueueHandle_t q, void* p, unsigned wait) {
    assert(!wait); if(!q->count)return 0;
    memcpy(p,q->data+q->read*q->bytes,q->bytes); q->read=(q->read+1)%q->slots; --q->count; return 1;
}
static int xTaskCreate(void (*fn)(void*), const char* name, unsigned bytes, void* arg, unsigned priority, TaskHandle_t* out) {
    (void)name;(void)arg; assert(bytes>=4096 && priority<23);
    if(task_fail)return 0; worker=fn;*out=&worker; return 1;
}
static int xTaskNotify(TaskHandle_t task, uint32_t bits, int action) {
    assert(task); (void)action; notifications|=bits; return 1;
}
static void complete(void) {
    assert(pending); pending=false;
    if(pending_id<256 && pending_result==ESP_NOW_SEND_SUCCESS) delivered[delivered_count++]=pending_id;
    callback(NULL,pending_result);
}
static int xTaskNotifyWait(uint32_t entry, uint32_t clear, uint32_t* out, unsigned wait) {
    assert(!entry); notifications&=~entry;
    if(!notifications && pending) {
        if(inject) {
            inject=false; now_us+=80000;
            uint8_t packet=200;assert(espnow_media_send(&packet,1)==0);
        } else if(timeout_once) {
            timeout_once=false;now_us+=1000000;return 0;
        } else { now_us+=1000;complete(); }
    }
    if(!notifications) { assert(wait==portMAX_DELAY); longjmp(idle,1); }
    *out=notifications;notifications&=~clear;return 1;
}
static void vTaskDelay(unsigned ticks) { now_us+=ticks*10000; }
static int esp_now_register_send_cb(send_cb_t cb) { callback=cb;return 0; }
static int esp_now_send(const uint8_t* peer, const uint8_t* p, size_t n) {
    (void)peer; assert(!pending); ++call_count;
    unsigned id=256;
    if(n==1) {
        id=p[0];++attempts[id];
        if(id==7 && attempts[id]==1)return ESP_ERR_NO_MEM;
    } else if(n==sizeof(espnow_phone_status_frame_t)) {
        espnow_phone_status_frame_t f;memcpy(&f,p,n);status_revision=f.status.revision;
    } else if(n==172 && !memcmp(p,"GEM1",4)) { management_revision=p[4]; }
    else { assert(n==sizeof(espnow_control_frame_t));++controls; }
    pending_id=id;pending=true;
    pending_result=(id==9 || (id==3 && attempts[id]==1))?ESP_NOW_SEND_FAIL:ESP_NOW_SEND_SUCCESS;
    if(id==22)inject=true;
    if(immediate_callback)complete();
    if(id==202 || id==203)return ESP_ERR_WIFI_POST;
    return 0;
}
static void drain(void) { if(!setjmp(idle))worker(NULL); assert(!pending && !s_tx_queue->count); }
int main(void) {
    const uint8_t peer[6]={1,2,3,4,5,6},keys[32]={0};
    task_fail=true;assert(espnow_media_start(peer,keys)==ESP_ERR_NO_MEM);
    assert(!espnow_media_ready() && !allocations);
    task_fail=false;assert(espnow_media_start(peer,keys)==0 && worker && allocations==5);
    // Fill a bounded queue then stop producing: completion must drain it fully.
    for(unsigned i=0;i<64;++i) { uint8_t p=i;assert(espnow_media_send(&p,1)==0); }
    uint8_t extra=100;assert(espnow_media_send(&extra,1)==ESP_ERR_NO_MEM);
    now_us=100000;timeout_once=true;drain();
    assert(atomic_load(&s_callback_timeouts)==1);
    assert(atomic_load(&s_send_retry)==3 && atomic_load(&s_mac_fail)==1);
    assert(atomic_load(&s_send_error)==1 && atomic_load(&s_attempt_fail)==3);
    assert(atomic_load(&s_tx_completed)==64 && delivered_count==64);
    unsigned index=0;
    for(unsigned i=0;i<64;++i)if(i!=9)assert(delivered[index++]==i);
    assert(delivered[index]==200 && attempts[3]==2 && attempts[7]==2 && attempts[9]==2);
    assert(atomic_load(&s_tx_wait_max_ms)>=1000);
    // Idle status/control must work with no future media producer. Mailbox
    // overwrite delivers a coherent latest status; acknowledgments release commands.
    phone_status_t state={.revision=1};assert(espnow_media_send_phone_status(&state)==0);
    state.revision=2;assert(espnow_media_send_phone_status(&state)==0);
    assert(espnow_media_send_control_result(1,0,4,1)==0);drain();
    assert(status_revision==2 && controls==1 && !s_control_outstanding);
    assert(espnow_media_send_control(1,5,1)==0);drain();
    assert(s_control_wait_ack && s_control_outstanding);
    espnow_media_control_ack(4);assert(s_control_outstanding);
    espnow_media_control_ack(5);assert(!s_control_outstanding);
    // Completion can happen before esp_now_send returns without being erased.
    immediate_callback=true;extra=201;assert(espnow_media_send(&extra,1)==0);drain();
    assert(delivered[delivered_count-1]==201 && !atomic_load(&s_outstanding));
    assert(atomic_load(&s_tx_queued)==66 && atomic_load(&s_tx_queue_drop)==1);
    // POST can be returned after enqueue. A late callback must still own this
    // send; it must not release the next packet. Also cover immediate completion.
    immediate_callback=false;extra=202;assert(espnow_media_send(&extra,1)==0);drain();
    immediate_callback=true;extra=203;assert(espnow_media_send(&extra,1)==0);drain();
    assert(attempts[202]==1 && attempts[203]==1 && !pending);
    assert(delivered[delivered_count-2]==202 && delivered[delivered_count-1]==203);
    assert(atomic_load(&s_send_error)==3 && !atomic_load(&s_outstanding));
    // Management has a coherent latest-value mailbox and a separate bounded
    // receive queue; status/control traffic cannot consume media receive slots.
    uint8_t management[172]={'G','E','M','1',1};
    assert(espnow_media_send_management(management,sizeof(management))==0);
    management[4]=2;
    assert(espnow_media_send_management(management,sizeof(management))==0);
    drain();assert(management_revision==2);
    esp_now_recv_info_t info={.src_addr=peer};
    for(unsigned i=0;i<5;++i)receive_callback(&info,management,sizeof(management));
    assert(s_management_queue->count==4 && s_rx_queue->count==0);
    uint8_t received[250];
    assert(espnow_media_receive_management(received,10)==-1);
    for(unsigned i=0;i<4;++i) {
        assert(espnow_media_receive_management(received,sizeof(received))==172);
        assert(!memcmp(received,management,sizeof(management)));
    }
    assert(espnow_media_receive_management(received,sizeof(received))==0);
    espnow_media_print();puts("PASS completion drain, bounded retries, late/early callbacks, idle control, allocation recovery");
}
'''


@unittest.skipUnless(CC, "requires ESPNOW_TEST_CC or a native C compiler")
class EspnowMediaTests(unittest.TestCase):
    def test_real_sender_drains_without_another_producer_and_serializes_callbacks(self):
        source = Path(os.environ.get("ESPNOW_TEST_SOURCE", ROOT / "main/espnow_media.c"))
        with tempfile.TemporaryDirectory() as directory:
            temp = Path(directory)
            (temp / "stub.h").write_text(STUB, encoding="utf8")
            for name in ("esp_err.h", "esp_heap_caps.h", "esp_log.h", "esp_mac.h",
                         "esp_now.h", "esp_timer.h", "esp_wifi.h",
                         "freertos/FreeRTOS.h", "freertos/queue.h", "freertos/task.h"):
                header = temp / name
                header.parent.mkdir(parents=True, exist_ok=True)
                header.write_text('#include "stub.h"\n', encoding="utf8")
            test = temp / "test.c"
            test.write_text(HARNESS.replace("SOURCE", source.as_posix()), encoding="utf8")
            exe = temp / "test.exe"
            command = [CC]
            if Path(CC).name.lower() in ("zig", "zig.exe"):
                command += ["cc"]
            build = subprocess.run(command + ["-std=c11", "-O2", "-UNDEBUG", "-Wall",
                "-Wextra", "-Werror", "-I", str(temp), str(test), "-o", str(exe)],
                capture_output=True, text=True, timeout=180)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(exe)], capture_output=True, text=True, timeout=10)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("PASS completion drain", result.stdout)


if __name__ == "__main__":
    unittest.main()
