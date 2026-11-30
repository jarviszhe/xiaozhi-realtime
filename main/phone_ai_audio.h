#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

// Fixed storage, caller-owned lifetime. No allocations in the paced media path.
class PhonePcmRing {
public:
    void Attach(int16_t* memory, size_t capacity) {
        data_ = memory;
        capacity_ = capacity;
        Clear();
    }
    void Clear() { read_ = size_ = 0; }
    size_t size() const { return size_; }
    bool Push(const int16_t* data, size_t count) {
        if (!data_ || count > capacity_ - size_)
            return false;
        for (size_t i = 0; i < count; ++i)
            data_[(read_ + size_ + i) % capacity_] = data[i];
        size_ += count;
        return true;
    }
    size_t Pop(int16_t* output, size_t count) {
        const size_t copied = std::min(count, size_);
        for (size_t i = 0; i < copied; ++i)
            output[i] = data_[(read_ + i) % capacity_];
        if (capacity_)
            read_ = (read_ + copied) % capacity_;
        size_ -= copied;
        std::fill(output + copied, output + count, 0);
        return copied;
    }

private:
    int16_t* data_ = nullptr;
    size_t capacity_ = 0, read_ = 0, size_ = 0;
};

// Preserve the 20 ms media clock after a short task scheduling stall. The caller
// still sends at most one packet per yielded iteration; bound catch-up debt so
// a long suspension cannot cause an unbounded burst of overdue datagrams.
class PhoneMediaClock {
public:
    void Reset() { next_us_ = 0; }
    bool Due(int64_t now_us) const { return now_us >= next_us_; }
    void Sent(int64_t now_us) {
        next_us_ = next_us_ ? std::max(next_us_ + INT64_C(20000), now_us - INT64_C(100000))
                            : now_us + INT64_C(20000);
    }

private:
    int64_t next_us_ = 0;
};

// The phone clock cannot stop while cloud PCM arrives in irregular chunks.
// Hold complete source frames before starting/restarting instead of consuming a
// partial frame and splicing silence into every cloud chunk. Callers provide
// storage (PSRAM on the phone board) and serialize producer/consumer access.
class PhoneAiPlayout {
public:
    static constexpr size_t kRate = 24000, kFrame = kRate / 50;
    static constexpr unsigned kBaseMs = 800, kRecoveryMs = 960, kMaximumMs = 2400;
    enum class Frame { Idle, Prefill, Audio, Refill };
    struct Stats {
        uint32_t received = 0, played = 0, underruns = 0;
        uint32_t prefill_frames = 0, refill_frames = 0, tail_padding = 0;
        uint32_t first_play_delay_ms = 0, arrival_gap_max_ms = 0;
        uint32_t minimum_queued = UINT32_MAX;
    };
    void Attach(int16_t* data, size_t capacity) { queue_.Attach(data, capacity); }
    void Reset() {
        queue_.Clear();
        stats_ = {};
        active_ = done_ = playing_ = started_ = held_ = false;
        first_us_ = last_us_ = 0;
        first_samples_ = 0;
        target_ms_ = kBaseMs;
    }
    void Begin() {
        Reset();
        active_ = true;
    }
    // Stop immediately without erasing the last reply's diagnostic counters
    // or caller-owned PCM bytes. A later Begin/Reset isolates the next reply.
    void Abort() {
        queue_.Clear();
        active_ = done_ = playing_ = false;
    }
    void Finish() { done_ = true; }
    void Hold() { held_ = true; }
    void Release() { held_ = false; }
    bool held() const { return held_; }
    bool Push(const int16_t* pcm, size_t count, int64_t now_us) {
        if (!active_ || done_ || !count || !queue_.Push(pcm, count))
            return false;
        if (!stats_.received) {
            first_us_ = now_us;
            first_samples_ = count;
        } else {
            stats_.arrival_gap_max_ms = std::max<uint32_t>(
                stats_.arrival_gap_max_ms, std::max<int64_t>(0, now_us - last_us_) / 1000);
        }
        last_us_ = now_us;
        stats_.received += count;
        if (!started_) {
            // Observe delivery falling behind realtime before the first word.
            // A healthy stream starts with 800 ms; a slow stream needs reserve.
            // Recompute from current lag so catch-up can release a stale high
            // initial target. Once started, underrun recovery retains its own
            // larger reserve; delivery catch-up cannot shrink that reserve.
            const int64_t supplied_ms = (stats_.received - first_samples_) / (kRate / 1000);
            const int64_t lag_ms = (now_us - first_us_) / 1000 - supplied_ms;
            target_ms_ = unsigned(std::clamp<int64_t>(kBaseMs + 2 * lag_ms, kBaseMs, kMaximumMs));
        }
        return true;
    }
    bool ReadyForPlayback(int64_t now_us) const {
        if (!active_ || !stats_.received || !queue_.size())
            return false;
        if (done_ || playing_)
            return true;
        const size_t target_samples = target_ms_ * (kRate / 1000);
        const bool initial_slack = !started_ && now_us - first_us_ >= 800000 &&
                                   queue_.size() >= kBaseMs * (kRate / 1000) &&
                                   queue_.size() + 2 * kFrame >= target_samples;
        return queue_.size() >= target_samples || initial_slack;
    }
    Frame Pop(int16_t* pcm, int64_t now_us) {
        std::fill(pcm, pcm + kFrame, 0);
        if (!active_ || !stats_.received || (done_ && !queue_.size()))
            return Frame::Idle;
        if (held_)
            return Frame::Prefill;
        if (!playing_) {
            // Once initial waiting approaches one second, do not wait an
            // entire cloud chunk merely to cover <=40ms of adaptive reserve.
            // Keep the startup base, never apply this to recovery, and do not
            // impose a deadline that starts a genuinely slow stream too soon.
            if (!ReadyForPlayback(now_us)) {
                ++(started_ ? stats_.refill_frames : stats_.prefill_frames);
                return started_ ? Frame::Refill : Frame::Prefill;
            }
            playing_ = true;
            if (!started_) {
                stats_.first_play_delay_ms = std::max<int64_t>(0, now_us - first_us_) / 1000;
                started_ = true;
            }
        }
        if (!done_ && queue_.size() < kFrame) {
            playing_ = false;
            ++stats_.underruns;
            ++stats_.refill_frames;
            target_ms_ = std::min(kMaximumMs, std::max(kRecoveryMs, target_ms_ + kRecoveryMs));
            return Frame::Refill;
        }
        const auto copied = queue_.Pop(pcm, kFrame);
        stats_.played += copied;
        stats_.tail_padding += kFrame - copied;
        stats_.minimum_queued = std::min<uint32_t>(stats_.minimum_queued, queue_.size());
        return Frame::Audio;
    }
    // Transfer availability is independent of permission to play. The peer
    // retains this reply inaudibly until COMMIT and owns all playout reserves.
    Frame PopForward(int16_t* pcm, int64_t now_us) {
        if (!active_ || !stats_.received || (done_ && !queue_.size()))
            return Frame::Idle;
        if (queue_.size() < kFrame && !done_)
            return Frame::Prefill;
        if (!started_) {
            stats_.first_play_delay_ms = std::max<int64_t>(0, now_us - first_us_) / 1000;
            started_ = true;
        }
        const auto copied = queue_.Pop(pcm, kFrame);
        stats_.played += copied;
        stats_.tail_padding += kFrame - copied;
        return Frame::Audio;
    }
    bool done() const { return done_; }
    size_t size() const { return queue_.size(); }
    unsigned target_ms() const { return target_ms_; }
    bool drained() const { return done_ && !queue_.size(); }
    const Stats& stats() const { return stats_; }

private:
    PhonePcmRing queue_;
    Stats stats_;
    bool active_ = false, done_ = false, playing_ = false, started_ = false, held_ = false;
    int64_t first_us_ = 0, last_us_ = 0;
    size_t first_samples_ = 0;
    unsigned target_ms_ = kBaseMs;
};

