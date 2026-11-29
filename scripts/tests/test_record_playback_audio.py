"""Run the production decode/output workers; queue admission alone is not playback."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
CXX = os.environ.get("PHONE_AI_CXX") or shutil.which("c++") or shutil.which("g++")


@unittest.skipUnless(CXX, "requires a native C++ compiler (PHONE_AI_CXX)")
class RecordPlaybackAudioTests(unittest.TestCase):
    def test_record_pcm_reaches_output_alongside_realtime_and_opus(self):
        source = (ROOT / "main/audio/audio_service.cc").read_text(encoding="utf8")
        # Compile the real worker bodies unchanged, replacing only the platform
        # and codec/library backends. A fake accepting decode queue missed this bug.
        def method(signature, following):
            return source[source.index(signature):source.index(following, source.index(signature))]

        workers = "\n".join([
            method("void AudioService::OpusCodecTask()", "bool AudioService::HasPendingSendAudio()"),
            method("void AudioService::AudioOutputTask()", "#if CONFIG_PHONE_BRIDGE\nvoid AudioService::CapturePhonePcm"),
            method("bool AudioService::ConvertOutputPcm(", "void AudioService::SetDecodeSampleRate("),
            method("void AudioService::SetDecodeSampleRate(", "void AudioService::PushTaskToEncodeQueue("),
            method("bool AudioService::PushPacketToDecodeQueue(", "std::unique_ptr<AudioStreamPacket> AudioService::PopPacketFromSendQueue()"),
            method("bool AudioService::IsPlaybackIdle()", "void AudioService::CheckAndUpdateAudioPowerState()"),
        ])
        platform = r'''
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>
#include "fixed_queue.h"
#include "pcm_rate_converter.h"
#define TAG "AudioService"
#define CONFIG_PHONE_BRIDGE 0
#define CONFIG_ALIYUN_REALTIME 0
#define CONFIG_USE_SERVER_AEC 0
#define OPUS_FRAME_DURATION_MS 60
#define MAX_PLAYBACK_TASKS_IN_QUEUE 2
#define MAX_DECODE_PACKETS_IN_QUEUE 256
#define MAX_DECODE_BYTES (3 * 1024 * 1024)
#define MAX_SEND_PACKETS_IN_QUEUE 40
#define AUDIO_TESTING_MAX_DURATION_MS 10000
#define AUDIO_POWER_CHECK_INTERVAL_MS 1000
#define AUDIO_CODEC_DMA_DESC_NUM 6
#define AUDIO_CODEC_DMA_FRAME_NUM 240
#define pdMS_TO_TICKS(n) (n)
inline void vTaskDelay(unsigned) {}
inline void esp_timer_stop(void*) {}
inline void esp_timer_start_periodic(void*,int) {}
struct Rate { unsigned src_rate, dest_rate, channel; unsigned previous=0; };
using esp_ae_rate_cvt_cfg_t = Rate;
struct Dec { unsigned sample_rate; int frame_duration; };
using esp_opus_dec_cfg_t = Dec;
#define RATE_CVT_CFG(a,b,c) (Rate{unsigned(a),unsigned(b),unsigned(c)})
#define OPUS_DEC_CFG(a,b) (Dec{unsigned(a),b})
constexpr int ESP_AUDIO_MONO = 1, ESP_AUDIO_ERR_OK = 0;
constexpr int ESP_AUDIO_DEC_RECOVERY_NONE = 0;
bool fail_resampler = false, fail_decoder = false;
int decode_calls = 0;
inline int esp_opus_dec_open(const Dec* cfg, size_t, void** h) {
    *h = fail_decoder ? nullptr : new Dec(*cfg); return *h ? 0 : -1;
}
inline void esp_opus_dec_close(void* h) { delete static_cast<Dec*>(h); }
inline void esp_opus_dec_reset(void*) {}
inline int esp_ae_rate_cvt_open(const Rate* cfg, void** h) {
    *h = fail_resampler ? nullptr : new Rate(*cfg); return *h ? 0 : -1;
}
inline void esp_ae_rate_cvt_close(void* h) { delete static_cast<Rate*>(h); }
int esp_ae_rate_cvt_get_max_out_sample_num(void* h, uint32_t n, uint32_t* out) {
    auto* rate = static_cast<Rate*>(h);
    assert(!rate->previous || rate->previous == n); rate->previous=n;
    *out = n * rate->dest_rate / rate->src_rate; return 0;
}
int esp_ae_rate_cvt_process(void* h, const int16_t* in, uint32_t n, int16_t* out, uint32_t* size) {
    auto* rate = static_cast<Rate*>(h); assert(*size == n * rate->dest_rate / rate->src_rate);
    for (unsigned i=0; i<*size; ++i) out[i]=in[i * rate->src_rate / rate->dest_rate];
    return 0;
}
struct esp_audio_dec_in_raw_t { uint8_t* buffer; uint32_t len, consumed; int frame_recover; };
struct esp_audio_dec_out_frame_t { uint8_t* buffer; uint32_t len, decoded_size; };
struct esp_audio_dec_info_t {};
inline int esp_opus_dec_decode(void*, esp_audio_dec_in_raw_t*, esp_audio_dec_out_frame_t* out,
                               esp_audio_dec_info_t*) {
    ++decode_calls; auto* pcm = reinterpret_cast<int16_t*>(out->buffer);
    for (unsigned i=0; i<out->len/2; ++i) pcm[i]=1234;
    out->decoded_size=out->len; return 0;
}
struct esp_audio_enc_in_frame_t { uint8_t* buffer; uint32_t len; };
struct esp_audio_enc_out_frame_t { uint8_t* buffer; uint32_t len, encoded_bytes; };
inline int esp_opus_enc_process(void*,esp_audio_enc_in_frame_t*,esp_audio_enc_out_frame_t*) {return -1;}
struct AudioStreamPacket {
    bool pcm=false; int sample_rate=16000, frame_duration=20;
    uint32_t timestamp=0, playback_id=0, media_position_ms=0;
    std::vector<uint8_t> payload;
};
enum AudioTaskType {kAudioTaskTypeDecodeToPlaybackQueue,kAudioTaskTypeEncodeToSendQueue,kAudioTaskTypeEncodeToTestingQueue};
struct AudioTask {
    AudioTaskType type; uint32_t playback_generation=0,uplink_generation=0,timestamp=0,
        playback_id=0,media_position_ms=0; std::vector<int16_t> pcm;
};
struct FakeCodec {
    bool enabled=false; std::vector<int16_t> written;
    int output_sample_rate() const {return 24000;}
    int output_channels() const {return 1;}
    bool output_enabled() const {return enabled;}
    void EnableOutput(bool value) {enabled=value;}
    void OutputData(std::vector<int16_t>& pcm) {written.insert(written.end(),pcm.begin(),pcm.end());}
};
struct Board {
    FakeCodec codec;
    static Board& GetInstance() {static Board b; return b;}
    FakeCodec* GetAudioCodec() {return &codec;}
};
struct AudioService {
    FakeCodec* codec_=&Board::GetInstance().codec;
    struct {std::function<void()> on_playback_drained,on_send_queue_available,on_audio_testing_queue_full;
        std::function<void(uint32_t,uint32_t)> on_playback_progress;} callbacks_;
    struct {unsigned decode_count=0,playback_count=0,encode_count=0;} debug_statistics_;
    std::mutex audio_queue_mutex_,decoder_mutex_; std::condition_variable audio_queue_cv_;
    FixedQueue<std::unique_ptr<AudioStreamPacket>,256> audio_decode_queue_,audio_send_queue_,audio_testing_queue_;
    FixedQueue<AudioTask,2> audio_playback_queue_,audio_encode_queue_;
    FixedQueue<uint32_t,3> timestamp_queue_;
    std::atomic<bool> service_stopped_{false},pcm_transport_{true};
    uint32_t playback_generation_=0,uplink_generation_=0;
    bool decode_in_flight_=false,encode_in_flight_=false,output_in_flight_=false,playback_drained_notified_=true;
    size_t decode_queued_bytes_=0;
    size_t output_resampler_frame_samples_=0;
    void* opus_decoder_=nullptr; void* opus_encoder_=nullptr; void* output_resampler_=nullptr;
    int decoder_sample_rate_=0,decoder_duration_ms_=0,decoder_frame_size_=0;
    size_t encoder_frame_size_=960,encoder_outbuf_size_=1920;
    void* audio_power_timer_=nullptr; std::chrono::steady_clock::time_point last_output_time_;
    void OpusCodecTask(); void AudioOutputTask(); void SetDecodeSampleRate(int,int);
    bool ConvertOutputPcm(std::vector<int16_t>&);
    bool PushPacketToDecodeQueue(std::unique_ptr<AudioStreamPacket>,bool wait=false);
    bool IsPlaybackIdle(); bool IsPlaybackDrainedLocked() const; bool MarkPlaybackDrainedLocked();
    void ResetDecoder();
    ~AudioService() {esp_opus_dec_close(opus_decoder_);esp_ae_rate_cvt_close(output_resampler_);}
};
'''
        scenario = r'''
void run(bool pcm,int rate,size_t bytes,bool audible,bool bad_resampler=false,bool bad_decoder=false) {
    fail_resampler=bad_resampler; fail_decoder=bad_decoder;
    AudioService audio; audio.codec_->written.clear(); decode_calls=0;
    std::thread decoder([&]{audio.OpusCodecTask();}), output([&]{audio.AudioOutputTask();});
    auto packet=std::make_unique<AudioStreamPacket>();
    packet->pcm=pcm;packet->sample_rate=rate;packet->payload.resize(bytes);
    for(size_t i=0;i<bytes/2;++i){int16_t value=1234;std::memcpy(packet->payload.data()+2*i,&value,2);}
    assert(audio.PushPacketToDecodeQueue(std::move(packet)));
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(2);
    while(!audio.IsPlaybackIdle() && std::chrono::steady_clock::now()<deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    assert(audio.IsPlaybackIdle());
    audio.service_stopped_=true; audio.audio_queue_cv_.notify_all();decoder.join();output.join();
    assert(audio.codec_->written.empty()!=audible);
    if(audible) {
        const auto expected=pcm ? bytes/2*24000/rate : 480;
        assert(audio.codec_->enabled && audio.codec_->written.size()==expected);
        for(auto sample:audio.codec_->written)assert(sample==1234);
    }
    assert(decode_calls==(!pcm && !bad_decoder ? 1 : 0));
}
int main() {
    run(true,16000,640,true);  // SD recording frame previously silently dropped.
    run(true,24000,960,true);  // Existing Realtime PCM.
    run(false,16000,12,true);  // Existing Opus route still reaches output.
    run(true,16000,639,false); run(true,16000,0,false);
    run(true,16000,24002,false); run(true,8000,320,false);
    run(true,16000,640,false,true);  // Failed conversion must not play at wrong speed.
    run(true,16000,640,false,false,true);
    fail_resampler=fail_decoder=false;
    AudioService audio;
    audio.SetDecodeSampleRate(16000,20);
    for(unsigned n : {320,320,117,320}) {
        std::vector<int16_t> pcm(n,1234);
        assert(audio.ConvertOutputPcm(pcm));
        assert(pcm.size()==n*24000/16000);
    }
}
'''
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            (path / "esp_system.h").write_text(
                '#pragma once\n#include <cstdlib>\n'
                '[[noreturn]] inline void esp_system_abort(const char*){std::abort();}\n', encoding="utf8")
            (path / "esp_log.h").write_text(
                '#pragma once\ntemplate<class... T> void Log(T...){ }\n'
                '#define ESP_LOGE(...) Log(__VA_ARGS__)\n'
                '#define ESP_LOGW(...) Log(__VA_ARGS__)\n'
                '#define ESP_LOGI(...) Log(__VA_ARGS__)\n', encoding="utf8")
            (path / "esp_ae_rate_cvt.h").write_text(
                '#pragma once\n#include <cstdint>\nusing esp_ae_rate_cvt_handle_t=void*;\n'
                'using esp_ae_sample_t=int16_t*;\nconstexpr int ESP_AE_ERR_OK=0;\n'
                'int esp_ae_rate_cvt_get_max_out_sample_num(void*,uint32_t,uint32_t*);\n'
                'int esp_ae_rate_cvt_process(void*,const int16_t*,uint32_t,int16_t*,uint32_t*);\n',
                encoding="utf8")
            cpp, exe = path / "test.cc", path / "test.exe"
            cpp.write_text(platform + workers + scenario, encoding="utf8")
            command = [CXX]
            if Path(CXX).name.lower() in ("zig", "zig.exe"):
                command.append("c++")
            result = subprocess.run(command + ["-std=c++17", "-O1", "-UNDEBUG", "-Wall", "-Wextra", "-Werror",
                "-I", str(path), "-I", str(ROOT / "main/audio"), "-I", str(ROOT / "main"),
                str(cpp), "-o", str(exe)], capture_output=True, text=True, timeout=180)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            subprocess.run([str(exe)], check=True, capture_output=True, text=True, timeout=30)
