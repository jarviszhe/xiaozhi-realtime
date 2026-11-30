#include "aliyun_protocol.h"
#include "audio_base64.h"

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <cJSON.h>
#include <mbedtls/base64.h>

#include <algorithm>
#include <cstring>
#include <vector>

#include "application.h"
#include "board.h"
#include "debug_trace.h"
#if CONFIG_PHONE_ESPNOW_MEDIA
#include "espnow_media.h"
#endif
#include "system_info.h"

namespace {
constexpr char kTag[] = "AliyunRealtime";
constexpr EventBits_t kCreated = BIT0;
constexpr EventBits_t kUpdated = BIT1;
constexpr EventBits_t kError = BIT2;

void LogTlsMemory(const char* phase) {
    constexpr uint32_t internal = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    constexpr uint32_t external = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    ESP_LOGI(kTag,
             "TLS_MEMORY phase=%s internal_free=%u internal_min=%u internal_largest=%u dma_free=%u "
             "dma_largest=%u psram_free=%u psram_largest=%u",
             phase, (unsigned)heap_caps_get_free_size(internal),
             (unsigned)heap_caps_get_minimum_free_size(internal),
             (unsigned)heap_caps_get_largest_free_block(internal),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA),
             (unsigned)heap_caps_get_free_size(external),
             (unsigned)heap_caps_get_largest_free_block(external));
}

const char* StringValue(const cJSON* object, const char* name) {
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(object, name);
    return cJSON_IsString(item) ? item->valuestring : nullptr;
}

std::string SessionUpdate(bool manual, unsigned silence_ms = 800) {
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "session.update");
    cJSON* session = cJSON_AddObjectToObject(root, "session");
    cJSON* modalities = cJSON_AddArrayToObject(session, "modalities");
    cJSON_AddItemToArray(modalities, cJSON_CreateString("text"));
    cJSON_AddItemToArray(modalities, cJSON_CreateString("audio"));
    if (manual) {
        cJSON_AddNullToObject(session, "turn_detection");
    } else {
        cJSON* vad = cJSON_AddObjectToObject(session, "turn_detection");
        cJSON_AddStringToObject(vad, "type", "server_vad");
        cJSON_AddNumberToObject(vad, "threshold", 0.5);
        cJSON_AddNumberToObject(vad, "silence_duration_ms", silence_ms);
    }
    cJSON* transcription = cJSON_AddObjectToObject(session, "input_audio_transcription");
    cJSON_AddStringToObject(transcription, "model", "qwen3-asr-flash-realtime");
    cJSON* audio = cJSON_AddObjectToObject(session, "audio");
    cJSON* input = cJSON_AddObjectToObject(audio, "input");
    cJSON* format = cJSON_AddObjectToObject(input, "format");
    cJSON_AddStringToObject(format, "type", "pcm");
    cJSON_AddNumberToObject(format, "sample_rate", 16000);
    cJSON_AddStringToObject(format, "sample_format", "s16le");
    cJSON_AddNumberToObject(format, "channels", 1);
    cJSON_AddStringToObject(format, "packing", "interleaved");
    cJSON_AddStringToObject(format, "channel_layout", "mono");
    cJSON* output = cJSON_AddObjectToObject(audio, "output");
    cJSON_AddStringToObject(output, "voice", "Tina");
    format = cJSON_AddObjectToObject(output, "format");
    cJSON_AddStringToObject(format, "type", "pcm");
    cJSON_AddNumberToObject(format, "sample_rate", 24000);
    char* json = cJSON_PrintUnformatted(root);
    std::string result = json ? json : "";
    cJSON_free(json);
    cJSON_Delete(root);
    return result;
}
}  // namespace

AliyunProtocol::AliyunProtocol(AliyunRealtimeConfig config) : config_(std::move(config)) {
    ready_events_ = xEventGroupCreate();
    DebugTrace::Instance().Configure(config_);
    server_sample_rate_ = 24000;
    server_frame_duration_ = 20;
}

