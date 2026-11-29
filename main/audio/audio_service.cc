#include "audio_service.h"
#include <esp_log.h>
#include <cstring>
#include "background_work.h"
#include "pcm_rate_converter.h"
#if CONFIG_PHONE_BRIDGE
#include <inttypes.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include "assets/lang_config.h"
#include "esp_crc.h"
#include "esp_heap_caps.h"
#include "mbedtls/base64.h"
#endif
#if CONFIG_ALIYUN_REALTIME
#include "realtime/debug_trace.h"
#endif

#define RATE_CVT_CFG(_src_rate, _dest_rate, _channel)                                        \
    (esp_ae_rate_cvt_cfg_t) {                                                                \
        .src_rate = (uint32_t)(_src_rate), .dest_rate = (uint32_t)(_dest_rate),              \
        .channel = (uint8_t)(_channel), .bits_per_sample = ESP_AUDIO_BIT16, .complexity = 2, \
        .perf_type = ESP_AE_RATE_CVT_PERF_TYPE_SPEED,                                        \
    }

#define OPUS_DEC_CFG(_sample_rate, _frame_duration_ms)                                     \
    (esp_opus_dec_cfg_t) {                                                                 \
        .sample_rate = (uint32_t)(_sample_rate), .channel = ESP_AUDIO_MONO,                \
        .frame_duration =                                                                  \
            (esp_opus_dec_frame_duration_t)AS_OPUS_GET_FRAME_DRU_ENUM(_frame_duration_ms), \
        .self_delimited = false,                                                           \
    }

#if CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32P4 || CONFIG_IDF_TARGET_ESP32S31
#include "engines/afe_audio_engine.h"
#else
#include "engines/lite_audio_engine.h"
#endif

#define TAG "AudioService"

AudioService::AudioService() { event_group_ = xEventGroupCreate(); }

AudioService::~AudioService() {
#if CONFIG_PHONE_BRIDGE
    heap_caps_free(phone_capture_);
#endif
    if (event_group_ != nullptr) {
        vEventGroupDelete(event_group_);
    }
    if (opus_encoder_ != nullptr) {
        esp_opus_enc_close(opus_encoder_);
    }
    if (opus_decoder_ != nullptr) {
        esp_opus_dec_close(opus_decoder_);
    }
    if (input_resampler_ != nullptr) {
        esp_ae_rate_cvt_close(input_resampler_);
    }
    if (output_resampler_ != nullptr) {
        esp_ae_rate_cvt_close(output_resampler_);
    }
}

void AudioService::Initialize(AudioCodec* codec) {
    codec_ = codec;
    codec_->Start();

    esp_opus_dec_cfg_t opus_dec_cfg =
        OPUS_DEC_CFG(codec->output_sample_rate(), OPUS_FRAME_DURATION_MS);
    auto ret = esp_opus_dec_open(&opus_dec_cfg, sizeof(esp_opus_dec_cfg_t), &opus_decoder_);
    if (opus_decoder_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create audio decoder, error code: %d", ret);
    } else {
        decoder_sample_rate_ = codec->output_sample_rate();
        decoder_duration_ms_ = OPUS_FRAME_DURATION_MS;
        decoder_frame_size_ = decoder_sample_rate_ / 1000 * OPUS_FRAME_DURATION_MS;
    }
    esp_opus_enc_config_t opus_enc_cfg = AS_OPUS_ENC_CONFIG();
    ret = esp_opus_enc_open(&opus_enc_cfg, sizeof(esp_opus_enc_config_t), &opus_encoder_);
    if (opus_encoder_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create audio encoder, error code: %d", ret);
    } else {
        encoder_sample_rate_ = 16000;
        encoder_duration_ms_ = OPUS_FRAME_DURATION_MS;
        esp_opus_enc_get_frame_size(opus_encoder_, &encoder_frame_size_, &encoder_outbuf_size_);
        encoder_frame_size_ = encoder_frame_size_ / sizeof(int16_t);
    }

    if (codec->input_sample_rate() != 16000) {
        esp_ae_rate_cvt_cfg_t input_resampler_cfg = RATE_CVT_CFG(
            codec->input_sample_rate(), ESP_AUDIO_SAMPLE_RATE_16K, codec->input_channels());
        auto resampler_ret = esp_ae_rate_cvt_open(&input_resampler_cfg, &input_resampler_);
        if (input_resampler_ == nullptr) {
            ESP_LOGE(TAG, "Failed to create input resampler, error code: %d", resampler_ret);
        }
    }

#if CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32P4 || CONFIG_IDF_TARGET_ESP32S31
    audio_engine_ = std::make_unique<AfeAudioEngine>();
#else
    audio_engine_ = std::make_unique<LiteAudioEngine>();
#endif
    audio_engine_->OnOutput([this](std::vector<int16_t>&& data) {
        PushTaskToEncodeQueue(kAudioTaskTypeEncodeToSendQueue, std::move(data));
    });
    audio_engine_->OnVadStateChange([this](bool speaking) {
        voice_detected_ = speaking;
        if (callbacks_.on_vad_change) {
            callbacks_.on_vad_change(speaking);
        }
    });
    audio_engine_->OnWakeWordDetected([this](const std::string& wake_word) {
        xEventGroupClearBits(event_group_, AS_EVENT_WAKE_WORD_RUNNING);
        if (callbacks_.on_wake_word_detected) {
            callbacks_.on_wake_word_detected(wake_word);
        }
    });

    esp_timer_create_args_t audio_power_timer_args = {
        .callback =
            [](void* arg) {
                AudioService* audio_service = (AudioService*)arg;
                audio_service->CheckAndUpdateAudioPowerState();
            },
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "audio_power_timer",
        .skip_unhandled_events = true,
    };
    esp_timer_create(&audio_power_timer_args, &audio_power_timer_);
}

void AudioService::Start() {
    service_stopped_.store(false);
    xEventGroupClearBits(event_group_, AS_EVENT_AUDIO_TESTING_RUNNING | AS_EVENT_WAKE_WORD_RUNNING |
                                           AS_EVENT_AUDIO_PROCESSOR_RUNNING | AS_EVENT_PCM_CAPTURE |
                                           AS_EVENT_AUDIO_INPUT_STOP_REQUEST |
                                           AS_EVENT_MIC_MONITOR);

    esp_timer_start_periodic(audio_power_timer_, 1000000);

#if CONFIG_USE_AUDIO_PROCESSOR
    /* Start the audio input task */
    xTaskCreatePinnedToCore(
        [](void* arg) {
            AudioService* audio_service = (AudioService*)arg;
            audio_service->AudioInputTask();
            vTaskDelete(NULL);
        },
        "audio_input", 2048 * 3, this, 8, &audio_input_task_handle_, 0);

    /* Start the audio output task */
    xTaskCreate(
        [](void* arg) {
            AudioService* audio_service = (AudioService*)arg;
            audio_service->AudioOutputTask();
            vTaskDelete(NULL);
        },
        "audio_output", 2048 * 2, this, 4, &audio_output_task_handle_);
#else
    /* Start the audio input task */
    xTaskCreate(
        [](void* arg) {
            AudioService* audio_service = (AudioService*)arg;
            audio_service->AudioInputTask();
            vTaskDelete(NULL);
        },
        "audio_input", 2048 * 2, this, 8, &audio_input_task_handle_);

    /* Start the audio output task */
    xTaskCreate(
        [](void* arg) {
            AudioService* audio_service = (AudioService*)arg;
            audio_service->AudioOutputTask();
            vTaskDelete(NULL);
        },
        "audio_output", 2048, this, 4, &audio_output_task_handle_);
#endif

    // This task performs PCM/Opus conversion and queue operations only. Hardware
    // I/O and NVS stay on their internal stacks. Reclaim its 24 KiB internal
    // budget on supported PSRAM builds without shrinking the measured stack.
    if (!StartBackgroundWork("opus_codec", 2048 * 12, 2, [this]() { OpusCodecTask(); })) {
        ESP_LOGE(TAG, "Audio codec worker unavailable");
    }
}

