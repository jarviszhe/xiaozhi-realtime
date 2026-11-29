#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>

// One unsent datagram, in caller-owned storage. Temporary socket pressure must
// not discard an already consumed speech frame. The media worker keeps receiving
// between attempts; it never waits here or grows a queue. Reset on every epoch.
class PhoneMediaSubmission {
public:
    struct Storage {
        uint8_t data[672];
    };
    void Attach(Storage* storage) {
        storage_ = storage;
        Reset();
    }
    void Reset() { bytes_ = 0; }
    bool Hold(const uint8_t* data, size_t bytes, int64_t now_us) {
        if (!storage_ || bytes_ || !data || !bytes || bytes > sizeof(storage_->data))
            return false;
        std::memcpy(storage_->data, data, bytes);
        bytes_ = bytes;
        began_us_ = now_us;
        Failed(now_us);
        return true;
    }
    bool active() const { return bytes_ != 0; }
    bool Expired(int64_t now_us) const { return active() && now_us - began_us_ >= 80000; }
    bool Due(int64_t now_us) const { return active() && !Expired(now_us) && now_us >= next_us_; }
    void Failed(int64_t now_us) { next_us_ = now_us + 10000; }
    const uint8_t* data() const { return storage_->data; }
    size_t bytes() const { return bytes_; }
    int64_t age_us(int64_t now_us) const { return now_us - began_us_; }

private:
    Storage* storage_ = nullptr;
    size_t bytes_ = 0;
    int64_t began_us_ = 0, next_us_ = 0;
};