AliyunProtocol::~AliyunProtocol() {
    CloseAudioChannel();
    vEventGroupDelete(ready_events_);
}

bool AliyunProtocol::Start() { return true; }

bool AliyunProtocol::OpenAudioChannel() {
    if (!config_.IsReady())
        return false;
    xEventGroupClearBits(ready_events_, kCreated | kUpdated | kError);
    error_occurred_ = false;
    DebugTrace::Instance().Open("manual");
    trace_open_.store(true);
    const uint32_t generation = ++connection_generation_;
    manual_.store(true);
    std::shared_ptr<WebSocket> socket = Board::GetInstance().GetNetwork()->CreateWebSocket(1);
    std::atomic_store(&websocket_, socket);
    if (!socket) {
        CloseAudioChannel();
        return false;
    }
    std::string authorization = "Bearer " + config_.api_key;
    socket->SetHeader("Authorization", authorization.c_str());
    socket->SetHeader("Device-Id", SystemInfo::GetMacAddress().c_str());
    socket->SetHeader("X-Trace-Boot-Id", DebugTrace::Instance().BootId().c_str());
    socket->SetHeader("X-Trace-Session-Id", DebugTrace::Instance().TraceId().c_str());
    socket->OnData([this, generation](const char* data, size_t len, bool binary) {
        if (generation == connection_generation_.load() && !binary && len <= 256 * 1024) {
            HandleEvent(data, len, generation);
        }
    });
    socket->OnError([this, generation](const NetworkError& error) {
        if (generation != connection_generation_.load())
            return;
        ESP_LOGE(kTag, "WebSocket transport error: %s", error.ToString().c_str());
        LogTlsMemory("transport_error");
        xEventGroupSetBits(ready_events_, kError);
    });
    std::weak_ptr<WebSocket> weak = socket;
    socket->OnPing([weak](const char* data, size_t len) {
        Application::GetInstance().Schedule([weak, value = std::string(data, len)]() {
            if (auto socket = weak.lock())
                socket->SendPong(value.data(), value.size());
        });
    });
    socket->OnDisconnected([this, generation]() {
        if (generation != connection_generation_.load())
            return;
        xEventGroupSetBits(ready_events_, kError);
        listening_.store(false);
        ++connection_generation_;
        {
            std::lock_guard<std::mutex> lock(response_mutex_);
            response_.Invalidate();
        }
        if (trace_open_.exchange(false))
            DebugTrace::Instance().Close();
        if (on_audio_channel_closed_)
            on_audio_channel_closed_();
    });
    const auto url = config_.WebSocketUrl();
    ESP_LOGI(kTag, "Opening WebSocket url=%s direct=%d", url.c_str(),
             config_.websocket_url.empty() ? 1 : 0);
    LogTlsMemory("before_connect");
    auto connected = socket->Connect(url.c_str());
    if (!connected) {
        LogTlsMemory("connect_failed");
        ESP_LOGE(kTag, "WebSocket connect failed: %s", connected.error().ToString().c_str());
        CloseAudioChannel();
        return false;
    }
    auto bits = xEventGroupWaitBits(ready_events_, kCreated | kError, pdTRUE, pdFALSE,
                                    pdMS_TO_TICKS(10000));
    if (generation != connection_generation_.load() || !(bits & kCreated) || (bits & kError)) {
        CloseAudioChannel();
        return false;
    }
    if (!SendText(SessionUpdate(true))) {
        CloseAudioChannel();
        return false;
    }
    bits = xEventGroupWaitBits(ready_events_, kUpdated | kError, pdTRUE, pdFALSE,
                               pdMS_TO_TICKS(10000));
    if (generation != connection_generation_.load() || !(bits & kUpdated) || (bits & kError)) {
        CloseAudioChannel();
        return false;
    }
    if (on_audio_channel_opened_)
        on_audio_channel_opened_();
    LogTlsMemory("channel_ready");
    return true;
}