void AudioService::Stop() {
    esp_timer_stop(audio_power_timer_);
    service_stopped_.store(true);
    xEventGroupSetBits(event_group_, AS_EVENT_AUDIO_TESTING_RUNNING | AS_EVENT_WAKE_WORD_RUNNING |
                                         AS_EVENT_AUDIO_PROCESSOR_RUNNING | AS_EVENT_PCM_CAPTURE);

    bool notify_drained = false;
    {
        std::lock_guard<std::mutex> lock(audio_queue_mutex_);
        ++playback_generation_;
        audio_encode_queue_.clear();
        audio_decode_queue_.clear();
        decode_queued_bytes_ = 0;
        audio_playback_queue_.clear();
        audio_testing_queue_.clear();
        notify_drained = MarkPlaybackDrainedLocked();
        audio_queue_cv_.notify_all();
    }
    if (notify_drained && callbacks_.on_playback_drained) {
        callbacks_.on_playback_drained();
    }
}

bool AudioService::ReadAudioData(std::vector<int16_t>& data, int sample_rate, int samples) {
    if (!codec_->input_enabled()) {
        esp_timer_stop(audio_power_timer_);
        esp_timer_start_periodic(audio_power_timer_, AUDIO_POWER_CHECK_INTERVAL_MS * 1000);
        codec_->EnableInput(true);
    }

    if (codec_->input_sample_rate() != sample_rate) {
        data.resize(samples * codec_->input_sample_rate() / sample_rate * codec_->input_channels());
        if (!codec_->InputData(data)) {
            return false;
        }
        std::lock_guard<std::mutex> lock(input_resampler_mutex_);
        const size_t frame_samples = data.size() / codec_->input_channels();
        // Capture modes use 10/20/60 ms frames. The library's streaming phase
        // state does not safely resize across those frames; start a new stream
        // at the mode boundary rather than carrying old-call history into it.
        if (input_resampler_frame_samples_ && input_resampler_frame_samples_ != frame_samples &&
            !RecreateInputResamplerLocked()) {
            return false;
        }
        input_resampler_frame_samples_ = frame_samples;
        if (!ConvertPcmRate(input_resampler_, data, codec_->input_channels(), data)) {
            return false;
        }
    } else {
        data.resize(samples * codec_->input_channels());
        if (!codec_->InputData(data)) {
            return false;
        }
    }

    /* Update the last input time */
    last_input_time_ = std::chrono::steady_clock::now();
    debug_statistics_.input_count++;

#if CONFIG_USE_AUDIO_DEBUGGER
    // 音频调试：发送原始音频数据
    if (audio_debugger_ == nullptr) {
        audio_debugger_ = std::make_unique<AudioDebugger>();
    }
    audio_debugger_->Feed(data);
#endif

    return true;
}

