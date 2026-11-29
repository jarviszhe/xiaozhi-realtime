#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>

// Time-diverse copies of independently decodable HFAP ADPCM packets. The
// caller owns fixed storage (PSRAM where available) and clears it on route or
// session changes. Copies retain the original sequence/timestamp/payload.
class PhoneMediaRedundancy {
public:
    static constexpr size_t kSlots = 7, kDatagramBytes = 32 + 4 + 320 / 2;
    struct Packet {
        int64_t sent_us;
        uint32_t sequence;
        uint16_t bytes;
        uint8_t data[kDatagramBytes];
    };
    struct Storage {
        Packet packets[kSlots];
    };
    void Attach(Storage* storage) {
        storage_ = storage;
        Reset();
    }
    void Reset() {
        next_ = 0;
        if (storage_)
            for (auto& p : storage_->packets)
                p.bytes = 0;
    }
    bool Remember(uint32_t sequence, const uint8_t* data, size_t bytes, int64_t now_us) {
        if (!storage_ || !data || !bytes || bytes > kDatagramBytes)
            return false;
        auto& p = storage_->packets[next_];
        p.sequence = sequence;
        p.sent_us = now_us;
        p.bytes = bytes;
        std::memcpy(p.data, data, bytes);
        next_ = (next_ + 1) % kSlots;
        return true;
    }
    const Packet* Find(uint32_t sequence, int64_t now_us) const {
        if (storage_)
            for (const auto& p : storage_->packets)
                if (p.bytes && p.sequence == sequence && now_us >= p.sent_us &&
                    now_us - p.sent_us <= 180000)
                    return &p;
        return nullptr;
    }

private:
    Storage* storage_ = nullptr;
    size_t next_ = 0;
};