void AliyunProtocol::CloseAudioChannel(bool) {
    ++connection_generation_;
    listening_.store(false);
    waiting_commit_.store(false);
    {
        std::lock_guard<std::mutex> lock(latency_mutex_);
        reply_latency_.Stop();
    }
    {
        std::lock_guard<std::mutex> lock(response_mutex_);
        response_.Invalidate();
        phone_turn_enabled_.store(false);
        phone_reply_pending_ = false;
        phone_reply_has_audio_ = false;
        phone_cancel_pending_ = 0;
        phone_reply_transcript_.clear();
    }
    auto socket = std::atomic_exchange(&websocket_, std::shared_ptr<WebSocket>{});
    const bool was_open = static_cast<bool>(socket);
    socket.reset();
    if (trace_open_.exchange(false)) {
        DebugTrace::Instance().Close();
    }
    if (was_open && on_audio_channel_closed_) {
        on_audio_channel_closed_();
    }
}

bool AliyunProtocol::IsAudioChannelOpened() const {
    auto socket = std::atomic_load(&websocket_);
    return socket && socket->IsConnected() && !error_occurred_;
}

bool AliyunProtocol::SendText(const std::string& text) {
    auto socket = std::atomic_load(&websocket_);
    bool sent = socket && socket->IsConnected() && !error_occurred_ && socket->Send(text);
    DebugTrace::Instance().WebSocketTx(text.data(), text.size(), sent);
    return sent;
}

bool AliyunProtocol::SendAudio(std::unique_ptr<AudioStreamPacket> packet) {
    if (!listening_.load() || !packet || !packet->pcm || packet->payload.empty() ||
        packet->payload.size() > 19200)
        return false;
    size_t encoded_length = 0;
    std::string encoded(4 * ((packet->payload.size() + 2) / 3) + 1, '\0');
    if (mbedtls_base64_encode(reinterpret_cast<unsigned char*>(encoded.data()), encoded.size(),
                              &encoded_length, packet->payload.data(), packet->payload.size()) != 0)
        return false;
    encoded.resize(encoded_length);
    DebugTrace::Instance().Pcm(true, packet->payload.data(), packet->payload.size(), 16000);
    const unsigned voiced =
        RealtimeReplyLatency::VoiceMask(packet->payload.data(), packet->payload.size());
    if (phone_turn_enabled_.load() && (voiced & 2u)) {
        std::lock_guard<std::mutex> lock(response_mutex_);
        phone_turn_gate_.InputVoice(esp_timer_get_time());
    }
    uint32_t turn;
    {
        std::lock_guard<std::mutex> lock(latency_mutex_);
        turn = reply_latency_.turn();
    }
    const bool sent =
        SendText("{\"type\":\"input_audio_buffer.append\",\"audio\":\"" + encoded + "\"}");
    const int64_t completed_us = esp_timer_get_time();
#if CONFIG_PHONE_ESPNOW_MEDIA
    espnow_media_trace_upload(packet->phone_media_session, packet->phone_media_generation,
                              packet->phone_media_sequence, sent, (voiced & 2u) != 0, completed_us);
#endif
    {
        std::lock_guard<std::mutex> lock(latency_mutex_);
        reply_latency_.Sent(turn, voiced, sent, completed_us);
    }
    return sent;
}

void AliyunProtocol::SendStartListening(ListeningMode mode) {
    phone_turn_enabled_.store(false);
    StartListening(mode, 800);
}

void AliyunProtocol::SendStartPhoneListening() {
    {
        std::lock_guard<std::mutex> lock(response_mutex_);
#if CONFIG_PHONE_ESPNOW_MEDIA
        phone_turn_enabled_.store(true);
#else
        phone_turn_enabled_.store(false);
#endif
        phone_turn_gate_.Reset();
        phone_reply_pending_ = false;
        phone_reply_has_audio_ = false;
        phone_cancel_pending_ = 0;
        phone_reply_transcript_.clear();
    }
    StartListening(kListeningModeAutoStop,
                   phone_turn_enabled_.load() ? PhoneTurnGate::kSilenceMs : 800);
}