void AudioService::AudioInputTask() {
    constexpr EventBits_t kAudioInputActiveBits =
        AS_EVENT_AUDIO_TESTING_RUNNING | AS_EVENT_WAKE_WORD_RUNNING |
        AS_EVENT_AUDIO_PROCESSOR_RUNNING | AS_EVENT_RAW_CAPTURE | AS_EVENT_PCM_CAPTURE |
        AS_EVENT_MIC_MONITOR;

    while (true) {
        EventBits_t bits = xEventGroupWaitBits(
            event_group_, kAudioInputActiveBits | AS_EVENT_AUDIO_INPUT_STOP_REQUEST, pdFALSE,
            pdFALSE, portMAX_DELAY);

        if (service_stopped_.load()) {
            // ADC continuous mode keeps its hardware mutex from start until stop,
            // so the input task that started it must also stop it before exiting.
            if (codec_->input_enabled()) {
                codec_->EnableInput(false);
            }
            break;
        }

        if (bits & AS_EVENT_AUDIO_INPUT_STOP_REQUEST) {
            xEventGroupClearBits(event_group_, AS_EVENT_AUDIO_INPUT_STOP_REQUEST);

            // Recheck the active state in this task. Audio capture may have been
            // enabled after the timer posted the stop request.
            bits = xEventGroupGetBits(event_group_);
            if ((bits & kAudioInputActiveBits) == 0) {
                if (codec_->input_enabled()) {
                    codec_->EnableInput(false);
                }
                // Do not process the stale active bits returned by waitBits().
                continue;
            }
        }

        if (audio_input_need_warmup_.exchange(false)) {
            vTaskDelay(pdMS_TO_TICKS(120));
            continue;
        }

        if (bits & (AS_EVENT_PCM_CAPTURE | AS_EVENT_MIC_MONITOR)) {
            std::vector<int16_t> data;
            if (ReadAudioData(data, 16000, 320)) {
                // Board input layouts put the microphone before any reference channel.
                const size_t channels = codec_->input_channels();
                if (channels > 1) {
                    const size_t samples = data.size() / channels;
                    for (size_t i = 0; i < samples; ++i)
                        data[i] = data[i * channels];
                    data.resize(samples);
                }
#if CONFIG_PHONE_BRIDGE
                if (phone_capture_microphone_.load()) {
                    uint32_t generation;
                    {
                        std::lock_guard<std::mutex> guard(audio_queue_mutex_);
                        generation = playback_generation_;
                    }
                    CapturePhonePcm(data.data(), data.size(), generation, true);
                }
#endif
                // A diagnostic microphone capture can listen to local SD
                // playback without enabling the telephone/cloud uplink.
                if (bits & AS_EVENT_PCM_CAPTURE)
                    PushTaskToEncodeQueue(kAudioTaskTypeEncodeToSendQueue, std::move(data));
                continue;
            }
            vTaskDelay(pdMS_TO_TICKS(10) > 0 ? pdMS_TO_TICKS(10) : 1);
            continue;
        }

        /* Used for audio testing in NetworkConfiguring mode by clicking the BOOT button */
        if (bits & AS_EVENT_AUDIO_TESTING_RUNNING) {
            bool testing_queue_full = false;
            {
                std::lock_guard<std::mutex> lock(audio_queue_mutex_);
                testing_queue_full = audio_testing_queue_.size() >=
                                     AUDIO_TESTING_MAX_DURATION_MS / OPUS_FRAME_DURATION_MS;
            }
            if (testing_queue_full) {
                ESP_LOGW(TAG, "Audio testing queue is full, stopping audio testing");
                EnableAudioTesting(false);
                continue;
            }
            std::vector<int16_t> data;
            int samples = OPUS_FRAME_DURATION_MS * 16000 / 1000;
            if (ReadAudioData(data, 16000, samples)) {
                // If input channels is 2, we need to fetch the left channel data
                if (codec_->input_channels() == 2) {
                    auto mono_data = std::vector<int16_t>(data.size() / 2);
                    for (size_t i = 0, j = 0; i < mono_data.size(); ++i, j += 2) {
                        mono_data[i] = data[j];
                    }
                    data = std::move(mono_data);
                }
                PushTaskToEncodeQueue(kAudioTaskTypeEncodeToTestingQueue, std::move(data));
                continue;
            }
        }

        /* Feed the selected audio engine */
        if (bits & (AS_EVENT_WAKE_WORD_RUNNING | AS_EVENT_AUDIO_PROCESSOR_RUNNING)) {
            int samples = 160;  // 10ms
            std::vector<int16_t> data;
            if (ReadAudioData(data, 16000, samples)) {
                audio_engine_->Feed(std::move(data));
                continue;
            }
        }

#if CONFIG_ALIYUN_REALTIME
        if ((bits & AS_EVENT_RAW_CAPTURE) && DebugTrace::Instance().IsInputPcmEnabled()) {
            std::vector<int16_t> data;
            ReadAudioData(data, codec_->input_sample_rate(), codec_->input_sample_rate() / 100);
        }
#endif
        // Read timeout/error should not terminate the input task.
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    ESP_LOGW(TAG, "Audio input task stopped");
}

void AudioService::AudioOutputTask() {
    // Reuse the bounded write buffer across frames instead of allocating and
    // freeing it every 20 ms during continuous PCM playback.
    std::vector<int16_t> chunk;
    const size_t chunk_samples = codec_->output_sample_rate() / 50 * codec_->output_channels();
    chunk.reserve(chunk_samples);
#if CONFIG_PHONE_BRIDGE
    uint32_t phone_writes = 0;
    uint64_t phone_samples = 0, phone_sum_squares = 0;
    int64_t previous_write_end = 0, phone_max_gap_us = 0, phone_max_write_us = 0;
    int phone_peak = 0;
#endif
    while (true) {
        std::unique_lock<std::mutex> lock(audio_queue_mutex_);
        audio_queue_cv_.wait(
            lock, [this]() { return !audio_playback_queue_.empty() || service_stopped_.load(); });
        if (service_stopped_.load()) {
            break;
        }

        auto task = std::move(audio_playback_queue_.front());
        audio_playback_queue_.pop_front();
        output_in_flight_ = true;
        audio_queue_cv_.notify_all();
        lock.unlock();

        if (!codec_->output_enabled()) {
            esp_timer_stop(audio_power_timer_);
            esp_timer_start_periodic(audio_power_timer_, AUDIO_POWER_CHECK_INTERVAL_MS * 1000);
            codec_->EnableOutput(true);
        }

        if (task.playback_id != 0 && callbacks_.on_playback_progress) {
            callbacks_.on_playback_progress(task.playback_id, task.media_position_ms);
        }

#if CONFIG_ALIYUN_REALTIME
        DebugTrace::Instance().Event("playback_write",
                                     "submitting PCM to codec; not measured acoustic playback");
#endif
        // Limit cancellation latency to one 20 ms write plus the hardware DMA tail.
        for (size_t offset = 0; offset < task.pcm.size(); offset += chunk_samples) {
            {
                std::lock_guard<std::mutex> guard(audio_queue_mutex_);
                if (task.playback_generation != playback_generation_)
                    break;
            }
            const size_t count = std::min(chunk_samples, task.pcm.size() - offset);
            chunk.assign(task.pcm.begin() + offset, task.pcm.begin() + offset + count);
#if CONFIG_PHONE_BRIDGE
            const bool phone_pcm = pcm_transport_.load();
            int64_t write_begin = 0;
            if (phone_pcm) {
                write_begin = esp_timer_get_time();
                if (previous_write_end)
                    phone_max_gap_us = std::max(phone_max_gap_us, write_begin - previous_write_end);
                CapturePhonePcm(chunk.data(), chunk.size(), task.playback_generation, false);
                for (int16_t sample : chunk) {
                    phone_sum_squares += int64_t(sample) * sample;
                    phone_peak = std::max(phone_peak, std::abs(int(sample)));
                }
                phone_samples += chunk.size();
            }
#endif
            codec_->OutputData(chunk);
#if CONFIG_PHONE_BRIDGE
            if (phone_pcm) {
                previous_write_end = esp_timer_get_time();
                phone_max_write_us = std::max(phone_max_write_us, previous_write_end - write_begin);
                if (++phone_writes == 1 || phone_writes % 250 == 0) {
                    ESP_LOGI(
                        TAG,
                        "PHONE_OUTPUT writes=%" PRIu32 " samples=%" PRIu64 " mean_square=%" PRIu64
                        " peak=%d rate=%d enabled=%u"
                        " max_gap_us=%" PRId64 " max_write_us=%" PRId64
                        " capture_contention=%" PRIu32,
                        phone_writes, phone_samples,
                        phone_samples ? phone_sum_squares / phone_samples : 0, phone_peak,
                        codec_->output_sample_rate(), codec_->output_enabled(), phone_max_gap_us,
                        phone_max_write_us, phone_capture_contention_.load());
                    phone_samples = phone_sum_squares = 0;
                    phone_peak = 0;
                    phone_max_gap_us = phone_max_write_us = 0;
                }
            }
#endif
        }
        // OutputData returns when queued into I2S, not when the last sample is audible.
        bool tail_pending;
        {
            std::lock_guard<std::mutex> guard(audio_queue_mutex_);
            tail_pending =
                audio_decode_queue_.empty() && audio_playback_queue_.empty() && !decode_in_flight_;
        }
        // Live PCM arrives every 20 ms. Waiting for the entire DMA tail whenever
        // its queue briefly empties creates gaps in a continuous phone stream.
        if (tail_pending && !pcm_transport_.load())
            vTaskDelay(pdMS_TO_TICKS(AUDIO_CODEC_DMA_DESC_NUM * AUDIO_CODEC_DMA_FRAME_NUM * 1000 /
                                     codec_->output_sample_rate()));

        /* Update the last output time */
        last_output_time_ = std::chrono::steady_clock::now();
        debug_statistics_.playback_count++;

        bool notify_drained = false;
        lock.lock();
#if CONFIG_USE_SERVER_AEC
        /* Record the timestamp for server AEC */
        if (task.timestamp > 0) {
            if (timestamp_queue_.full()) {
                timestamp_queue_.pop_front();
            }
            timestamp_queue_.push_back(task.timestamp);
        }
#endif
        output_in_flight_ = false;
        notify_drained = MarkPlaybackDrainedLocked();
        audio_queue_cv_.notify_all();
        lock.unlock();

        if (notify_drained && callbacks_.on_playback_drained) {
            callbacks_.on_playback_drained();
        }
    }

    ESP_LOGW(TAG, "Audio output task stopped");
}

#if CONFIG_PHONE_BRIDGE
void AudioService::CapturePhonePcm(const int16_t* pcm, size_t samples, uint32_t generation,
                                   bool microphone) {
    if (phone_capture_microphone_.load() != microphone)
        return;
    std::unique_lock<std::mutex> lock(phone_capture_mutex_, std::try_to_lock);
    if (!lock.owns_lock()) {
        phone_capture_contention_.fetch_add(1);
        return;
    }
    if (!phone_capture_active_ || phone_capture_microphone_.load() != microphone)
        return;
    if (generation != phone_capture_generation_ ||
        esp_timer_get_time() >= phone_capture_deadline_us_) {
        phone_capture_active_ = false;
        xEventGroupClearBits(event_group_, AS_EVENT_MIC_MONITOR);
        return;
    }
    size_t bytes = std::min(samples * sizeof(int16_t), phone_capture_goal_ - phone_capture_used_);
    std::memcpy(phone_capture_ + phone_capture_used_, pcm, bytes);
    phone_capture_used_ += bytes;
    phone_capture_active_ = phone_capture_used_ < phone_capture_goal_;
    if (!phone_capture_active_)
        xEventGroupClearBits(event_group_, AS_EVENT_MIC_MONITOR);
}

bool AudioService::HandlePhoneDebugCommand(const char* line) {
#if CONFIG_HEAP_POISONING_LIGHT
    if (std::strcmp(line, "phone resampler check") == 0) {
        // An independent instance and synthetic PCM: no microphone, Bluetooth,
        // cloud connection or mutation of the live resampler's state.
        bool ok = true;
        const unsigned rates[][2] = {{24000, 16000}, {16000, 24000}, {24000, 8000}, {8000, 24000}};
        for (const auto& rate : rates) {
            if (!ok)
                break;
            for (unsigned channels : {1U, 2U}) {
                auto cfg = RATE_CVT_CFG(rate[0], rate[1], channels);
                esp_ae_rate_cvt_handle_t handle = nullptr;
                auto result = esp_ae_rate_cvt_open(&cfg, &handle);
                if (result != ESP_AE_ERR_OK || !handle) {
                    printf("RESAMPLER_CHECK FAIL open=%d\n", int(result));
                    ok = false;
                    break;
                }
                unsigned previous_count = 0;
                for (unsigned iteration = 0; iteration < 512 && ok; ++iteration) {
                    const unsigned count =
                        cfg.src_rate / (iteration >= 256 && iteration % 4 == 0 ? 50 : 100);
                    std::vector<int16_t> input(count * cfg.channel), output;
                    for (size_t i = 0; i < input.size(); ++i)
                        input[i] = int16_t((i * 317 + iteration * 73) % 20000 - 10000);
                    if (previous_count && previous_count != count) {
                        esp_ae_rate_cvt_close(handle);
                        handle = nullptr;
                        if (esp_ae_rate_cvt_open(&cfg, &handle) != ESP_AE_ERR_OK || !handle) {
                            ok = false;
                            break;
                        }
                    }
                    previous_count = count;
                    if (!ConvertPcmRate(handle, input, channels, output)) {
                        printf("RESAMPLER_CHECK FAIL iteration=%u input=%u\n", iteration, count);
                        ok = false;
                    }
                    if (iteration >= 256 && iteration % 13 == 0) {
                        esp_ae_rate_cvt_close(handle);
                        handle = nullptr;
                        if (esp_ae_rate_cvt_open(&cfg, &handle) != ESP_AE_ERR_OK || !handle)
                            ok = false;
                        previous_count = 0;
                    }
                    vTaskDelay(1);
                }
                if (handle)
                    esp_ae_rate_cvt_close(handle);
                printf("RESAMPLER_CHECK case src=%u dst=%u channels=%u result=%s\n", rate[0],
                       rate[1], channels, ok ? "PASS" : "FAIL");
                if (!ok)
                    break;
            }
        }
        if (ok)
            puts("RESAMPLER_CHECK PASS cases=8 iterations=4096 scope=synthetic_library_bounds");
        return true;
    }
#endif
    if (std::strcmp(line, "phone prompt") == 0) {
        if (!pcm_transport_.load() || !IsPlaybackIdle()) {
            puts("PHONE_PROMPT_ERROR requires_idle_phone_playback");
            return true;
        }
        // Fixed local source for acoustic A/B tests, independent of HFP/UDP.
        // Run between media sessions; it deliberately uses normal playback.
        PlaySound(Lang::Sounds::OGG_WIFICONFIG);
        puts("PHONE_PROMPT queued source=builtin_wificonfig scope=local_speaker_control");
        return true;
    }
    if (std::strncmp(line, "phone capture ", 14))
        return false;
    const char* argument = line + 14;
    if (std::strcmp(argument, "stop") == 0) {
        xEventGroupClearBits(event_group_, AS_EVENT_MIC_MONITOR);
        std::lock_guard<std::mutex> lock(phone_capture_mutex_);
        phone_capture_active_ = false;
        printf("PHONE_CAPTURE stopped bytes=%u goal=%u contention=%" PRIu32 "\n",
               unsigned(phone_capture_used_), unsigned(phone_capture_goal_),
               phone_capture_contention_.load());
        return true;
    }
    if (std::strcmp(argument, "dump") == 0) {
        uint8_t* captured;
        size_t bytes, goal;
        unsigned rate;
        uint32_t generation;
        {
            std::lock_guard<std::mutex> lock(phone_capture_mutex_);
            if (phone_capture_active_ || !phone_capture_) {
                puts("PHONE_CAPTURE_ERROR stop_capture_before_dump");
                return true;
            }
            captured = phone_capture_;
            bytes = phone_capture_used_;
            goal = phone_capture_goal_;
            rate = phone_capture_rate_;
            generation = phone_capture_generation_;
            phone_capture_ = nullptr;
            phone_capture_used_ = phone_capture_goal_ = 0;
        }
        // Buffer detached under the lock; neither audio nor the main loop waits
        // for USB output. Only the dedicated serial task performs this export.
        printf("PCM_BEGIN rate=%u bytes=%u generation=%" PRIu32 " encoding=base64z goal=%u\n", rate,
               unsigned(bytes), generation, unsigned(goal));
        for (size_t offset = 0; offset < bytes; offset += 192) {
            unsigned char encoded[257];
            size_t written = 0;
            const size_t count = std::min(size_t(192), bytes - offset);
            if (std::all_of(captured + offset, captured + offset + count,
                            [](uint8_t sample) { return sample == 0; })) {
                printf("PCMZ %u %u\n", unsigned(offset), unsigned(count));
                continue;
            }
            if (mbedtls_base64_encode(encoded, sizeof(encoded), &written, captured + offset,
                                      count)) {
                puts("PHONE_CAPTURE_ERROR encoding_failed");
                heap_caps_free(captured);
                return true;
            }
            printf("PCM64 %u %.*s\n", unsigned(offset), int(written), encoded);
        }
        printf("PCM_END crc32=%08" PRIx32 "\n", esp_crc32_le(0, captured, bytes));
        heap_caps_free(captured);
        return true;
    }
    const bool microphone = std::strncmp(argument, "mic ", 4) == 0;
    if (microphone)
        argument += 4;
    unsigned duration;
    char extra;
    if (std::sscanf(argument, "%u%c", &duration, &extra) != 1 || !duration || duration > 60000 ||
        !codec_ || !pcm_transport_.load() || (!microphone && codec_->output_channels() != 1)) {
        puts("PHONE_CAPTURE_ERROR expected_1_to_60000_ms_mono_phone_transport");
        return true;
    }
    const unsigned rate = microphone ? 16000 : codec_->output_sample_rate();
    const size_t bytes = size_t(rate) * duration / 1000 * sizeof(int16_t);
    constexpr uint32_t caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    uint8_t* buffer = nullptr;
    if (rate && rate <= 48000 && bytes && bytes <= 4 * 1024 * 1024)
        buffer = static_cast<uint8_t*>(heap_caps_malloc(bytes, caps));
    if (!buffer) {
        constexpr uint32_t internal = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
        ESP_LOGW(TAG,
                 "PHONE_CAPTURE allocation_failed bytes=%u caps=0x%" PRIx32
                 " internal_free=%u min=%u largest=%u psram_free=%u largest=%u",
                 unsigned(bytes), caps, unsigned(heap_caps_get_free_size(internal)),
                 unsigned(heap_caps_get_minimum_free_size(internal)),
                 unsigned(heap_caps_get_largest_free_block(internal)),
                 unsigned(heap_caps_get_free_size(caps)),
                 unsigned(heap_caps_get_largest_free_block(caps)));
        return true;
    }
    uint32_t generation;
    {
        std::lock_guard<std::mutex> lock(audio_queue_mutex_);
        generation = playback_generation_;
    }
    uint8_t* previous;
    {
        std::lock_guard<std::mutex> lock(phone_capture_mutex_);
        previous = phone_capture_;
        phone_capture_ = buffer;
        phone_capture_used_ = 0;
        phone_capture_goal_ = bytes;
        phone_capture_rate_ = rate;
        phone_capture_microphone_.store(microphone);
        phone_capture_generation_ = generation;
        phone_capture_deadline_us_ = esp_timer_get_time() + int64_t(duration) * 1000;
        phone_capture_contention_.store(0);
        phone_capture_active_ = true;
    }
    heap_caps_free(previous);
    if (microphone)
        xEventGroupSetBits(event_group_, AS_EVENT_MIC_MONITOR);
    else
        xEventGroupClearBits(event_group_, AS_EVENT_MIC_MONITOR);
    printf("PHONE_CAPTURE started ms=%u bytes=%u rate=%u generation=%" PRIu32 " source=%s\n",
           duration, unsigned(bytes), rate, generation, microphone ? "mic" : "playback");
    return true;
}
#endif

void AudioService::OpusCodecTask() {
    while (true) {
        std::unique_lock<std::mutex> lock(audio_queue_mutex_);
        audio_queue_cv_.wait(lock, [this]() {
            return service_stopped_.load() || !audio_encode_queue_.empty() ||
                   (!audio_decode_queue_.empty() &&
                    audio_playback_queue_.size() < MAX_PLAYBACK_TASKS_IN_QUEUE);
        });
        if (service_stopped_.load()) {
            break;
        }

        /* Decode the audio from decode queue */
        if (!audio_decode_queue_.empty() &&
            audio_playback_queue_.size() < MAX_PLAYBACK_TASKS_IN_QUEUE) {
            auto packet = std::move(audio_decode_queue_.front());
            audio_decode_queue_.pop_front();
            decode_queued_bytes_ -= std::min(decode_queued_bytes_, packet->payload.size());
            decode_in_flight_ = true;
            const uint32_t generation = playback_generation_;
            audio_queue_cv_.notify_all();
            lock.unlock();

            AudioTask task;
            task.type = kAudioTaskTypeDecodeToPlaybackQueue;
            task.playback_generation = generation;
            task.timestamp = packet->timestamp;
            task.playback_id = packet->playback_id;
            task.media_position_ms = packet->media_position_ms;

            bool decoded = false;
            // Stored calls are 16 kHz PCM; Realtime replies are 24 kHz PCM.
            // Both must reach the same resampler/output path as decoded Opus.
            if (packet->pcm && (packet->sample_rate == 16000 || packet->sample_rate == 24000) &&
                !packet->payload.empty() && packet->payload.size() % sizeof(int16_t) == 0 &&
                packet->payload.size() <= 24000) {
                task.pcm.resize(packet->payload.size() / sizeof(int16_t));
                std::memcpy(task.pcm.data(), packet->payload.data(), packet->payload.size());
                SetDecodeSampleRate(packet->sample_rate, 20);
                decoded = decoder_sample_rate_ == packet->sample_rate && ConvertOutputPcm(task.pcm);
                decoded = decoded && !task.pcm.empty();
            } else if (!packet->pcm) {
                SetDecodeSampleRate(packet->sample_rate, packet->frame_duration);
                if (opus_decoder_ != nullptr) {
                    task.pcm.resize(decoder_frame_size_);
                    esp_audio_dec_in_raw_t raw = {
                        .buffer = (uint8_t*)(packet->payload.data()),
                        .len = (uint32_t)(packet->payload.size()),
                        .consumed = 0,
                        .frame_recover = ESP_AUDIO_DEC_RECOVERY_NONE,
                    };
                    esp_audio_dec_out_frame_t out_frame = {
                        .buffer = (uint8_t*)(task.pcm.data()),
                        .len = (uint32_t)(task.pcm.size() * sizeof(int16_t)),
                        .decoded_size = 0,
                    };
                    esp_audio_dec_info_t dec_info = {};
                    std::unique_lock<std::mutex> decoder_lock(decoder_mutex_);
                    auto ret = esp_opus_dec_decode(opus_decoder_, &raw, &out_frame, &dec_info);
                    decoder_lock.unlock();
                    if (ret == ESP_AUDIO_ERR_OK) {
                        task.pcm.resize(out_frame.decoded_size / sizeof(int16_t));
                        decoded = ConvertOutputPcm(task.pcm) && !task.pcm.empty();
                    } else {
                        ESP_LOGE(TAG, "Failed to decode audio after resize, error code: %d", ret);
                    }
                } else {
                    ESP_LOGE(TAG, "Audio decoder is not configured");
                }
            } else {
                ESP_LOGW(TAG, "Rejected PCM playback rate=%d bytes=%u", packet->sample_rate,
                         unsigned(packet->payload.size()));
            }

            lock.lock();
            if (decoded && generation == playback_generation_ && !service_stopped_.load()) {
                audio_playback_queue_.push_back(std::move(task));
            }
            decode_in_flight_ = false;
            debug_statistics_.decode_count++;
            const bool notify_drained = MarkPlaybackDrainedLocked();
            audio_queue_cv_.notify_all();
            lock.unlock();
            if (notify_drained && callbacks_.on_playback_drained) {
                callbacks_.on_playback_drained();
            }
            lock.lock();
        }
        /* Encode the audio to send queue */
        if (!audio_encode_queue_.empty()) {
            auto task = std::move(audio_encode_queue_.front());
            audio_encode_queue_.pop_front();
            encode_in_flight_ = true;
            audio_queue_cv_.notify_all();
            lock.unlock();

            auto packet = std::make_unique<AudioStreamPacket>();
            packet->frame_duration = OPUS_FRAME_DURATION_MS;
            packet->sample_rate = 16000;
            packet->timestamp = task.timestamp;

            if (task.type == kAudioTaskTypeEncodeToSendQueue && pcm_transport_.load()) {
                packet->pcm = true;
                packet->payload.resize(task.pcm.size() * sizeof(int16_t));
                std::memcpy(packet->payload.data(), task.pcm.data(), packet->payload.size());
                {
                    std::lock_guard<std::mutex> lock2(audio_queue_mutex_);
                    if (task.uplink_generation == uplink_generation_) {
                        if (audio_send_queue_.full())
                            audio_send_queue_.pop_front();
                        audio_send_queue_.push_back(std::move(packet));
                    }
                }
                if (callbacks_.on_send_queue_available)
                    callbacks_.on_send_queue_available();
            } else if (opus_encoder_ != nullptr && task.pcm.size() == encoder_frame_size_) {
                packet->payload.resize(encoder_outbuf_size_);
                esp_audio_enc_in_frame_t in = {
                    .buffer = (uint8_t*)(task.pcm.data()),
                    .len = (uint32_t)(encoder_frame_size_ * sizeof(int16_t)),
                };
                esp_audio_enc_out_frame_t out = {
                    .buffer = packet->payload.data(),
                    .len = (uint32_t)encoder_outbuf_size_,
                    .encoded_bytes = 0,
                };
                auto ret = esp_opus_enc_process(opus_encoder_, &in, &out);
                if (ret == ESP_AUDIO_ERR_OK) {
                    packet->payload.resize(out.encoded_bytes);

                    if (task.type == kAudioTaskTypeEncodeToSendQueue) {
                        {
                            std::lock_guard<std::mutex> lock2(audio_queue_mutex_);
                            /* Never let a full send queue stall encoding: stale realtime
                             * audio is useless to the server, so drop the oldest packet. */
                            if (task.uplink_generation == uplink_generation_) {
                                if (audio_send_queue_.size() >= MAX_SEND_PACKETS_IN_QUEUE)
                                    audio_send_queue_.pop_front();
                                audio_send_queue_.push_back(std::move(packet));
                            }
                        }
                        if (callbacks_.on_send_queue_available) {
                            callbacks_.on_send_queue_available();
                        }
                    } else if (task.type == kAudioTaskTypeEncodeToTestingQueue) {
                        bool testing_queue_full = false;
                        {
                            std::lock_guard<std::mutex> lock2(audio_queue_mutex_);
                            testing_queue_full =
                                audio_testing_queue_.size() >=
                                AUDIO_TESTING_MAX_DURATION_MS / OPUS_FRAME_DURATION_MS;
                            if (!testing_queue_full) {
                                testing_queue_full =
                                    !audio_testing_queue_.push_back(std::move(packet));
                            }
                        }
                        if (testing_queue_full && callbacks_.on_audio_testing_queue_full) {
                            callbacks_.on_audio_testing_queue_full();
                        }
                    }
                    debug_statistics_.encode_count++;
                } else {
                    ESP_LOGE(TAG, "Failed to encode audio, error code: %d", ret);
                }
            } else {
                ESP_LOGE(TAG,
                         "Failed to encode audio: encoder not configured or invalid frame size "
                         "(got %u, expected %u)",
                         task.pcm.size(), encoder_frame_size_);
            }
            lock.lock();
            encode_in_flight_ = false;
            audio_queue_cv_.notify_all();
            lock.unlock();
            if (callbacks_.on_send_queue_available)
                callbacks_.on_send_queue_available();
            lock.lock();
        }
    }

    ESP_LOGW(TAG, "Opus codec task stopped");
}

bool AudioService::HasPendingSendAudio() {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    return !audio_send_queue_.empty();
}

bool AudioService::IsEncodeIdle() {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    return audio_encode_queue_.empty() && !encode_in_flight_;
}

void AudioService::DiscardUplink() {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    ++uplink_generation_;
    audio_encode_queue_.clear();
    audio_send_queue_.clear();
    timestamp_queue_.clear();
    audio_queue_cv_.notify_all();
}

bool AudioService::WaitForEncodeIdle(int timeout_ms) {
    std::unique_lock<std::mutex> lock(audio_queue_mutex_);
    return audio_queue_cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), [this]() {
        return audio_encode_queue_.empty() && !encode_in_flight_;
    });
}

