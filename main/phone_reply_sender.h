#pragma once
#include "phone_reply_stream.h"

// Bounded selective retransmission history; caller allocates Storage in PSRAM.
// The gateway acknowledges receipt separately from phone PCM consumption.
class PhoneReplySender {
public:
    // Bound a reply burst to 320 ms of media. The opposite direction carries
    // live caller audio on the same radio and must not wait behind a full burst.
    static constexpr unsigned kReceiveWindow = 16;
    struct Cached {
        size_t bytes = 0;
        uint8_t wire[208]{};
    };
    struct Storage {
        Cached packets[32];
    };
    void Attach(Storage* storage) { storage_ = storage; }
    void Reset(uint64_t session, uint32_t generation, unsigned rate) {
        session_ = session;
        generation_ = generation;
        rate_ = rate;
        token_ = 0;
        state_ = 0;
        first_ = next_ = acked_ = consumed_ = 0;
        seen_us_ = began_us_ = control_us_ = retry_us_ = 0;
    }
    void Begin(uint64_t token, uint32_t sequence, int64_t now_us) {
        token_ = token;
        first_ = next_ = acked_ = consumed_ = sequence;
        state_ = 0;
        seen_us_ = 0;
        began_us_ = now_us;
        control_us_ = retry_us_ = 0;
    }
    uint64_t token() const { return token_; }
    uint32_t next() const { return next_; }
    bool begun() const { return state_ & REPLY_BEGUN; }
    bool drained() const { return state_ & REPLY_DRAINED; }
    bool cancelled() const { return state_ & REPLY_CANCELLED; }
    bool failed(int64_t now_us) const {
        return token_ &&
               ((state_ & REPLY_FAILED) || now_us - (seen_us_ ? seen_us_ : began_us_) > 2000000);
    }
    bool CanSend(int64_t now_us) const {
        return storage_ && begun() && !cancelled() && !drained() && !failed(now_us) &&
               next_ - acked_ < kReceiveWindow && next_ - consumed_ < REPLY_SLOTS - 8;
    }
    bool Accept(const uint8_t* data, size_t bytes, int64_t now_us) {
        reply_packet_t p{};
        if (!reply_parse(data, bytes, &p) || p.op != REPLY_STATUS || p.session != session_ ||
            p.generation != generation_ || p.rate != rate_ || p.token != token_ || !token_ ||
            (p.detail & 0xff80) || (p.detail >> 16) > REPLY_SLOTS ||
            p.sequence - first_ > next_ - first_ || p.value - first_ > p.sequence - first_ ||
            (int32_t)(p.sequence - acked_) < 0 || (int32_t)(p.value - consumed_) < 0)
            return false;
        acked_ = p.sequence;
        consumed_ = p.value;
        state_ = p.detail & 127;
        seen_us_ = now_us;
        return true;
    }
    size_t Control(uint8_t* wire, size_t capacity, bool held, bool done, bool cancel,
                   int64_t now_us) {
        if (!token_ || (control_us_ && now_us - control_us_ < 50000))
            return 0;
        uint8_t op = 0;
        if (!begun())
            op = REPLY_BEGIN;
        else if (cancel && !cancelled())
            op = REPLY_CANCEL;
        else if (!cancel && !held && !(state_ & REPLY_COMMITTED))
            op = REPLY_COMMIT;
        else if (!cancel && done && !(state_ & REPLY_FINISHED))
            op = REPLY_DONE;
        if (!op)
            return 0;
        reply_packet_t p{};
        p.session = session_;
        p.generation = generation_;
        p.rate = rate_;
        p.token = token_;
        p.op = op;
        p.sequence = op == REPLY_DONE ? next_ : first_;
        const auto bytes = reply_encode(&p, wire, capacity);
        if (bytes)
            control_us_ = now_us;
        return bytes;
    }
    size_t Audio(const int16_t* pcm, uint8_t* wire, size_t capacity, uint8_t* index,
                 int64_t now_us) {
        if (!CanSend(now_us))
            return 0;
        uint8_t encoded[164];
        const auto bytes = ima_adpcm_encode(pcm, rate_ / 50, 1, encoded, sizeof(encoded), index);
        if (!bytes)
            return 0;
        reply_packet_t p{};
        p.session = session_;
        p.generation = generation_;
        p.rate = rate_;
        p.token = token_;
        p.op = REPLY_AUDIO;
        p.sequence = next_;
        p.payload = encoded;
        p.bytes = bytes;
        const auto total = reply_encode(&p, wire, capacity);
        if (total && total <= sizeof(storage_->packets[0].wire)) {
            auto& saved = storage_->packets[next_ % 32];
            saved.bytes = total;
            memcpy(saved.wire, wire, total);
            ++next_;
            return total;
        }
        return 0;
    }
    const Cached* Retry(int64_t now_us) {
        if (!storage_ || !begun() || acked_ == next_ || cancelled() ||
            (retry_us_ && now_us - retry_us_ < 60000))
            return nullptr;
        retry_us_ = now_us;
        return &storage_->packets[acked_ % 32];
    }
    uint32_t consumed() const { return consumed_; }

private:
    Storage* storage_ = nullptr;
    uint64_t session_ = 0, token_ = 0;
    uint32_t generation_ = 0, first_ = 0, next_ = 0, acked_ = 0, consumed_ = 0;
    unsigned rate_ = 0, state_ = 0;
    int64_t seen_us_ = 0, began_us_ = 0, control_us_ = 0, retry_us_ = 0;
};