bool AliyunProtocol::PollPhoneTurn() {
    std::lock_guard<std::mutex> lock(response_mutex_);
    if (!phone_turn_enabled_.load())
        return false;
    // This worker also owns input writes. Never send a delayed cancellation
    // against a later response; server VAD may already have cancelled the old one.
    if (phone_cancel_pending_) {
        if (phone_cancel_pending_ == ResponseToken()) {
            cancel_event_id_ = "cancel_" + std::to_string(phone_cancel_pending_);
            SendText("{\"type\":\"response.cancel\",\"event_id\":\"" + cancel_event_id_ + "\"}");
        }
        phone_cancel_pending_ = 0;
    }
    if (!phone_reply_pending_ ||
        !phone_turn_gate_.CanRelease(esp_timer_get_time(), phone_reply_has_audio_))
        return false;
    const uint64_t token = ResponseToken();
    // Seal the input and release held PCM while serialized with speech_started.
    // The bridge never emits any samples from a reply that can still be cancelled.
    if (!on_phone_reply_release_) {
        SetError("Phone reply release failed");
        return false;
    }
    // Keep input open during source prefill. False means that the held source
    // still needs PCM; release it only when it can actually start playback.
    if (!on_phone_reply_release_(token))
        return false;
    listening_.store(false);
    phone_turn_gate_.Seal();
    if (!phone_reply_transcript_.empty() && on_transcript_)
        on_transcript_(false, phone_reply_transcript_);
    phone_reply_transcript_.clear();
    ESP_LOGI(kTag, "PHONE_TURN sealed token=%llu protected_pause_ms=%u event_margin_ms=%u",
             (unsigned long long)token, PhoneTurnGate::kProtectedPauseMs,
             PhoneTurnGate::kEventMarginMs);
    return true;
}

void AliyunProtocol::StartListening(ListeningMode mode, unsigned silence_ms) {
    const bool manual = mode == kListeningModeManualStop;
    if (mode == kListeningModeRealtime)
        return;
    if (manual_.load() != manual || (!manual && vad_silence_ms_ != silence_ms)) {
        if (!SendText(SessionUpdate(manual, silence_ms)))
            return;
        vad_silence_ms_ = silence_ms;
        manual_.store(manual);
        ESP_LOGI(kTag, "Listening config manual=%d silence_ms=%u", manual, silence_ms);
    }
    {
        std::lock_guard<std::mutex> lock(latency_mutex_);
        reply_latency_.Begin();
    }
    listening_.store(true);
    const char* name = manual ? "manual" : "auto";
    DebugTrace::Instance().SetMode(name);
    DebugTrace::Instance().Event("listening_start", name);
}

void AliyunProtocol::SendStopListening() {
    listening_.store(false);
    DebugTrace::Instance().Event("listening_stop");
    if (manual_.load() && !waiting_commit_.exchange(true)) {
        if (!SendText("{\"type\":\"input_audio_buffer.commit\"}"))
            waiting_commit_.store(false);
    }
}

void AliyunProtocol::SendAbortSpeaking(AbortReason) {
    bool active;
    uint64_t token;
    {
        std::lock_guard<std::mutex> lock(response_mutex_);
        active = response_.active();
        response_.Invalidate();
        token = ResponseToken();
    }
    listening_.store(false);
    if (active)
        CancelResponse(token);
}

void AliyunProtocol::CancelResponse(uint64_t token) {
    std::lock_guard<std::mutex> lock(response_mutex_);
    if (token != ResponseToken())
        return;
    cancel_event_id_ = "cancel_" + std::to_string(token);
    SendText("{\"type\":\"response.cancel\",\"event_id\":\"" + cancel_event_id_ + "\"}");
}

uint64_t AliyunProtocol::ResponseToken() const {
    return (static_cast<uint64_t>(connection_generation_.load()) << 32) | response_.generation();
}

bool AliyunProtocol::IsCurrentResponse(uint64_t token) const {
    std::lock_guard<std::mutex> lock(response_mutex_);
    return token == ResponseToken();
}