bool AudioService::ConvertOutputPcm(std::vector<int16_t>& pcm) {
    if (pcm.empty())
        return false;
    if (decoder_sample_rate_ == codec_->output_sample_rate())
        return true;
    // The streaming rate converter must not retain phase across frame-size
    // changes, including a WAV's short final frame and PCM/Opus transitions.
    if (output_resampler_ && output_resampler_frame_samples_ &&
        output_resampler_frame_samples_ != pcm.size()) {
        esp_ae_rate_cvt_close(output_resampler_);
        output_resampler_ = nullptr;
    }
    if (!output_resampler_) {
        auto cfg = RATE_CVT_CFG(decoder_sample_rate_, codec_->output_sample_rate(), ESP_AUDIO_MONO);
        const auto ret = esp_ae_rate_cvt_open(&cfg, &output_resampler_);
        if (!output_resampler_) {
            ESP_LOGE(TAG, "Failed to create output resampler, error code: %d", ret);
            return false;
        }
    }
    output_resampler_frame_samples_ = pcm.size();
    return ConvertPcmRate(output_resampler_, pcm, 1, pcm);
}

void AudioService::SetDecodeSampleRate(int sample_rate, int frame_duration) {
    if (decoder_sample_rate_ == sample_rate && decoder_duration_ms_ == frame_duration) {
        return;
    }
    std::unique_lock<std::mutex> decoder_lock(decoder_mutex_);
    if (opus_decoder_ != nullptr) {
        esp_opus_dec_close(opus_decoder_);
        opus_decoder_ = nullptr;
    }
    decoder_lock.unlock();
    esp_opus_dec_cfg_t opus_dec_cfg = OPUS_DEC_CFG(sample_rate, frame_duration);
    auto ret = esp_opus_dec_open(&opus_dec_cfg, sizeof(esp_opus_dec_cfg_t), &opus_decoder_);
    if (opus_decoder_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create audio decoder, error code: %d", ret);
        return;
    }
    decoder_sample_rate_ = sample_rate;
    decoder_duration_ms_ = frame_duration;
    decoder_frame_size_ = decoder_sample_rate_ / 1000 * frame_duration;
    output_resampler_frame_samples_ = 0;

    if (output_resampler_ != nullptr) {
        esp_ae_rate_cvt_close(output_resampler_);
        output_resampler_ = nullptr;
    }
    auto codec = Board::GetInstance().GetAudioCodec();
    if (decoder_sample_rate_ != codec->output_sample_rate()) {
        ESP_LOGI(TAG, "Resampling audio from %d to %d", decoder_sample_rate_,
                 codec->output_sample_rate());
        esp_ae_rate_cvt_cfg_t output_resampler_cfg =
            RATE_CVT_CFG(decoder_sample_rate_, codec->output_sample_rate(), ESP_AUDIO_MONO);
        auto resampler_ret = esp_ae_rate_cvt_open(&output_resampler_cfg, &output_resampler_);
        if (output_resampler_ == nullptr) {
            ESP_LOGE(TAG, "Failed to create output resampler, error code: %d", resampler_ret);
        }
    }
}

