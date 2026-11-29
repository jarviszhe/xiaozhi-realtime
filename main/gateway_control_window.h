// SPDX-License-Identifier: MIT
// Bounded TCP heartbeat scheduling. Wire frames and reply ordering stay unchanged.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define GATEWAY_CONTROL_FLIGHT 8u
#define GATEWAY_CONTROL_DEADLINE_MS 6000
typedef struct {
    uint32_t sent, acknowledged, interval_ms, maximum_pending;
    int64_t next_send_ms, sent_ms[GATEWAY_CONTROL_FLIGHT];
} gateway_control_window_t;

static inline void gateway_control_window_init(gateway_control_window_t* w, int64_t now,
                                               uint32_t interval_ms) {
    memset(w, 0, sizeof(*w));
    w->next_send_ms = now;
    w->interval_ms = interval_ms;
}
static inline uint32_t gateway_control_pending(const gateway_control_window_t* w) {
    return w->sent - w->acknowledged;
}
static inline bool gateway_control_expired(const gateway_control_window_t* w, int64_t now) {
    return gateway_control_pending(w) &&
           now - w->sent_ms[w->acknowledged % GATEWAY_CONTROL_FLIGHT] >=
               GATEWAY_CONTROL_DEADLINE_MS;
}
static inline uint32_t gateway_control_next(const gateway_control_window_t* w, int64_t now) {
    if (w->sent == UINT32_MAX || now < w->next_send_ms || gateway_control_expired(w, now) ||
        gateway_control_pending(w) >= GATEWAY_CONTROL_FLIGHT)
        return 0;
    return w->sent + 1;
}
static inline bool gateway_control_sent(gateway_control_window_t* w, uint32_t sequence,
                                        int64_t now) {
    if (!sequence || sequence != gateway_control_next(w, now))
        return false;
    w->sent_ms[w->sent % GATEWAY_CONTROL_FLIGHT] = now;
    w->sent = sequence;
    w->next_send_ms = now + w->interval_ms;
    const uint32_t pending = gateway_control_pending(w);
    if (pending > w->maximum_pending)
        w->maximum_pending = pending;
    return true;
}
static inline bool gateway_control_ack(gateway_control_window_t* w, uint32_t sequence,
                                       int64_t now) {
    if (!sequence || !gateway_control_pending(w) || sequence != w->acknowledged + 1 ||
        gateway_control_expired(w, now))
        return false;
    w->acknowledged = sequence;
    return true;
}
