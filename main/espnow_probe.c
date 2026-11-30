// SPDX-License-Identifier: MIT
#include "espnow_probe.h"

#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_now.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#define PROBE_BYTES 196
#define PROBE_PERIOD_MS 20

static const char* TAG = "espnow_probe";
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static atomic_bool s_active;
static bool s_initialized, s_echo;
static uint8_t s_peer[6];
static atomic_uint s_token;
static uint32_t s_sent, s_send_error, s_mac_ok, s_mac_fail, s_received;
static uint32_t s_gaps, s_reordered, s_echo_overflow, s_first_seq, s_last_seq;
static bool s_have_seq;
static TaskHandle_t s_task;
static StaticQueue_t s_echo_queue_control;
static uint8_t s_echo_queue_storage[16 * sizeof(uint32_t)];
static QueueHandle_t s_echo_queue;
static int64_t s_deadline_us;

static uint32_t read_u32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static void write_u32(uint8_t* p, uint32_t value) {
    p[0] = (uint8_t)(value >> 24);
    p[1] = (uint8_t)(value >> 16);
    p[2] = (uint8_t)(value >> 8);
    p[3] = (uint8_t)value;
}

static void make_frame(uint8_t frame[PROBE_BYTES], uint32_t sequence, uint32_t token, bool echo) {
    memset(frame, 0, PROBE_BYTES);
    memcpy(frame, "EPB1", 4);
    frame[4] = echo ? 1 : 0;
    write_u32(frame + 8, sequence);
    write_u32(frame + 12, token);
    for (unsigned i = 16; i < PROBE_BYTES; ++i)
        frame[i] = (uint8_t)(sequence + i);
}

static void receive_callback(const esp_now_recv_info_t* info, const uint8_t* data, int size) {
    if (!atomic_load(&s_active) || !info || !info->src_addr || !data ||
        memcmp(info->src_addr, s_peer, 6) || size != PROBE_BYTES || memcmp(data, "EPB1", 4) ||
        data[4] != (s_echo ? 0 : 1))
        return;
    uint32_t sequence = read_u32(data + 8);
    uint32_t token = read_u32(data + 12);
    if (s_echo && !atomic_load(&s_token))
        atomic_store(&s_token, token);
    if (token != atomic_load(&s_token))
        return;
    for (unsigned i = 16; i < PROBE_BYTES; ++i)
        if (data[i] != (uint8_t)(sequence + i))
            return;
    portENTER_CRITICAL(&s_lock);
    if (!s_have_seq) {
        s_first_seq = sequence;
        s_last_seq = sequence;
        s_have_seq = true;
    } else if ((int32_t)(sequence - s_last_seq) > 0) {
        s_gaps += sequence - s_last_seq - 1;
        s_last_seq = sequence;
    } else {
        s_reordered++;
    }
    s_received++;
    portEXIT_CRITICAL(&s_lock);
    if (s_echo && xQueueSend(s_echo_queue, &sequence, 0) != pdTRUE) {
        portENTER_CRITICAL(&s_lock);
        s_echo_overflow++;
        portEXIT_CRITICAL(&s_lock);
    }
}

static void send_callback(const esp_now_send_info_t* info, esp_now_send_status_t status) {
    (void)info;
    portENTER_CRITICAL(&s_lock);
    if (status == ESP_NOW_SEND_SUCCESS)
        s_mac_ok++;
    else
        s_mac_fail++;
    portEXIT_CRITICAL(&s_lock);
}

static void probe_task(void* arg) {
    (void)arg;
    uint32_t sequence = 0;
    TickType_t next = xTaskGetTickCount();
    while (atomic_load(&s_active) && esp_timer_get_time() < s_deadline_us) {
        if (s_echo) {
            if (xQueueReceive(s_echo_queue, &sequence, pdMS_TO_TICKS(50)) != pdTRUE)
                continue;
        } else {
            sequence++;
        }
        uint8_t frame[PROBE_BYTES];
        make_frame(frame, sequence, atomic_load(&s_token), s_echo);
        esp_err_t result = esp_now_send(s_peer, frame, sizeof(frame));
        portENTER_CRITICAL(&s_lock);
        if (result == ESP_OK)
            s_sent++;
        else
            s_send_error++;
        portEXIT_CRITICAL(&s_lock);
        if (!s_echo)
            vTaskDelayUntil(&next, pdMS_TO_TICKS(PROBE_PERIOD_MS));
    }
    atomic_store(&s_active, false);
    s_task = NULL;
    vTaskDelete(NULL);
}

static void log_memory_failure(const char* operation, esp_err_t result) {
    const uint32_t internal = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    const uint32_t external = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    ESP_LOGE(TAG,
             "%s failed result=%s stack_bytes=4096 internal_free=%u min=%u largest=%u "
             "psram_free=%u largest=%u",
             operation, esp_err_to_name(result), (unsigned)heap_caps_get_free_size(internal),
             (unsigned)heap_caps_get_minimum_free_size(internal),
             (unsigned)heap_caps_get_largest_free_block(internal),
             (unsigned)heap_caps_get_free_size(external),
             (unsigned)heap_caps_get_largest_free_block(external));
}