void AudioService::PushTaskToEncodeQueue(AudioTaskType type, std::vector<int16_t>&& pcm) {
    AudioTask task;
    task.type = type;
    task.pcm = std::move(pcm);

    uint32_t dropped_total = 0;
    {
        /* Push the task to the encode queue */
        std::unique_lock<std::mutex> lock(audio_queue_mutex_);

        /* If the task is to send queue, we need to set the timestamp */
        if (type == kAudioTaskTypeEncodeToSendQueue && !IsAudioProcessorRunning() &&
            !(xEventGroupGetBits(event_group_) & AS_EVENT_PCM_CAPTURE))
            return;
        task.uplink_generation = uplink_generation_;
        if (type == kAudioTaskTypeEncodeToSendQueue && !timestamp_queue_.empty()) {
            task.timestamp = timestamp_queue_.front();
            timestamp_queue_.pop_front();
        }

        /* Microphone audio is realtime, so drop the oldest frame instead of blocking.
         * Blocking here would stall the audio engine task (AFE fetch) and deadlock the
         * whole input pipeline when the send queue stops being drained (e.g. network
         * congestion or a failed UDP send). */
        if (audio_encode_queue_.size() >= MAX_ENCODE_TASKS_IN_QUEUE) {
            audio_encode_queue_.pop_front();
            dropped_total = ++debug_statistics_.encode_drop_count;
        }
        audio_encode_queue_.push_back(std::move(task));
        audio_queue_cv_.notify_all();
    }

    /* Log outside the lock (UART writes are slow and would starve the codec task),
     * at most once per second. */
    if (dropped_total > 0) {
        int64_t now = esp_timer_get_time();
        if (now - last_encode_drop_log_time_ >= 1000000) {
            last_encode_drop_log_time_ = now;
            ESP_LOGW(TAG, "Encode queue is full, dropping oldest frame (dropped %lu so far)",
                     (unsigned long)dropped_total);
        }
    }
}