// Streaming rational FIR: telephone 8/16 kHz <-> cloud 16/24 kHz.
// Causal history survives 20 ms packets, is reset on every media/route epoch,
// and filters before downsampling to avoid folding high frequencies into HFP.
class PhoneRateConverter {
public:
    bool Configure(unsigned source, unsigned target) {
        if (!source || !target || source % 50 || target % 50)
            return false;
        source_ = source;
        target_ = target;
        unsigned a = source, b = target;
        while (b) {
            const unsigned r = a % b;
            a = b;
            b = r;
        }
        phases_ = target / a;
        if (phases_ > 3)
            return false;
        constexpr double pi = 3.14159265358979323846;
        const double cutoff = .45 * std::min(1.0, double(target) / source);
        for (unsigned phase = 0; phase < phases_; ++phase) {
            double sum = 0;
            for (size_t j = 0; j < kTaps; ++j) {
                const double x = double(j) + double(phase) / phases_ - (kTaps - 1) / 2.;
                const double sinc =
                    std::abs(x) < 1e-10 ? 2 * cutoff : std::sin(2 * pi * cutoff * x) / (pi * x);
                const double window = .5 - .5 * std::cos(2 * pi * j / (kTaps - 1));
                coeffs_[phase][j] = sinc * window;
                sum += coeffs_[phase][j];
            }
            for (auto& c : coeffs_[phase])
                c /= sum;
        }
        Reset();
        return true;
    }
    void Reset() { history_.fill(0); }
    bool Process(const int16_t* input, size_t count, int16_t* output, size_t capacity) {
        if (!source_ || count != source_ / 50 || capacity < target_ / 50)
            return false;
        if (source_ == target_) {
            std::copy(input, input + count, output);
            return true;
        }
        for (size_t i = 0; i < target_ / 50; ++i) {
            const size_t numerator = i * source_;
            const size_t index = numerator / target_;
            const unsigned phase = (numerator % target_) * phases_ / target_;
            // S3 has single-precision hardware FP. Double multiply/add in this
            // 49-tap, 50-frames/s path invokes software arithmetic and can make
            // the media clock run late while TLS and SD are also active.
            float value = 0;
            for (size_t j = 0; j < kTaps; ++j) {
                const int sample = int(index) - int(j);
                value +=
                    coeffs_[phase][j] * (sample >= 0 ? input[sample] : history_[kTaps + sample]);
            }
            output[i] = int16_t(std::clamp(std::lroundf(value), -32768L, 32767L));
        }
        std::copy(input + count - kTaps, input + count, history_.begin());
        return true;
    }

private:
    static constexpr size_t kTaps = 49;
    unsigned source_ = 0, target_ = 0, phases_ = 0;
    std::array<int16_t, kTaps> history_{};
    std::array<std::array<float, kTaps>, 3> coeffs_{};
};
