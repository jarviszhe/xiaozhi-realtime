#pragma once

#include <cstdint>

// Serialized by the protocol's response mutex. Generation can overlap the
// continuation margin, but no reply samples may leave the held source yet.
class PhoneTurnGate {
public:
    static constexpr unsigned kSilenceMs = 200, kProtectedPauseMs = 800;
    // Phone input is batched, and cancelled response.done was observed just
    // before its speech_started. Leave room for event delivery too.
    static constexpr unsigned kEventMarginMs = 200;
    void Reset() {
        speaking_ = sealed_ = false;
        stopped_us_ = 0;
        last_voice_us_ = 0;
    }
    // VAD events can trail already submitted continuation audio. Energy from
    // the actual input is an additional veto, never a replacement for VAD.
    void InputVoice(int64_t now_us) {
        if (!sealed_ && now_us > last_voice_us_)
            last_voice_us_ = now_us;
    }
    bool SpeechStarted() {
        if (sealed_)
            return false;
        speaking_ = true;
        stopped_us_ = 0;
        return true;
    }
    void SpeechStopped(int64_t now_us) {
        if (!sealed_) {
            speaking_ = false;
            stopped_us_ = now_us;
        }
    }
    bool AcceptsReply() const { return !speaking_ && !sealed_ && stopped_us_ > 0; }
    bool CanRelease(int64_t now_us, bool has_audio) const {
        return has_audio && AcceptsReply() && now_us >= stopped_us_ &&
               (!last_voice_us_ ||
                (now_us >= last_voice_us_ &&
                 now_us - last_voice_us_ >= kProtectedPauseMs * INT64_C(1000))) &&
               now_us - stopped_us_ >=
                   (kProtectedPauseMs - kSilenceMs + kEventMarginMs) * INT64_C(1000);
    }
    void Seal() { sealed_ = true; }

private:
    bool speaking_ = false, sealed_ = false;
    int64_t stopped_us_ = 0, last_voice_us_ = 0;
};