bool AudioService::PushPacketToDecodeQueue(std::unique_ptr<AudioStreamPacket> packet, bool wait) {
    std::unique_lock<std::mutex> lock(audio_queue_mutex_);
    const uint32_t generation = playback_generation_;
    if (packet->payload.size() > MAX_DECODE_BYTES)
        return false;
    if (audio_decode_queue_.size() >= MAX_DECODE_PACKETS_IN_QUEUE ||
        decode_queued_bytes_ + packet->payload.size() > MAX_DECODE_BYTES) {
        if (wait) {
            audio_queue_cv_.wait(lock, [this, generation, bytes = packet->payload.size()]() {
                return service_stopped_.load() || generation != playback_generation_ ||
                       (audio_decode_queue_.size() < MAX_DECODE_PACKETS_IN_QUEUE &&
                        decode_queued_bytes_ + bytes <= MAX_DECODE_BYTES);
            });
        } else {
            return false;
        }
    }
    if (service_stopped_.load() || generation != playback_generation_) {
        return false;
    }
    playback_drained_notified_ = false;
    decode_queued_bytes_ += packet->payload.size();
    audio_decode_queue_.push_back(std::move(packet));
    audio_queue_cv_.notify_all();
    return true;
}

std::unique_ptr<AudioStreamPacket> AudioService::PopPacketFromSendQueue() {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    if (audio_send_queue_.empty()) {
        return nullptr;
    }
    auto packet = std::move(audio_send_queue_.front());
    audio_send_queue_.pop_front();
    audio_queue_cv_.notify_all();
    return packet;
}

