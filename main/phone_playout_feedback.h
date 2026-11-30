#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

// One media-task owner. HFAP STATUS describes the actual HFP consumer position,
// not the phone clock or an acknowledgement of individual media delivery.
class PhonePlayoutFeedback {
public:
    void Reset(uint64_t session = 0, uint32_t generation = 0, unsigned rate = 0) {
        session_ = session;
        generation_ = generation;
        rate_ = rate;
        have_ = false;
        seen_us_ = 0;
        consumed_ = queued_ = status_sequence_ = 0;
    }
    bool Accept(const uint8_t* data, size_t bytes, uint32_t next_sent, int64_t now_us) {
        if (!data || bytes != 40 || std::memcmp(data, "HFAP", 4) || data[4] != 1 || data[5] != 8 ||
            data[6] != 1 || data[7] != 1 || !session_ || !generation_ ||
            (rate_ != 8000 && rate_ != 16000) ||
            ((uint64_t(Read32(data + 8)) << 32) | Read32(data + 12)) != session_ ||
            Read32(data + 16) != generation_ || Read32(data + 24) || Read16(data + 28) != rate_ ||
            Read16(data + 30) != 8)
            return false;
        const uint32_t serial = Read32(data + 20), consumed = Read32(data + 32);
        const uint32_t queued = Read32(data + 36), sent = next_sent * (rate_ / 50);
        const uint32_t outstanding = sent - consumed;
        // Bounded modulo comparisons cover sample/packet wrap without accepting
        // a future consumer, an old STATUS, or impossible advertised queue space.
        if (outstanding > 64 * (rate_ / 50) || queued > outstanding ||
            (have_ &&
             (int32_t(serial - status_sequence_) <= 0 || int32_t(consumed - consumed_) < 0)))
            return false;
        status_sequence_ = serial;
        consumed_ = consumed;
        queued_ = queued;
        seen_us_ = now_us;
        have_ = true;
        return true;
    }
    bool Fresh(int64_t now_us) const {
        return have_ && now_us >= seen_us_ && now_us - seen_us_ <= 300000;
    }
    bool ReadyToShare(int64_t now_us) const {
        return Fresh(now_us) && queued_ >= rate_ * 300 / 1000;
    }
    bool Allows(uint32_t next_sent, int64_t now_us) const {
        if (!have_ || !rate_)
            return false;
        // A stale report disables accelerated transfer. At the normal 20ms
        // clock allow bounded progress, leaving eight of the 64 slots unused.
        const uint32_t limit = Fresh(now_us) ? rate_ / 2 : 56 * (rate_ / 50);
        const uint32_t outstanding = next_sent * (rate_ / 50) - consumed_;
        return outstanding < limit;
    }
    bool Passed(uint32_t end_sequence) const {
        return have_ && int32_t(consumed_ - end_sequence * (rate_ / 50)) >= 0;
    }
    uint32_t queued_samples() const { return queued_; }
    uint32_t consumed_samples() const { return consumed_; }

private:
    static uint16_t Read16(const uint8_t* p) { return (uint16_t(p[0]) << 8) | p[1]; }
    static uint32_t Read32(const uint8_t* p) {
        return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
    }
    uint64_t session_ = 0;
    uint32_t generation_ = 0, consumed_ = 0, queued_ = 0, status_sequence_ = 0;
    unsigned rate_ = 0;
    int64_t seen_us_ = 0;
    bool have_ = false;
};