esp_err_t espnow_probe_start(const uint8_t peer[6], bool echo, uint32_t duration_ms) {
    if (!peer || !duration_ms || duration_ms > 120000 || s_initialized)
        return ESP_ERR_INVALID_ARG;
    uint8_t channel = 0;
    wifi_second_chan_t second = WIFI_SECOND_CHAN_NONE;
    esp_err_t result = esp_wifi_get_channel(&channel, &second);
    if (result != ESP_OK || !channel)
        return ESP_ERR_INVALID_STATE;
    result = esp_now_init();
    if (result != ESP_OK) {
        log_memory_failure("esp_now_init", result);
        return result;
    }
    s_initialized = true;
    memcpy(s_peer, peer, sizeof(s_peer));
    s_echo = echo;
    atomic_store(&s_token, echo ? 0 : (uint32_t)esp_timer_get_time());
    s_sent = s_send_error = s_mac_ok = s_mac_fail = s_received = 0;
    s_gaps = s_reordered = s_echo_overflow = s_first_seq = s_last_seq = 0;
    s_have_seq = false;
    s_echo_queue =
        xQueueCreateStatic(16, sizeof(uint32_t), s_echo_queue_storage, &s_echo_queue_control);
    if (!s_echo_queue) {
        result = ESP_ERR_NO_MEM;
        goto fail;
    }
    esp_now_peer_info_t peer_info = {.channel = 0, .ifidx = WIFI_IF_STA, .encrypt = false};
    memcpy(peer_info.peer_addr, peer, 6);
    result = esp_now_add_peer(&peer_info);
    if (result != ESP_OK)
        goto fail;
    esp_now_rate_config_t rate = {.phymode = WIFI_PHY_MODE_11G, .rate = WIFI_PHY_RATE_6M};
    result = esp_now_set_peer_rate_config(peer, &rate);
    if (result != ESP_OK)
        goto fail;
    result = esp_now_register_recv_cb(receive_callback);
    if (result != ESP_OK)
        goto fail;
    result = esp_now_register_send_cb(send_callback);
    if (result != ESP_OK)
        goto fail;
    s_deadline_us = esp_timer_get_time() + (int64_t)duration_ms * 1000;
    atomic_store(&s_active, true);
#if CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM && CONFIG_SPIRAM_ALLOW_STACK_EXTERNAL_MEMORY
    BaseType_t created = xTaskCreateWithCaps(probe_task, "espnow_probe", 4096, NULL, 5, &s_task,
                                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
    BaseType_t created = xTaskCreate(probe_task, "espnow_probe", 4096, NULL, 5, &s_task);
#endif
    if (created != pdPASS) {
        atomic_store(&s_active, false);
        result = ESP_ERR_NO_MEM;
        goto fail;
    }
    ESP_LOGI(TAG, "start role=%s channel=%u rate=6Mbps bytes=%u period_ms=%u peer=" MACSTR,
             echo ? "echo" : "initiator", channel, PROBE_BYTES, PROBE_PERIOD_MS, MAC2STR(peer));
    return ESP_OK;

fail:
    log_memory_failure("start", result);
    esp_now_deinit();
    s_initialized = false;
    return result;
}

void espnow_probe_stop(void) {
    atomic_store(&s_active, false);
    for (unsigned i = 0; s_task && i < 30; ++i)
        vTaskDelay(1);
    if (s_initialized && !s_task) {
        esp_now_deinit();
        s_initialized = false;
    }
}

void espnow_probe_print(void) {
    portENTER_CRITICAL(&s_lock);
    uint32_t sent = s_sent, send_error = s_send_error, mac_ok = s_mac_ok, mac_fail = s_mac_fail,
             received = s_received, gaps = s_gaps, reordered = s_reordered,
             echo_overflow = s_echo_overflow, first_seq = s_first_seq, last_seq = s_last_seq;
    portEXIT_CRITICAL(&s_lock);
    printf("ESPNOW_PROBE {\"active\":%s,\"echo\":%s,\"sent\":%" PRIu32 ",\"send_error\":%" PRIu32
           ",\"mac_ok\":%" PRIu32 ",\"mac_fail\":%" PRIu32 ",\"received\":%" PRIu32
           ",\"gaps\":%" PRIu32 ",\"reordered\":%" PRIu32 ",\"echo_overflow\":%" PRIu32
           ",\"first_seq\":%" PRIu32 ",\"last_seq\":%" PRIu32 "}\n",
           atomic_load(&s_active) ? "true" : "false", s_echo ? "true" : "false", sent, send_error,
           mac_ok, mac_fail, received, gaps, reordered, echo_overflow, first_seq, last_seq);
}