void AudioService::EncodeWakeWord() {
    if (audio_engine_) {
        audio_engine_->EncodeWakeWordData();
    }
}

const std::string& AudioService::GetLastWakeWord() const {
    static const std::string empty;
    return audio_engine_ ? audio_engine_->GetLastDetectedWakeWord() : empty;
}

std::vector<std::string> AudioService::GetWakeWords() const {
    return audio_engine_initialized_ ? audio_engine_->GetWakeWords() : std::vector<std::string>{};
}

std::unique_ptr<AudioStreamPacket> AudioService::PopWakeWordPacket() {
    auto packet = std::make_unique<AudioStreamPacket>();
    if (audio_engine_ && audio_engine_->GetWakeWordOpus(packet->payload)) {
        return packet;
    }
    return nullptr;
}

bool AudioService::RecreateInputResampler() {
    std::lock_guard<std::mutex> lock(input_resampler_mutex_);
    return RecreateInputResamplerLocked();
}

bool AudioService::RecreateInputResamplerLocked() {
    input_resampler_frame_samples_ = 0;
    if (codec_->input_sample_rate() == 16000)
        return true;
    // Recreate at frame-size/mode boundaries under the processing lock so no
    // old-call tail or invalid phase bound enters resumed normal audio.
    if (input_resampler_)
        esp_ae_rate_cvt_close(input_resampler_);
    input_resampler_ = nullptr;
    auto cfg = RATE_CVT_CFG(codec_->input_sample_rate(), 16000, codec_->input_channels());
    const auto result = esp_ae_rate_cvt_open(&cfg, &input_resampler_);
    if (result == ESP_AE_ERR_OK && input_resampler_)
        return true;
    constexpr uint32_t internal = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    constexpr uint32_t external = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    ESP_LOGE(TAG,
             "Input resampler recreate failed result=%d internal_free=%u min=%u largest=%u "
             "psram_free=%u largest=%u",
             int(result), unsigned(heap_caps_get_free_size(internal)),
             unsigned(heap_caps_get_minimum_free_size(internal)),
             unsigned(heap_caps_get_largest_free_block(internal)),
             unsigned(heap_caps_get_free_size(external)),
             unsigned(heap_caps_get_largest_free_block(external)));
    return false;
}

void AudioService::EnableWakeWordDetection(bool enable) {
    ESP_LOGD(TAG, "%s wake word detection", enable ? "Enabling" : "Disabling");
    if (enable) {
        if (!InitializeAudioEngine()) {
            xEventGroupClearBits(event_group_, AS_EVENT_WAKE_WORD_RUNNING);
            return;
        }
#if !(CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32P4 || CONFIG_IDF_TARGET_ESP32S31)
        auto* lite_engine = static_cast<LiteAudioEngine*>(audio_engine_.get());
        if (!lite_engine->RestoreWakeWordResources()) {
            xEventGroupClearBits(event_group_, AS_EVENT_WAKE_WORD_RUNNING);
            return;
        }
#endif
        if (!audio_engine_->HasWakeWord()) {
            xEventGroupClearBits(event_group_, AS_EVENT_WAKE_WORD_RUNNING);
            return;
        }
        if (!RecreateInputResampler()) {
            xEventGroupClearBits(event_group_, AS_EVENT_WAKE_WORD_RUNNING);
            return;
        }
        audio_engine_->EnableWakeWordDetection(true);
        xEventGroupSetBits(event_group_, AS_EVENT_WAKE_WORD_RUNNING);
    } else {
        if (audio_engine_initialized_) {
            audio_engine_->EnableWakeWordDetection(false);
        }
        xEventGroupClearBits(event_group_, AS_EVENT_WAKE_WORD_RUNNING);
    }
}

void AudioService::ReleaseWakeWordResources() {
#if !(CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32P4 || CONFIG_IDF_TARGET_ESP32S31)
    if (!audio_engine_initialized_) {
        return;
    }
    if (xEventGroupGetBits(event_group_) &
        (AS_EVENT_WAKE_WORD_RUNNING | AS_EVENT_AUDIO_PROCESSOR_RUNNING)) {
        ESP_LOGW(TAG, "Cannot release WakeNet while the audio engine is active");
        return;
    }
    static_cast<LiteAudioEngine*>(audio_engine_.get())->ReleaseWakeWordResources();
#endif
}

