// SPDX-License-Identifier: MIT
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "ima_adpcm.h"

// Encrypted, authenticated ESP-NOW peer only. Network byte order. The stream
// has its own reply token in addition to the call session/generation. BEGIN
// stages inaudible audio, COMMIT permits playback, CANCEL discards that reply.
#define REPLY_HEADER 40u
#define REPLY_SLOTS 256u
#define REPLY_MAX_SAMPLES 320u
// A retained real cloud-arrival trace underruns at 800 ms; 1000 ms is the
// smallest tested reserve that survives every replayed SCO consumer phase.
#define REPLY_START_MS 1000u
#define REPLY_RECOVERY_MS 1200u
enum { REPLY_BEGIN = 1, REPLY_AUDIO, REPLY_COMMIT, REPLY_DONE, REPLY_CANCEL, REPLY_STATUS };
enum {
    REPLY_BEGUN = 1,
    REPLY_COMMITTED = 2,
    REPLY_FINISHED = 4,
    REPLY_CANCELLED = 8,
    REPLY_PLAYING = 16,
    REPLY_DRAINED = 32,
    REPLY_FAILED = 64
};
typedef struct {
    uint64_t session, token;
    uint32_t generation, sequence, value, detail;
    uint16_t rate;
    uint8_t op;
    const uint8_t* payload;
    size_t bytes;
} reply_packet_t;
static inline uint32_t reply_r32(const uint8_t* p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
static inline void reply_w32(uint8_t* p, uint32_t v) {
    p[0] = v >> 24;
    p[1] = v >> 16;
    p[2] = v >> 8;
    p[3] = v;
}
static inline bool reply_parse(const uint8_t* p, size_t bytes, reply_packet_t* out) {
    if (!p || !out || bytes < REPLY_HEADER || memcmp(p, "GRA1", 4) || p[4] < REPLY_BEGIN ||
        p[4] > REPLY_STATUS || p[5] != (p[4] == REPLY_AUDIO ? 2 : 1))
        return false;
    memset(out, 0, sizeof(*out));
    out->op = p[4];
    out->rate = (uint16_t)((unsigned)p[6] << 8 | p[7]);
    out->session = (uint64_t)reply_r32(p + 8) << 32 | reply_r32(p + 12);
    out->generation = reply_r32(p + 16);
    out->sequence = reply_r32(p + 20);
    out->token = (uint64_t)reply_r32(p + 24) << 32 | reply_r32(p + 28);
    out->value = reply_r32(p + 32);
    out->detail = reply_r32(p + 36);
    out->payload = p + REPLY_HEADER;
    out->bytes = bytes - REPLY_HEADER;
    if (!out->session || !out->generation || (out->rate != 8000 && out->rate != 16000) ||
        (!out->token && out->op != REPLY_STATUS))
        return false;
    if (out->op == REPLY_AUDIO)
        return !out->value && !out->detail &&
               ima_adpcm_valid(out->payload, out->bytes, out->rate / 50);
    return !out->bytes && (out->op == REPLY_STATUS || (!out->value && !out->detail));
}
static inline size_t reply_encode(const reply_packet_t* p, uint8_t* out, size_t capacity) {
    if (!p || !out || capacity < REPLY_HEADER + p->bytes || (p->bytes && !p->payload))
        return 0;
    memcpy(out, "GRA1", 4);
    out[4] = p->op;
    out[5] = p->op == REPLY_AUDIO ? 2 : 1;
    out[6] = p->rate >> 8;
    out[7] = p->rate;
    reply_w32(out + 8, (uint32_t)(p->session >> 32));
    reply_w32(out + 12, (uint32_t)p->session);
    reply_w32(out + 16, p->generation);
    reply_w32(out + 20, p->sequence);
    reply_w32(out + 24, (uint32_t)(p->token >> 32));
    reply_w32(out + 28, (uint32_t)p->token);
    reply_w32(out + 32, p->value);
    reply_w32(out + 36, p->detail);
    if (p->bytes)
        memcpy(out + REPLY_HEADER, p->payload, p->bytes);
    return REPLY_HEADER + p->bytes;
}
typedef struct {
    uint32_t sequence;
    bool occupied;
    uint8_t pcm[REPLY_MAX_SAMPLES * 2];
} reply_slot_t;
typedef struct {
    reply_slot_t slots[REPLY_SLOTS];
} reply_storage_t;
typedef struct {
    reply_storage_t* storage;
    uint64_t session, token;
    uint32_t generation, first, received_next, play_next, end;
    uint32_t accepted, duplicate, rejected, underruns, played_samples, queued_samples;
    uint32_t first_delay_ms, arrival_gap_max_ms;
    int64_t first_us, last_us;
    unsigned rate, offset, target_ms;
    bool committed, done, cancelled, playing, started, failed;
} reply_stream_t;
static inline void reply_reset(reply_stream_t* s, reply_storage_t* storage, uint64_t session,
                               uint32_t generation, unsigned rate) {
    memset(s, 0, sizeof(*s));
    s->storage = storage;
    s->session = session;
    s->generation = generation;
    s->rate = rate;
    if (storage)
        for (unsigned i = 0; i < REPLY_SLOTS; ++i)
            storage->slots[i].occupied = false;
}
static inline bool reply_has(const reply_stream_t* s, uint32_t seq) {
    const reply_slot_t* slot = &s->storage->slots[seq % REPLY_SLOTS];
    return slot->occupied && slot->sequence == seq;
}
static inline uint32_t reply_contiguous(const reply_stream_t* s) {
    return (s->received_next - s->play_next) * (s->rate / 50) - s->offset;
}
static inline unsigned reply_state(const reply_stream_t* s) {
    return (s->token ? REPLY_BEGUN : 0) | (s->committed ? REPLY_COMMITTED : 0) |
           (s->done ? REPLY_FINISHED : 0) | (s->cancelled ? REPLY_CANCELLED : 0) |
           (s->playing ? REPLY_PLAYING : 0) |
           (s->done && s->play_next == s->end && !s->offset ? REPLY_DRAINED : 0) |
           (s->failed ? REPLY_FAILED : 0);
}
// Called by the network worker under the same lock as the SCO consumer.
static inline bool reply_accept(reply_stream_t* s, const reply_packet_t* p, int64_t now_us) {
    if (!s->storage || p->session != s->session || p->generation != s->generation ||
        p->rate != s->rate || p->op == REPLY_STATUS)
        return false;
    if (p->op == REPLY_BEGIN) {
        if (p->token == s->token)
            return p->sequence == s->first;
        if (p->token < s->token)
            return false;
        reply_reset(s, s->storage, s->session, s->generation, s->rate);
        s->token = p->token;
        s->first = s->received_next = s->play_next = p->sequence;
        s->target_ms = REPLY_START_MS;
        return true;
    }
    if (p->token != s->token || !s->token)
        return false;
    if (p->op == REPLY_CANCEL) {
        if (p->sequence != s->first)
            return false;
        s->cancelled = true;
        s->playing = false;
        s->queued_samples = 0;
        return true;
    }
    if (s->cancelled || s->failed)
        return false;
    if (p->op == REPLY_COMMIT) {
        if (p->sequence != s->first)
            return false;
        s->committed = true;
        return true;
    }
    if (p->op == REPLY_DONE) {
        // An end marker can precede retransmission of a missing earlier frame.
        if (p->sequence - s->first >= UINT32_C(0x80000000) ||
            (int32_t)(p->sequence - s->received_next) < 0 ||
            p->sequence - s->play_next > REPLY_SLOTS || (s->done && p->sequence != s->end))
            return false;
        s->done = true;
        s->end = p->sequence;
        return true;
    }
    if (p->op != REPLY_AUDIO || p->bytes > 164 ||
        !ima_adpcm_valid(p->payload, p->bytes, s->rate / 50))
        return false;
    if ((int32_t)(p->sequence - s->play_next) < 0 || reply_has(s, p->sequence)) {
        ++s->duplicate;
        return true;
    }
    if (p->sequence - s->play_next >= REPLY_SLOTS ||
        (s->done && (int32_t)(p->sequence - s->end) >= 0)) {
        ++s->rejected;
        return false;
    }
    reply_slot_t* slot = &s->storage->slots[p->sequence % REPLY_SLOTS];
    if (!ima_adpcm_decode(p->payload, p->bytes, s->rate / 50, slot->pcm, sizeof(slot->pcm)))
        return false;
    slot->sequence = p->sequence;
    slot->occupied = true;
    s->queued_samples += s->rate / 50;
    if (!s->accepted)
        s->first_us = now_us;
    else if (now_us >= s->last_us && (uint64_t)(now_us - s->last_us) / 1000 > s->arrival_gap_max_ms)
        s->arrival_gap_max_ms = (uint32_t)((now_us - s->last_us) / 1000);
    s->last_us = now_us;
    ++s->accepted;
    for (unsigned i = 0; i < REPLY_SLOTS && reply_has(s, s->received_next); ++i)
        ++s->received_next;
    return true;
}
// Always produces the requested PCM duration, with no timeline advancement for
// hold/prefill/refill silence. A missing packet is retried, never silently skipped.
static inline size_t reply_pull(reply_stream_t* s, uint8_t* pcm, unsigned samples, int64_t now_us) {
    if (!pcm || samples > REPLY_MAX_SAMPLES)
        return 0;
    memset(pcm, 0, samples * 2);
    if (!s->storage || !s->token || !s->committed || s->cancelled || s->failed ||
        (s->done && s->play_next == s->end && !s->offset))
        return 0;
    unsigned available = reply_contiguous(s);
    if (!s->playing) {
        if (available < s->target_ms * (s->rate / 1000) &&
            !(s->done && s->received_next == s->end && available))
            return 0;
        s->playing = true;
        if (!s->started) {
            s->first_delay_ms = (uint32_t)((now_us - s->first_us) / 1000);
            s->started = true;
        }
    }
    if (available < samples && !(s->done && s->received_next == s->end)) {
        s->playing = false;
        ++s->underruns;
        s->target_ms = REPLY_RECOVERY_MS;
        return 0;
    }
    const unsigned taken = available < samples ? available : samples;
    unsigned remaining = taken;
    while (remaining) {
        reply_slot_t* slot = &s->storage->slots[s->play_next % REPLY_SLOTS];
        unsigned count = s->rate / 50 - s->offset;
        if (count > remaining)
            count = remaining;
        memcpy(pcm, slot->pcm + s->offset * 2, count * 2);
        pcm += count * 2;
        remaining -= count;
        s->offset += count;
        s->queued_samples -= count;
        s->played_samples += count;
        if (s->offset == s->rate / 50) {
            slot->occupied = false;
            s->offset = 0;
            ++s->play_next;
        }
    }
    return taken;
}
