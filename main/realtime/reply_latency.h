#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

// Caller serializes access. Fixed diagnostic state; never changes audio/VAD.
// A successful API submission is not a TCP acknowledgement or RF timestamp.
class RealtimeReplyLatency {
public:
    static constexpr std::array<unsigned, 4> kThresholds{50, 100, 200, 500};
    struct Snapshot {
        uint32_t turn = 0;
        std::array<int64_t, 4> last_voice_us{};
        int64_t vad_us = 0, created_us = 0, first_audio_us = 0, decoded_us = 0;
    };
    static unsigned VoiceMask(const uint8_t* pcm, size_t bytes) {
        if (!pcm || !bytes || bytes % 2)
            return 0;
        uint64_t squares = 0;
        for (size_t i = 0; i < bytes; i += 2) {
            const int32_t sample = int16_t(uint16_t(pcm[i]) | (uint16_t(pcm[i + 1]) << 8));
            squares += int64_t(sample) * sample;
        }
        unsigned mask = 0;
        for (size_t i = 0; i < kThresholds.size(); ++i)
            if (squares >= uint64_t(kThresholds[i]) * kThresholds[i] * (bytes / 2))
                mask |= 1u << i;
        return mask;
    }
    uint32_t Begin() {
        const auto next = state_.turn + 1;
        state_ = {};
        continued_voice_us_ = {};
        state_.turn = next;
        armed_ = true;
        return next;
    }
    uint32_t turn() const { return state_.turn; }
    void Sent(uint32_t turn, unsigned voiced, bool success, int64_t completed_us) {
        if (!armed_ || turn != state_.turn || !success)
            return;
        // Input can continue while a speculative reply is held. Preserve its
        // endpoint without changing the already published first-audio snapshot.
        auto& last_voice = state_.first_audio_us ? continued_voice_us_ : state_.last_voice_us;
        for (size_t i = 0; i < last_voice.size(); ++i)
            if (voiced & (1u << i))
                last_voice[i] = completed_us;
    }
    void SpeechStopped(int64_t received_us) {
        if (armed_ && !state_.vad_us)
            state_.vad_us = received_us;
    }
    void Created(int64_t received_us) {
        if (armed_ && !state_.created_us)
            state_.created_us = received_us;
    }
    bool FirstAudio(int64_t received_us, int64_t decoded_us, Snapshot& out) {
        if (!armed_ || !state_.created_us || state_.first_audio_us)
            return false;
        state_.first_audio_us = received_us;
        state_.decoded_us = decoded_us;
        out = state_;
        return true;
    }
    void Stop() { armed_ = false; }
    // A continued question invalidates only the speculative reply markers.
    // Keep submitted input and the same turn until a reply is actually played.
    void ContinueInput() {
        for (size_t i = 0; i < state_.last_voice_us.size(); ++i)
            if (continued_voice_us_[i] > state_.last_voice_us[i])
                state_.last_voice_us[i] = continued_voice_us_[i];
        continued_voice_us_ = {};
        state_.vad_us = state_.created_us = state_.first_audio_us = state_.decoded_us = 0;
    }

private:
    Snapshot state_;
    std::array<int64_t, 4> continued_voice_us_{};
    bool armed_ = false;
};