void AliyunProtocol::SendWakeWordDetected(const std::string&) {}
void AliyunProtocol::SendMcpMessage(const std::string&) {}

void AliyunProtocol::HandleEvent(const char* data, size_t size, uint32_t generation) {
    const int64_t received_us = esp_timer_get_time();
    cJSON* root = cJSON_ParseWithLength(data, size);
    if (!root)
        return;
    const char* type = StringValue(root, "type");
    if (!type) {
        cJSON_Delete(root);
        return;
    }
    const bool audio_delta = strcmp(type, "response.audio.delta") == 0;
    const int64_t parsed_us = esp_timer_get_time();
    DebugTrace::Instance().WebSocketRx(data, size);
    const int64_t traced_us = esp_timer_get_time();
    if (strstr(type, ".delta") == nullptr)
        ESP_LOGI(kTag, "Cloud event type=%s bytes=%u", type, (unsigned)size);
    else
        ESP_LOGD(kTag, "Cloud event type=%s bytes=%u", type, (unsigned)size);
    std::lock_guard<std::mutex> lock(response_mutex_);
    const int64_t locked_us = esp_timer_get_time();
    int64_t decoded_us = locked_us, pcm_traced_us = locked_us;
    if (generation != connection_generation_.load()) {
        cJSON_Delete(root);
        return;
    }
    if (strcmp(type, "session.created") == 0) {
        auto session = cJSON_GetObjectItemCaseSensitive(root, "session");
        const char* id = StringValue(session, "id");
        if (id)
            session_id_ = id;
        xEventGroupSetBits(ready_events_, kCreated);
    } else if (strcmp(type, "session.updated") == 0) {
        const auto* session = cJSON_GetObjectItemCaseSensitive(root, "session");
        const auto* vad = cJSON_GetObjectItemCaseSensitive(session, "turn_detection");
        const auto* silence = cJSON_GetObjectItemCaseSensitive(vad, "silence_duration_ms");
        if (cJSON_IsNumber(silence))
            ESP_LOGI(kTag, "Server VAD acknowledged silence_ms=%d", silence->valueint);
        xEventGroupSetBits(ready_events_, kUpdated);
    } else if (strcmp(type, "input_audio_buffer.speech_started") == 0) {
        if (phone_turn_enabled_.load() && phone_turn_gate_.SpeechStarted()) {
            if (phone_reply_pending_) {
                const uint64_t token = ResponseToken();
                if (!on_phone_reply_cancelled_ || !on_phone_reply_cancelled_(token)) {
                    SetError("Phone speculative reply cancellation failed");
                }
                const bool active = response_.active();
                response_.Invalidate();
                phone_cancel_pending_ = active ? ResponseToken() : 0;
                phone_reply_pending_ = false;
                phone_reply_has_audio_ = false;
                phone_reply_transcript_.clear();
            }
            std::lock_guard<std::mutex> timing_lock(latency_mutex_);
            reply_latency_.ContinueInput();
        }
    } else if (strcmp(type, "input_audio_buffer.speech_stopped") == 0) {
        if (phone_turn_enabled_.load())
            phone_turn_gate_.SpeechStopped(received_us);
        {
            std::lock_guard<std::mutex> timing_lock(latency_mutex_);
            reply_latency_.SpeechStopped(received_us);
        }
        if (on_speech_stopped_)
            on_speech_stopped_();
    } else if (strcmp(type, "input_audio_buffer.committed") == 0) {
        if (waiting_commit_.exchange(false)) {
            Application::GetInstance().Schedule([weak = weak_from_this(), generation]() {
                if (auto protocol = weak.lock();
                    protocol && generation == protocol->connection_generation_.load())
                    protocol->SendText("{\"type\":\"response.create\"}");
            });
        }
    } else if (strcmp(type, "response.created") == 0) {
        const char* id = StringValue(cJSON_GetObjectItemCaseSensitive(root, "response"), "id");
        if (id) {
            if (phone_turn_enabled_.load() && !phone_turn_gate_.AcceptsReply()) {
                // A late automatic response must not replace the identity of
                // the reply already released to the phone. While continuing
                // input, invalidation also isolates queued cancellations.
                if (!phone_reply_pending_)
                    response_.Invalidate();
                ESP_LOGI(kTag, "PHONE_TURN suppressed token=%llu reason=continued_input",
                         (unsigned long long)ResponseToken());
                phone_cancel_pending_ = ResponseToken();
                cJSON_Delete(root);
                return;
            }
            response_.Start(id);
            phone_reply_pending_ = phone_turn_enabled_.load();
            phone_reply_has_audio_ = false;
            {
                std::lock_guard<std::mutex> timing_lock(latency_mutex_);
                reply_latency_.Created(received_us);
            }
            if (!phone_turn_enabled_.load())
                listening_.store(false);
            if (on_response_started_)
                on_response_started_(ResponseToken());
        }
    } else if (strcmp(type, "response.audio.delta") == 0) {
        // Audio deltas can arrive several times per second. Keep this at
        // debug level so normal realtime playback does not spend UART time
        // formatting and transmitting one log line per audio chunk.
        ESP_LOGD(kTag, "PCM delta received");
        const char* delta = StringValue(root, "delta");
        const char* id = StringValue(root, "response_id");
        if (delta && response_.Accepts(id) && on_incoming_audio_) {
            size_t length = strlen(delta);
            if (length <= 128 * 1024) {
                std::vector<uint8_t> pcm(length * 3 / 4 + 4);
                size_t count = 0;
                if ((realtime_audio::DecodeBase64(delta, length, pcm.data(), pcm.size(), count) ||
                     mbedtls_base64_decode(pcm.data(), pcm.size(), &count,
                                           reinterpret_cast<const unsigned char*>(delta),
                                           length) == 0) &&
                    count % 2 == 0) {
                    pcm.resize(count);
                    decoded_us = esp_timer_get_time();
                    RealtimeReplyLatency::Snapshot timing;
                    bool first_audio = false;
                    if (count) {
                        phone_reply_has_audio_ = phone_turn_enabled_.load();
                        std::lock_guard<std::mutex> timing_lock(latency_mutex_);
                        first_audio = reply_latency_.FirstAudio(received_us, decoded_us, timing);
                    }
                    if (first_audio)
                        ESP_LOGI(
                            kTag,
                            "S3_REPLY_LATENCY token=%llu turn=%lu tx50_us=%lld tx100_us=%lld "
                            "tx200_us=%lld tx500_us=%lld vad_us=%lld created_us=%lld "
                            "first_audio_us=%lld decoded_us=%lld",
                            (unsigned long long)ResponseToken(), (unsigned long)timing.turn,
                            (long long)timing.last_voice_us[0], (long long)timing.last_voice_us[1],
                            (long long)timing.last_voice_us[2], (long long)timing.last_voice_us[3],
                            (long long)timing.vad_us, (long long)timing.created_us,
                            (long long)timing.first_audio_us, (long long)timing.decoded_us);
                    DebugTrace::Instance().Pcm(false, pcm.data(), count, 24000);
                    pcm_traced_us = esp_timer_get_time();
                    // Preserve normal cloud deltas (typically 320 ms) as one
                    // packet. Splitting them into 100 ms pieces exhausted the
                    // packet-count queue during long, faster-than-playback replies.
#if CONFIG_SPIRAM_USE_MALLOC
                    constexpr size_t kMaxPcmPacketBytes = 24000;
#else
                    constexpr size_t kMaxPcmPacketBytes = 4800;
#endif
                    for (size_t offset = 0; offset < count; offset += kMaxPcmPacketBytes) {
                        auto packet = std::make_unique<AudioStreamPacket>();
                        packet->pcm = true;
                        packet->sample_rate = 24000;
                        size_t end = std::min(offset + kMaxPcmPacketBytes, count);
                        packet->frame_duration = (end - offset) * 1000 / (24000 * sizeof(int16_t));
                        if (offset == 0 && end == count) {
                            packet->payload = std::move(pcm);
                        } else {
                            packet->payload.assign(pcm.begin() + offset, pcm.begin() + end);
                        }
                        on_incoming_audio_(std::move(packet));
                    }
                }
            }
        }
    } else if (strcmp(type, "conversation.item.input_audio_transcription.completed") == 0 ||
               strcmp(type, "response.audio_transcript.done") == 0) {
        const char* value = StringValue(root, "transcript");
        if (value && on_transcript_ &&
            (type[0] == 'c' || response_.Accepts(StringValue(root, "response_id")))) {
            if (type[0] != 'c' && phone_turn_enabled_.load() && listening_.load())
                phone_reply_transcript_ = value;
            else
                on_transcript_(type[0] == 'c', value);
        }
    } else if (strcmp(type, "response.done") == 0) {
        const auto* response = cJSON_GetObjectItemCaseSensitive(root, "response");
        const char* id = StringValue(response, "id");
        if (response_.Finish(id)) {
            const char* status = StringValue(response, "status");
            ESP_LOGI(kTag, "RESPONSE_DONE token=%llu status=%s phone_audio=%d",
                     (unsigned long long)ResponseToken(), status ? status : "missing",
                     int(phone_reply_has_audio_));
            if (phone_turn_enabled_.load() && phone_reply_pending_ && listening_.load() && status &&
                (!strcmp(status, "cancelled") || !strcmp(status, "canceled"))) {
                if (!on_phone_reply_cancelled_ || !on_phone_reply_cancelled_(ResponseToken()))
                    SetError("Phone cancelled reply cleanup failed");
                response_.Invalidate();
                phone_reply_pending_ = phone_reply_has_audio_ = false;
                phone_cancel_pending_ = 0;
                phone_reply_transcript_.clear();
                phone_turn_gate_.SpeechStarted();
                std::lock_guard<std::mutex> timing_lock(latency_mutex_);
                reply_latency_.ContinueInput();
                cJSON_Delete(root);
                return;
            }
            // Server interruption may complete a text-only speculative reply
            // before speech_started reaches us. It cannot seal input, publish
            // an unheard transcript, or masquerade as a played phone turn.
            if (on_response_done_ && (!phone_turn_enabled_.load() || phone_reply_has_audio_))
                on_response_done_(ResponseToken());
        }
    } else if (strcmp(type, "error") == 0) {
        const cJSON* error = cJSON_GetObjectItemCaseSensitive(root, "error");
        const char* code = StringValue(error, "code");
        const char* event_id = StringValue(error, "event_id");
        const char* message = StringValue(error, "message");
        // Server VAD can win the race with our explicit cancel. Only ignore
        // the matching cancellation's no-active-response error.
        if (event_id && cancel_event_id_ == event_id && message &&
            (strstr(message, "no active response") || strstr(message, "No active response"))) {
            cJSON_Delete(root);
            return;
        }
        ESP_LOGE(kTag, "Cloud error: code=%s event_id=%s message=%s", code ? code : "unknown",
                 event_id ? event_id : "", message ? message : "");
        xEventGroupSetBits(ready_events_, kError);
        SetError(code ? code : "Aliyun realtime error");
    }
    cJSON_Delete(root);
    const int64_t finished_us = esp_timer_get_time();
    if (audio_delta && finished_us - received_us >= 20000) {
        ESP_LOGW(kTag,
                 "AUDIO_RX_SLOW bytes=%u total_us=%lld json_us=%lld trace_us=%lld "
                 "lock_us=%lld decode_us=%lld pcm_trace_us=%lld route_us=%lld",
                 unsigned(size), (long long)(finished_us - received_us),
                 (long long)(parsed_us - received_us), (long long)(traced_us - parsed_us),
                 (long long)(locked_us - traced_us), (long long)(decoded_us - locked_us),
                 (long long)(pcm_traced_us - decoded_us), (long long)(finished_us - pcm_traced_us));
    }
}
