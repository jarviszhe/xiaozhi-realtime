"""Run the real input/capture workers without a telephone or cloud uplink."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
CXX = os.environ.get("PHONE_AI_CXX") or shutil.which("c++") or shutil.which("g++")


@unittest.skipUnless(CXX, "requires a native C++ compiler (PHONE_AI_CXX)")
class RecordAcousticCaptureTests(unittest.TestCase):
    def test_monitor_capture_is_bounded_and_does_not_enable_uplink(self):
        source = (ROOT / "main/audio/audio_service.cc").read_text(encoding="utf8")
        begin = source.index("void AudioService::AudioInputTask()")
        worker = source[begin:source.index("void AudioService::AudioOutputTask()", begin)]
        begin = source.index("void AudioService::CapturePhonePcm(")
        capture = source[begin:source.index("bool AudioService::HandlePhoneDebugCommand(", begin)]
        header = (ROOT / "main/audio/audio_service.h").read_text(encoding="utf8")
        events = "\n".join(line for line in header.splitlines() if line.startswith("#define AS_EVENT_"))
        platform = r'''
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>
#define CONFIG_PHONE_BRIDGE 1
#define CONFIG_ALIYUN_REALTIME 0
#define TAG "test"
#define ESP_LOGW(...) ((void)0)
#define AUDIO_TESTING_MAX_DURATION_MS 10000
#define OPUS_FRAME_DURATION_MS 60
#define pdMS_TO_TICKS(n) (n)
using EventBits_t = unsigned;
constexpr unsigned pdFALSE=0,portMAX_DELAY=0;
inline void vTaskDelay(unsigned) {}
inline unsigned xEventGroupWaitBits(unsigned* g,unsigned,unsigned,unsigned,unsigned) {return *g;}
inline unsigned xEventGroupGetBits(unsigned* g) {return *g;}
inline void xEventGroupClearBits(unsigned* g,unsigned b) {*g &= ~b;}
int64_t now=100;
inline int64_t esp_timer_get_time() {return now;}
enum AudioTaskType {kAudioTaskTypeEncodeToSendQueue,kAudioTaskTypeEncodeToTestingQueue};
struct Codec {
    bool enabled=true;
    unsigned channels=1;
    bool input_enabled() {return enabled;}
    void EnableInput(bool v) {enabled=v;}
    unsigned input_channels() {return channels;}
};
struct Engine {void Feed(std::vector<int16_t>&&) {assert(false);}};
struct AudioService {
    unsigned events=0;
    unsigned* event_group_=&events;
    Codec codec; Codec* codec_=&codec;
    Engine engine; Engine* audio_engine_=&engine;
    std::atomic<bool> service_stopped_{false},audio_input_need_warmup_{false};
    std::atomic<bool> phone_capture_microphone_{true};
    std::atomic<unsigned> phone_capture_contention_{0};
    std::mutex audio_queue_mutex_,phone_capture_mutex_;
    unsigned playback_generation_=7,phone_capture_generation_=7;
    bool phone_capture_active_=true;
    int64_t phone_capture_deadline_us_=1000;
    uint8_t storage[640]{}; uint8_t* phone_capture_=storage;
    size_t phone_capture_goal_=640,phone_capture_used_=0;
    unsigned sent=0,reads=0;
    std::vector<int> audio_testing_queue_;
    bool ReadAudioData(std::vector<int16_t>& data,int rate,int samples) {
        assert(rate==16000 && samples==320);
        data.resize(samples*codec.channels);
        for(int i=0;i<samples;++i) {
            data[i*codec.channels]=int16_t(i+1);
            if(codec.channels==2)data[i*2+1]=-1234;
        }
        ++reads;service_stopped_=true;return true;
    }
    void PushTaskToEncodeQueue(AudioTaskType,std::vector<int16_t>&& data) {
        assert(data.size()==320 && data[319]==320);++sent;
    }
    void EnableAudioTesting(bool) {assert(false);}
    void AudioInputTask();
    void CapturePhonePcm(const int16_t*,size_t,uint32_t,bool);
};
'''
        scenarios = r'''
int main() {
    for(unsigned channels:{1U,2U}) {
        AudioService monitor;monitor.codec.channels=channels;
        monitor.events=AS_EVENT_MIC_MONITOR;
        monitor.AudioInputTask();
        assert(monitor.reads==1 && monitor.sent==0);
        assert(monitor.phone_capture_used_==640 && !monitor.phone_capture_active_);
        assert(!(monitor.events & AS_EVENT_MIC_MONITOR));
        int16_t sample;std::memcpy(&sample,monitor.storage+638,2);assert(sample==320);
    }
    AudioService phone;phone.events=AS_EVENT_MIC_MONITOR|AS_EVENT_PCM_CAPTURE;
    phone.AudioInputTask();
    assert(phone.sent==1 && phone.phone_capture_used_==640);
    assert(phone.events==AS_EVENT_PCM_CAPTURE); // diagnostic completion preserves normal call capture
    int16_t pcm[320]{};
    AudioService expired;expired.events=AS_EVENT_MIC_MONITOR;expired.phone_capture_deadline_us_=now;
    expired.CapturePhonePcm(pcm,320,7,true);
    assert(!expired.phone_capture_active_ && expired.phone_capture_used_==0 && !expired.events);
    AudioService stale;stale.events=AS_EVENT_MIC_MONITOR;
    stale.CapturePhonePcm(pcm,320,8,true);
    assert(!stale.phone_capture_active_ && !stale.events);
    AudioService partial;partial.events=AS_EVENT_MIC_MONITOR;partial.phone_capture_goal_=100;
    partial.CapturePhonePcm(pcm,320,7,true);
    assert(partial.phone_capture_used_==100 && !partial.phone_capture_active_ && !partial.events);
}
'''
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            cpp, exe = path / "test.cc", path / "test.exe"
            cpp.write_text(events + "\n" + platform + worker + capture + scenarios, encoding="utf8")
            command = [CXX]
            if Path(CXX).name.lower() in ("zig", "zig.exe"):
                command.append("c++")
            result = subprocess.run(command + ["-std=c++17", "-O1", "-UNDEBUG", "-Wall", "-Wextra", "-Werror",
                str(cpp), "-o", str(exe)], capture_output=True, text=True, timeout=180)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            subprocess.run([str(exe)], check=True, capture_output=True, text=True, timeout=30)
