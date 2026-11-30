// SPDX-License-Identifier: MIT
// Included by gateway_manager.c in both repositories, after its local helpers.
#include "espnow_control_link.h"

static void espnow_management_snapshot(gm_now_packet_t* out, const binding_t* binding,
                                       uint8_t ack_command, uint16_t ack_sequence,
                                       uint8_t ack_result) {
    memset(out, 0, sizeof(*out));
    memcpy(out->node, s_id, 6);
    memcpy(out->target, binding->peer, 6);
    out->codecs = 3;
    out->rate = 16000;
    if (s_hooks.media) {
        uint64_t session;
        uint32_t generation, rx, tx;
        unsigned rate;
        int hfp, sco;
        s_hooks.media(&session, &generation, &rate, &hfp, &sco, &rx, &tx);
        out->session = session;
        out->generation = generation;
        out->rx = rx;
        out->tx = tx;
        out->rate = rate;
        out->hfp = hfp;
        out->sco = sco;
    }
    if (s_hooks.phone_status)
        s_hooks.phone_status(&out->phone);
    if (out->phone.started_ms)
        out->phone_duration_ms =
            (out->phone.active ? (uint32_t)now_ms() : out->phone.ended_ms) - out->phone.started_ms;
    out->ack_command = ack_command;
    out->ack_sequence = ack_sequence;
    out->ack_result = ack_result;
#if CONFIG_PHONE_ESPNOW_MEDIA
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    phone_request_expire(&s_phone_request, now_ms());
    phone_request_t request = s_phone_request;
    xSemaphoreGive(s_mutex);
    out->command = request.command;
    out->command_sequence = request.sequence;
    out->command_call_id = request.call_id;
#endif
}

static void espnow_management_publish(const gm_now_packet_t* in) {
    control_packet_t remote = {0};
    memcpy(remote.node, in->node, 6);
    remote.session = in->session;
    remote.generation = in->generation;
    remote.sequence = in->sequence;
    remote.rx = in->rx;
    remote.tx = in->tx;
    remote.rate = in->rate;
    remote.hfp = in->hfp;
    remote.sco = in->sco;
    remote.reserved[1] = in->codecs;
    remote.reserved[CONTROL_PHONE_STATUS_SETUP] = in->phone.setup;
    remote.reserved[CONTROL_PHONE_STATUS_ACTIVE] = in->phone.active;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_remote_status = remote;
    s_have_remote = true;
    s_last_link = now_ms();
#if CONFIG_PHONE_ESPNOW_MEDIA
    const bool changed = !s_phone_available || in->phone.revision != s_phone_status.revision;
    s_phone_status = in->phone;
    s_phone_available = true;
    s_phone_seen_at = now_ms();
    // Duration is computed on the gateway; device monotonic clocks differ.
    s_phone_duration_ms = in->phone_duration_ms;
    phone_request_ack(&s_phone_request, in->ack_command, in->ack_sequence, in->ack_result);
#endif
    xSemaphoreGive(s_mutex);
#if CONFIG_PHONE_ESPNOW_MEDIA
    if (changed)
        ESP_LOGI(TAG,
                 "PHONE_EVENT transport=espnow call_id=%" PRIu32 " revision=%" PRIu32
                 " phase=%u setup=%u active=%u flags=%u",
                 in->phone.call_id, in->phone.revision, in->phone.phase, in->phone.setup,
                 in->phone.active, in->phone.flags);
#endif
}