void AudioService::EnableVoiceProcessing(bool enable) {
    ESP_LOGD(TAG, "%s voice processing", enable ? "Enabling" : "Disabling");

    if (enable) {
        if (!InitializeAudioEngine()) {
            return;
        }
        ResetDecoder();
        audio_input_need_warmup_ = true;
        if (!RecreateInputResampler()) {
            xEventGroupClearBits(event_group_, AS_EVENT_AUDIO_PROCESSOR_RUNNING);
            return;
        }
        audio_engine_->EnableVoiceProcessing(true);
        xEventGroupSetBits(event_group_, AS_EVENT_AUDIO_PROCESSOR_RUNNING);
    } else {
        xEventGroupClearBits(event_group_, AS_EVENT_AUDIO_PROCESSOR_RUNNING);
        if (audio_engine_initialized_) {
            audio_engine_->EnableVoiceProcessing(false);
        }
        xEventGroupClearBits(event_group_, AS_EVENT_AUDIO_PROCESSOR_RUNNING);
    }
}

void AudioService::EnableAudioTesting(bool enable) {
    ESP_LOGI(TAG, "%s audio testing", enable ? "Enabling" : "Disabling");
    if (enable) {
        xEventGroupSetBits(event_group_, AS_EVENT_AUDIO_TESTING_RUNNING);
    } else {
        xEventGroupClearBits(event_group_, AS_EVENT_AUDIO_TESTING_RUNNING);
        /* Copy audio_testing_queue_ to audio_decode_queue_ */
        std::lock_guard<std::mutex> lock(audio_queue_mutex_);
        audio_decode_queue_.clear();
        decode_queued_bytes_ = 0;
        audio_decode_queue_.swap(audio_testing_queue_);
        if (!audio_decode_queue_.empty()) {
            playback_drained_notified_ = false;
        }
        audio_queue_cv_.notify_all();
    }
}

void AudioService::EnableDeviceAec(bool enable) {
    ESP_LOGI(TAG, "%s device AEC", enable ? "Enabling" : "Disabling");
    device_aec_enabled_ = enable;

    if (audio_engine_initialized_) {
        audio_engine_->EnableDeviceAec(enable);
    } else {
        ESP_LOGI(TAG, "Deferring AEC change until the audio engine is initialized");
    }
}

void AudioService::SetCallbacks(AudioServiceCallbacks& callbacks) { callbacks_ = callbacks; }

void AudioService::PlaySound(const std::string_view& ogg) {
    if (!codec_->output_enabled()) {
        esp_timer_stop(audio_power_timer_);
        esp_timer_start_periodic(audio_power_timer_, AUDIO_POWER_CHECK_INTERVAL_MS * 1000);
        codec_->EnableOutput(true);
    }

    const auto* buf = reinterpret_cast<const uint8_t*>(ogg.data());
    size_t size = ogg.size();

    auto demuxer = std::make_unique<OggDemuxer>();
    demuxer->OnPacket(
        [this](const uint8_t* data, int sample_rate, int frame_duration_ms, size_t size) {
            auto packet = std::make_unique<AudioStreamPacket>();
            packet->sample_rate = sample_rate;
            packet->frame_duration = frame_duration_ms;
            packet->payload.resize(size);
            std::memcpy(packet->payload.data(), data, size);
            PushPacketToDecodeQueue(std::move(packet), true);
        });
    demuxer->Reset();
    demuxer->Process(buf, size);
}

bool AudioService::IsIdle() {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    return audio_encode_queue_.empty() && IsPlaybackDrainedLocked() && audio_testing_queue_.empty();
}

bool AudioService::IsPlaybackIdle() {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    return IsPlaybackDrainedLocked();
}

void AudioService::ResetDecoder() {
    bool notify_drained = false;
    {
        std::lock_guard<std::mutex> lock(audio_queue_mutex_);
        ++playback_generation_;
        std::unique_lock<std::mutex> decoder_lock(decoder_mutex_);
        if (opus_decoder_ != nullptr) {
            esp_opus_dec_reset(opus_decoder_);
        }
        decoder_lock.unlock();
        timestamp_queue_.clear();
        audio_decode_queue_.clear();
        decode_queued_bytes_ = 0;
        audio_playback_queue_.clear();
        audio_testing_queue_.clear();
        notify_drained = MarkPlaybackDrainedLocked();
        audio_queue_cv_.notify_all();
    }
    if (notify_drained && callbacks_.on_playback_drained) {
        callbacks_.on_playback_drained();
    }
}

bool AudioService::IsPlaybackDrainedLocked() const {
    return audio_decode_queue_.empty() && audio_playback_queue_.empty() && !decode_in_flight_ &&
           !output_in_flight_;
}

bool AudioService::MarkPlaybackDrainedLocked() {
    if (!IsPlaybackDrainedLocked() || playback_drained_notified_) {
        return false;
    }
    playback_drained_notified_ = true;
    return true;
}

void AudioService::CheckAndUpdateAudioPowerState() {
    auto now = std::chrono::steady_clock::now();
    auto input_elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(now - last_input_time_).count();
    auto output_elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(now - last_output_time_).count();
    if (input_elapsed > AUDIO_POWER_TIMEOUT_MS && codec_->input_enabled()) {
        // ADC continuous start/stop must run in the same task. Wake the audio
        // input task instead of closing the codec from the esp_timer task.
        xEventGroupSetBits(event_group_, AS_EVENT_AUDIO_INPUT_STOP_REQUEST);
    }
    if (output_elapsed > AUDIO_POWER_TIMEOUT_MS && codec_->output_enabled()) {
        // Keep TX clock when duplex RX is active; otherwise RX may stall on some boards.
        if (!(codec_->duplex() && codec_->input_enabled())) {
            codec_->EnableOutput(false);
        }
    }
    if (!codec_->input_enabled() && !codec_->output_enabled()) {
        esp_timer_stop(audio_power_timer_);
    }
}

void AudioService::SetModelsList(srmodel_list_t* models_list) {
    if (audio_engine_initialized_ && models_list_ != models_list) {
        ESP_LOGW(TAG, "Ignoring speech model replacement after audio engine initialization");
        return;
    }
    models_list_ = models_list;
}

bool AudioService::IsAfeWakeWord() {
    return audio_engine_initialized_ && audio_engine_->IsAfeWakeWord();
}

bool AudioService::InitializeAudioEngine() {
    if (!audio_engine_) {
        return false;
    }
    if (audio_engine_initialized_) {
        return true;
    }
    if (!audio_engine_->Initialize(codec_, OPUS_FRAME_DURATION_MS, models_list_)) {
        ESP_LOGE(TAG, "Failed to initialize audio engine");
        return false;
    }
    audio_engine_initialized_ = true;
    audio_engine_->EnableDeviceAec(device_aec_enabled_);
    return true;
}

void AudioService::EnableRawCapture(bool enable) {
    if (enable)
        xEventGroupSetBits(event_group_, AS_EVENT_RAW_CAPTURE);
    else
        xEventGroupClearBits(event_group_, AS_EVENT_RAW_CAPTURE);
}

void AudioService::EnablePcmCapture(bool enable) {
    if (enable && pcm_transport_.load()) {
        audio_input_need_warmup_ = true;
        xEventGroupSetBits(event_group_, AS_EVENT_PCM_CAPTURE);
    } else {
        xEventGroupClearBits(event_group_, AS_EVENT_PCM_CAPTURE);
    }
}