static void espnow_control_worker(void* arg) {
    (void)arg;
    gm_now_link_t link = {0};
    binding_t active = {0};
    bool initialized = false, published = false;
    uint8_t ack_command = 0, ack_result = 0;
    uint16_t ack_sequence = 0;
    uint32_t rejected = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(20));
        if (!s_bound || s_candidate || !espnow_media_ready()) {
            if (published)
                peer(0, false);
            published = initialized = false;
            continue;
        }
        binding_t binding;
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        binding = s_binding;
        xSemaphoreGive(s_mutex);
        if (!initialized || memcmp(binding.peer, active.peer, 6) ||
            memcmp(binding.key, active.key, 32) || link.restart) {
            if (published)
                peer(0, false);
            published = false;
            active = binding;
            uint8_t nonce[16];
            esp_fill_random(nonce, sizeof(nonce));
            gm_now_init(&link, s_host, nonce, now_ms());
            ack_command = ack_sequence = ack_result = 0;
            initialized = true;
            ESP_LOGI(TAG, "ESPNOW_CONTROL handshake role=%s", s_host ? "s3" : "gateway");
        }
        // A fixed four-frame RX queue bounds work even under malformed traffic.
        for (unsigned i = 0; i < 4; ++i) {
            uint8_t bytes[ESPNOW_MEDIA_MAX_BYTES];
            int length = espnow_media_receive_management(bytes, sizeof(bytes));
            if (length <= 0)
                break;
            gm_now_packet_t in;
            if (length != sizeof(in)) {
                ++rejected;
                continue;
            }
            memcpy(&in, bytes, sizeof(in));
            if (memcmp(in.magic, "GEM1", 4) || in.version != 1 || in.reserved ||
                memcmp(in.node, binding.peer, 6) || memcmp(in.target, s_id, 6) ||
                (in.rate != 8000 && in.rate != 16000) || !in.codecs || (in.codecs & ~3u) ||
                !phone_status_valid(&in.phone) ||
                !proof(binding.key, &in, offsetof(gm_now_packet_t, proof), in.proof)) {
                ++rejected;
                continue;
            }
            const bool previous_epoch = link.established;
            uint8_t challenge[16];
            esp_fill_random(challenge, sizeof(challenge));
            bool snapshot = gm_now_receive(&link, &in, now_ms(), challenge);
            if (previous_epoch && !link.established) {
                if (published)
                    peer(0, false);
                published = false;
                ack_command = ack_sequence = ack_result = 0;
            }
            if (!snapshot)
                continue;
            if (!published) {
                peer(0, true);
                published = true;
                event_t ready = {.kind = E_LINK_READY};
                enqueue(&ready);
                ESP_LOGI(TAG, "ESPNOW_CONTROL ready transport=espnow authenticated=1");
            }
            espnow_management_publish(&in);
            if (!s_host && in.type == GM_NOW_PING && in.command &&
                phone_request_new(ack_sequence, in.command_sequence)) {
                esp_err_t result = s_hooks.phone_command && phone_command_valid(in.command)
                                       ? s_hooks.phone_command(in.command, in.command_call_id)
                                       : ESP_ERR_NOT_SUPPORTED;
                ack_command = in.command;
                ack_sequence = in.command_sequence;
                ack_result = result == ESP_OK ? PHONE_ACCEPTED : PHONE_ERROR;
                ESP_LOGI(TAG, "PHONE_COMMAND transport=espnow command=%u request=%u result=%s",
                         in.command, in.command_sequence, esp_err_to_name(result));
            }
            if (in.sequence == 1 || (in.sequence && in.sequence % 50 == 0))
                ESP_LOGI(TAG,
                         "ESPNOW_CONTROL heartbeat seq=%" PRIu32
                         " hfp=%u sco=%u rate=%u "
                         "rejected=%" PRIu32,
                         in.sequence, in.hfp, in.sco, in.rate, rejected);
        }
        if (published && !gm_now_fresh(&link, now_ms())) {
            peer(0, false);
            published = false;
            event_t lost = {.kind = E_LINK_LOST};
            enqueue(&lost);
            ESP_LOGW(TAG, "ESPNOW_CONTROL stale; media and commands disabled");
        }
        gm_now_packet_t out;
        espnow_management_snapshot(&out, &binding, ack_command, ack_sequence, ack_result);
        if (gm_now_next(&link, now_ms(), &out) &&
            hmac(binding.key, &out, offsetof(gm_now_packet_t, proof), out.proof))
            espnow_media_send_management(&out, sizeof(out));
        mbedtls_platform_zeroize(&binding, sizeof(binding));
    }
}
