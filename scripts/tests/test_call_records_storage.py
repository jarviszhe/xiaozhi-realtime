"""Run the production SD writer against real files and controlled platform failures."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
CXX = os.environ.get("PHONE_AI_CXX") or shutil.which("c++") or shutil.which("g++")


@unittest.skipUnless(CXX, "requires a native C++ compiler (PHONE_AI_CXX)")
class CallRecordsStorageTests(unittest.TestCase):
    def test_records_disabled_build_has_no_sd_cloud_or_display_dependencies(self):
        compiler = [CXX]
        if Path(CXX).name.lower() in ("zig", "zig.exe"):
            compiler.append("c++")
        with tempfile.TemporaryDirectory() as directory:
            result = subprocess.run(compiler + ["-std=c++17", "-DCONFIG_PHONE_RECORDS=0",
                "-I", str(ROOT / "main"), "-c", str(ROOT / "main/call_records.cc"),
                "-o", str(Path(directory) / "disabled.o")],
                capture_output=True, text=True, timeout=180)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_real_writer_full_card_write_failure_pagination_recovery_and_preemption(self):
        stubs = {
            "esp_err.h": "#pragma once\ntypedef int esp_err_t;\n#define ESP_OK 0\n",
            "esp_log.h": "#pragma once\n#define ESP_LOGI(...) ((void)0)\n#define ESP_LOGW(...) ((void)0)\n#define ESP_LOGE(...) ((void)0)\n",
            "esp_heap_caps.h": r'''#pragma once
#include <cstdlib>
#define MALLOC_CAP_INTERNAL 1
#define MALLOC_CAP_SPIRAM 2
#define MALLOC_CAP_8BIT 4
inline void* heap_caps_malloc(size_t n,unsigned){return std::malloc(n);}
inline void* heap_caps_calloc(size_t n,size_t s,unsigned){return std::calloc(n,s);}
inline void heap_caps_free(void* p){std::free(p);}
inline size_t heap_caps_get_free_size(unsigned){return 8000000;}
inline size_t heap_caps_get_minimum_free_size(unsigned){return 100000;}
inline size_t heap_caps_get_largest_free_block(unsigned){return 8000000;}
''',
            "esp_timer.h": "#pragma once\n#include <cstdint>\ninline int64_t fake_us=1000000;\ninline int64_t esp_timer_get_time(){return fake_us;}\n",
            "esp_random.h": "#pragma once\n#include <cstdint>\ninline uint32_t esp_random(){static uint32_t n=1;return n++;}\n",
            "esp_vfs_fat.h": r'''#pragma once
#include <cstdint>
#include <filesystem>
inline uint64_t fake_free=64000000, fake_capacity=64000000;
inline bool fake_space_error=false;
inline const char* fake_root=nullptr;
inline uint64_t UsedSpace(){
    uint64_t n=0;
    if(fake_root)for(const auto& e:std::filesystem::recursive_directory_iterator(fake_root))
        if(e.is_regular_file())n+=e.file_size();
    return n;
}
inline int esp_vfs_fat_info(const char*,uint64_t* t,uint64_t* f){
    if(fake_space_error)return -1;
    *t=fake_capacity; const auto used=UsedSpace();
    *f=fake_root ? (used<fake_capacity ? fake_capacity-used : 0) : fake_free;
    return 0;
}
''',
            "freertos/FreeRTOS.h": r'''#pragma once
#include <cstdint>
using BaseType_t=int; using UBaseType_t=unsigned;
#define pdFAIL 0
#define pdPASS 1
#define pdMS_TO_TICKS(n) (n)
inline void vTaskDelay(unsigned){}
inline void vTaskDelete(void*){}
inline int xTaskCreate(void(*)(void*),const char*,uint32_t,void*,unsigned,void*){return pdFAIL;}
''',
            "freertos/idf_additions.h": "#pragma once\n#include \"FreeRTOS.h\"\n",
            "platform.h": r'''#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#ifdef _WIN32
#include <io.h>
#include <direct.h>
#include <sys/stat.h>
#define fsync _commit
#define mkdir(path, mode) _mkdir(path)
#endif
#define _APPLICATION_H_
#define BOARD_H
#define CONFIG_PHONE_RECORDS 1
#define CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM 0
enum {kDeviceStateIdle};
struct AudioStreamPacket { bool pcm; int sample_rate,frame_duration;uint32_t playback_id=0,media_position_ms=0;std::vector<uint8_t> payload; };
struct FakeAudio {
    std::vector<std::pair<uint32_t,uint32_t>> submitted;
    void ResetDecoder(){submitted.clear();} void EnableWakeWordDetection(bool){}
    bool IsPlaybackIdle(){return true;}
    bool PushPacketToDecodeQueue(std::unique_ptr<AudioStreamPacket> p){submitted.emplace_back(p->playback_id,p->media_position_ms);return true;}
};
struct Application {
    static Application& GetInstance(){static Application a;return a;}
    FakeAudio audio;
    FakeAudio& GetAudioService(){return audio;}
    bool deferred=false;
    std::vector<std::function<void()>> scheduled;
    void Schedule(std::function<void()> f){if(deferred)scheduled.push_back(f);else f();}
    void Flush(){auto work=std::move(scheduled);scheduled.clear();for(auto& f:work)f();}
    int GetDeviceState(){return kDeviceStateIdle;}
};
struct Board {
    static Board& GetInstance(){static Board b;return b;}
    bool MountCallStorage(const char**,std::string&){return false;}
    void UnmountCallStorage(){}
};
'''
        }
        code = r'''
#include "platform.h"
#define private public
#include "call_records.h"
#undef private
#include "call_records.cc"
#include <cassert>
#include <fstream>
bool AliyunRealtimeConfig::IsReady()const{return false;}
CallRecordCloudResult SummarizeCallTranscript(const std::string&,const AliyunRealtimeConfig&,
                                          const std::function<bool()>&){return {};}
bool phone_fresh=false;
phone_status_t observed_phone{};
uint32_t observed_duration=0;
extern "C" bool gateway_manager_get_phone_status(phone_status_t* p,int64_t* age,uint32_t* duration){
    *p=observed_phone;*age=0;*duration=observed_duration;return phone_fresh;
}

int main() {
    using namespace call_record;
    CallRecords::Impl store;
    store.base="calls"; assert(mkdir("calls",0775)==0);
    store.mounted=true;
    store.queue=new CallRecords::Impl::Event[kTextSlots];
    auto& service=CallRecords::Instance(); service.impl_=&store;
    phone_status_t phone{};phone.call_id=1;phone.phase=PHONE_ACTIVE;
    int16_t pcm[320];std::fill_n(pcm,320,1000);
    store.Begin(phone,0);
    assert(store.current.save==CallSaveState::Recording);
    const auto id=std::string(store.current.id);
    store.queue_mutex.lock();
    service.Capture(false,pcm,320,16000,100,7);
    store.queue_mutex.unlock();
    service.Capture(true,pcm,320,16000);
    service.Transcript(true,"known caller text");
    store.Drain();
    assert(store.written[0]==320 && store.written[1]==320);
    // Finish must drain the final frames already queued before the producer gate closes.
    // A 300ms arrival stall does not stretch two consecutive media frames.
    fake_us+=300000;
    service.Capture(false,pcm,320,16000,101,7);
    fake_us-=300000;
    service.Capture(true,pcm,320,16000);
    fake_us+=40000;store.Finish(40,false);
    assert(store.current.save==CallSaveState::Saved && store.total==1);
    CallRecordInfo info;
    assert(ReadInfo(store.Path(id.c_str(),"meta.json"),info));
    assert(info.duration_ms==40 && info.audio_available);
    assert(info.call_id==1 && info.captured_samples[0]==640);
    assert(info.gap_samples==0);
    // A hangup closes PCM immediately while final text has a bounded grace.
    assert(store.token==0 && store.text_token && store.Protected(id.c_str()));
    service.Capture(false,pcm,320,16000);
    service.Transcript(false,"late final accepted",true,1);
    service.Transcript(false,"wrong call rejected",true,999);
    store.Drain();
    fake_us+=1000000;
    service.Transcript(false,"too late rejected",true,1);
    store.Postprocess();
    assert(!store.texts && !store.text_token && !store.Protected(id.c_str()));
    store.LoadDetail(id.c_str(),0);
    assert(strstr(store.view.transcript,"late final accepted"));
    assert(!strstr(store.view.transcript,"rejected"));
    assert(ReadInfo(store.Path(id.c_str(),"meta.json"),info));
    assert(!strcmp(info.transcription_state,"live_final"));
    // A truncated primary must fall back to the last committed backup.
    assert(WriteJson(store.Path(id.c_str(),"meta.json"),InfoJson(info)));
    {std::ofstream broken(store.Path(id.c_str(),"meta.json"));broken<<"{\"schema\":";}
    assert(ReadInfo(store.Path(id.c_str(),"meta.json"),info));
    assert(info.duration_ms==40);
    assert(WriteJson(store.Path(id.c_str(),"meta.json"),InfoJson(info)));
    size_t bytes;uint64_t total;uint8_t data[1024];
    // A corrupt metadata ID must not redirect oldest-record cleanup to a
    // different canonical directory named by that metadata.
    auto wrong=info;Copy(wrong.id,"ffffffff-12345678");
    assert(WriteJson(store.Path(id.c_str(),"meta.json"),InfoJson(wrong)));
    CallRecordInfo indexed_info;assert(store.Indexed(0,indexed_info));
    assert(indexed_info.id==id && !strcmp(indexed_info.error,"metadata_read_failed"));
    assert(WriteJson(store.Path(id.c_str(),"meta.json"),InfoJson(info)));
    assert(service.ReadFile(id.c_str(),"caller.wav",0,data,sizeof(data),bytes,total));
    assert(total==44+640*2 && bytes==1024);
    assert(!service.ReadFile("../secret","caller.wav",0,data,sizeof(data),bytes,total));
    assert(!service.ReadFile(id.c_str(),"../meta.json",0,data,sizeof(data),bytes,total));
    store.LoadDetail(id.c_str(),0);assert(strstr(store.view.transcript,"known caller text"));
    // Ordinary pages must navigate back to their actual preceding page.
    {FILE* text=fopen(store.Path(id.c_str(),"live-transcript.jsonl").c_str(),"wb");
     for(int n=0;n<20;++n)fprintf(text,"{\"final\":true,\"text\":\"entry %d\"}\n",n);
     fclose(text);}
    store.LoadDetail(id.c_str(),0);assert(store.view.transcript_next==8 && store.view.transcript_previous==0);
    store.LoadDetail(id.c_str(),8);assert(store.view.transcript_next==16 && store.view.transcript_previous==0);
    store.LoadDetail(id.c_str(),16);assert(!store.view.transcript_more && store.view.transcript_previous==8);
    store.LoadDetail(id.c_str(),store.view.transcript_previous);assert(store.view.transcript_offset==8 && store.view.transcript_previous==0);
    store.LoadDetail(id.c_str(),store.view.transcript_previous);assert(store.view.transcript_offset==0);
    // JSON escaping may exceed a 4K line; long pages must return the actual cursor.
    {FILE* text=fopen(store.Path(id.c_str(),"live-transcript.jsonl").c_str(),"wb");
     for(int n=0;n<20;++n){auto* j=cJSON_CreateObject();cJSON_AddBoolToObject(j,"final",true);
       std::string controls(1530,'\x01');cJSON_AddStringToObject(j,"text",controls.c_str());
       char* line=cJSON_PrintUnformatted(j);fprintf(text,"%s\n",line);cJSON_free(line);cJSON_Delete(j);}
     fclose(text);}
    store.LoadDetail(id.c_str(),0);assert(store.view.transcript_more && store.view.transcript_next==7);
    store.LoadDetail(id.c_str(),store.view.transcript_next);assert(store.view.transcript_more && store.view.transcript_next==14 && store.view.transcript_previous==0);
    store.LoadDetail(id.c_str(),store.view.transcript_next);assert(!store.view.transcript_more && store.view.transcript_previous==7);
    store.LoadDetail(id.c_str(),store.view.transcript_previous);assert(store.view.transcript_offset==7 && store.view.transcript_previous==0);
    store.LoadDetail(id.c_str(),store.view.transcript_previous);assert(store.view.transcript_offset==0);
    // A failed FAT query must never use stale free space or delete old calls.
    fake_space_error=true;phone.call_id=2;store.Begin(phone,0);
    assert(store.active && store.current.save==CallSaveState::Failed);
    assert(!strcmp(store.current.error,"storage_read_failed"));store.Finish(20,false);
    fake_space_error=false;
    fake_free=64000000;
    phone.call_id=20;store.Begin(phone,0);
    service.Transcript(true,"old session rejected",true,1);
    service.Transcript(true,"new session accepted",true,20);
    store.Finish(20,false);
    // Beginning the next call seals the preceding grace, including queued text.
    const auto previous_id=std::string(store.current.id);
    phone.call_id=21;store.Begin(phone,0);
    service.Transcript(true,"old grace rejected",true,20);
    store.Drain();
    store.LoadDetail(previous_id.c_str(),0);
    assert(strstr(store.view.transcript,"new session accepted"));
    assert(!strstr(store.view.transcript,"rejected"));
    store.Finish(20,false);
    // Remove these isolated fixtures so the legacy pagination count is unchanged.
    store.FinalizeTexts();
    assert(!store.RemoveBundle(previous_id.c_str()));
    const auto next_id=std::string(store.current.id);
    assert(!store.RemoveBundle(next_id.c_str()));
    // No mounted card reports a save failure and keeps phone observation alive.
    store.mounted=false;store.Begin(phone,0);
    assert(store.active && !strcmp(store.current.error,"storage_unavailable"));
    store.Finish(20,false);assert(store.current.save==CallSaveState::Failed);
    assert(!strcmp(store.current.summary_state,"failed"));
    store.mounted=true;
    // A real fwrite failure is propagated; no fabricated successful save.
    phone.call_id=3;store.Begin(phone,0);
    fclose(store.tracks[0]);store.tracks[0]=fopen(store.Path(store.current.id,"caller.wav").c_str(),"rb");
    service.Capture(false,pcm,320,16000);store.Drain();
    assert(store.active && store.current.save==CallSaveState::Failed);
    store.Finish(20,false);assert(store.current.save==CallSaveState::Failed);
    // Power-loss fixture: closed files but persistent state remains Recording.
    phone.call_id=4;store.Begin(phone,0);const auto interrupted=std::string(store.current.id);
    service.Capture(false,pcm,320,16000);service.Capture(true,pcm,320,16000);store.Drain();
    for(auto& file:store.tracks){fclose(file);file=nullptr;}
    fclose(store.texts);store.texts=nullptr;store.active=false;store.token=0;
    store.Recover();assert(store.mounted);
    assert(ReadInfo(store.Path(interrupted.c_str(),"meta.json"),info));
    assert(info.save==CallSaveState::Incomplete && !strcmp(info.error,"interrupted_save"));
    store.LoadPage(0);assert(store.view.count==3 && store.view.total==3);
    store.OpenPlayback(id.c_str());assert(store.view.playback==CallPlaybackState::Playing);
    service.Pause();service.Seek(30);store.Playback();
    assert(store.view.playback==CallPlaybackState::Paused && store.view.playback_ms==30);
    store.playback_stop=true;store.Playback();assert(!store.playback_files[0]);
    // A stopped seek survives opening; output progress is distinct from the
    // read-ahead cursor. A delayed main-task reset cannot discard new audio.
    auto& app=Application::GetInstance();
    const char* replay="ffffffff-00000001";
    assert(mkdir(store.Path(replay,"").c_str(),0775)==0);
    auto replay_info=info;Copy(replay_info.id,replay);replay_info.duration_ms=10000;
    assert(WriteJson(store.Path(replay,"meta.json"),InfoJson(replay_info)));
    for(auto name:{"caller.wav","assistant.wav"}) {
        FILE* f=fopen(store.Path(replay,name).c_str(),"wb");uint8_t header[44];
        assert(WavHeader(header,160000));assert(fwrite(header,1,44,f)==44);
        for(int i=0;i<500;++i)assert(fwrite(pcm,2,320,f)==320);fclose(f);
    }
    store.view.detail=replay_info;store.view.playback_duration_ms=10000;
    service.Seek(3000);assert(store.view.playback_ms==3000);
    app.deferred=true;store.OpenPlayback(replay);
    store.Playback();assert(app.audio.submitted.empty());
    app.Flush();store.Playback();assert(app.audio.submitted.size()==50);
    assert(app.audio.submitted.front().second==3000);
    assert(store.playback_position==64000 && store.view.playback_ms==3000);
    const auto old_id=store.playback_progress_id.load();
    for(unsigned ms=3000;ms<=3500;ms+=20) {
        fake_us+=20000;assert(service.OnPlaybackProgress(old_id,ms));
    }
    store.Playback();assert(app.audio.submitted.size()==75);
    assert(store.view.playback_ms==3500 && store.view.playback_stalls==0);
    service.Seek(7000);store.Playback();
    const auto new_id=store.playback_progress_id.load();assert(old_id!=new_id);
    service.OnPlaybackProgress(old_id,3600);assert(store.playback_output_ms==7000);
    assert(app.audio.submitted.size()==75); // still waiting for reset acknowledgement
    app.Flush();store.Playback();assert(app.audio.submitted.front().second==7000);
    service.OnPlaybackProgress(new_id,7100);service.Pause();store.Playback();
    app.Flush();store.Playback();assert(app.audio.submitted.empty());
    assert(store.view.playback_ms==7100 && store.view.playback==CallPlaybackState::Paused);
    service.Seek(2000);store.Playback();app.Flush();store.Playback();
    assert(store.view.playback_ms==2000 && app.audio.submitted.empty());
    service.Pause();store.Playback();assert(app.audio.submitted.front().second==2000);
    app.deferred=false;store.ClosePlayback();app.Flush();
    for(auto name:{"caller.wav","assistant.wav","meta.json"})remove(store.Path(replay,name).c_str());
    assert(std::filesystem::remove(store.Path(replay,"")));
    // A different record must not inherit the old recording's seek position.
    store.view.playback_ms=100000;store.view.playback_duration_ms=200000;
    service.RequestDetail(interrupted.c_str());
    assert(store.view.playback_ms==0 && store.view.playback_duration_ms==0);
    store.LoadDetail(interrupted.c_str(),0);
    assert(store.view.playback_ms==0 && store.view.playback_duration_ms==info.duration_ms);
    // Missing media cannot be reported as playable.
    remove(store.Path(id.c_str(),"caller.wav").c_str());store.OpenPlayback(id.c_str());
    assert(store.view.playback==CallPlaybackState::Failed);
    // A consumer stall exceeding the old 256-frame bound retains every sample.
    phone.call_id=6;store.Begin(phone,0);store.DrainAudio();
    fake_us+=3000000;
    for(unsigned n=0;n<600;++n)
        service.Capture(n%2,pcm,320,16000);
    assert(store.dropped==0 && store.queue_peak==600);
    store.DrainAudio();
    assert(store.current.captured_samples[0]==96000 && store.current.captured_samples[1]==96000);
    assert(store.current.max_drain_gap_ms==3000);
    // Capacity is finite and separate text overflow cannot be mislabeled as PCM loss.
    for(unsigned n=0;n<kPcmSlots+7;++n)
        service.Capture(n%2,pcm,320,16000);
    assert(store.dropped==7 && store.queue_peak==kPcmSlots);
    for(unsigned n=0;n<kTextSlots+2;++n)service.Transcript(true,"bounded final");
    assert(store.text_drops==2 && store.dropped==7);
    store.Finish(20000,false);
    assert(store.current.save==CallSaveState::Incomplete);
    assert(store.current.captured_samples[0]+store.current.captured_samples[1]==(600+kPcmSlots)*320);
    assert(ReadInfo(store.Path(store.current.id,"meta.json"),info));
    assert(info.queue_peak==kPcmSlots && info.dropped_frames==7 && info.text_drops==2);
    assert(info.max_drain_gap_ms==3000);
    // A short control outage must retain one recording for the same call ID.
    phone.call_id=7;store.Begin(phone,0);const auto retained=std::string(store.current.id);
    const auto count_before=store.total;
    fake_us+=7000000;store.Observe();
    assert(store.active && store.state_interrupted && store.total==count_before);
    phone_fresh=true;observed_phone=phone;observed_duration=7000;store.Observe();
    assert(store.active && store.current.id==retained && store.total==count_before);
    observed_phone.phase=PHONE_ENDED;store.Observe();
    assert(!store.active && store.total==count_before);
    assert(store.current.save==CallSaveState::Incomplete);
    assert(!strcmp(store.current.error,"call_state_lost"));
    // A permanently missing peer still ends storage within a bounded grace.
    phone_fresh=false;phone.call_id=8;store.Begin(phone,0);
    fake_us+=kRecordStateGraceUs+1000;store.Observe();assert(!store.active);
    // Cleanup is explicit, serial/debug-only and refuses busy or stale phones.
    store.request=CallRecords::Impl::Request::None;
    assert(service.Command("records delete ../secret"));
    assert(store.request==CallRecords::Impl::Request::None);
    assert(service.Command(("records delete "+interrupted).c_str()));
    assert(store.request==CallRecords::Impl::Request::None); // debug disabled
    store.cloud_config.debug_enabled=true;
    assert(service.Command(("records delete "+interrupted).c_str()));
    assert(store.request==CallRecords::Impl::Request::Delete);
    store.request=CallRecords::Impl::Request::None;
    const auto before_delete=store.total;
    store.DeleteRecord(interrupted.c_str()); // stale phone
    assert(store.total==before_delete && ReadInfo(store.Path(interrupted.c_str(),"meta.json"),info));
    phone_fresh=true;observed_phone.phase=PHONE_ACTIVE;
    store.DeleteRecord(interrupted.c_str());
    assert(store.total==before_delete);
    observed_phone.phase=PHONE_ENDED;store.post_running=true;
    store.DeleteRecord(interrupted.c_str());assert(store.total==before_delete);
    store.post_running=false;store.OpenPlayback(interrupted.c_str());
    assert(store.playback_files[0]);
    store.DeleteRecord(interrupted.c_str());assert(store.total==before_delete);
    store.ClosePlayback();
    // A nested directory blocks cleanup before the record is renamed or changed.
    const auto nested=store.Path(interrupted.c_str(),"unrelated");assert(mkdir(nested.c_str(),0775)==0);
    store.DeleteRecord(interrupted.c_str());assert(store.total==before_delete);
    assert(ReadInfo(store.Path(interrupted.c_str(),"meta.json"),info));
    assert(rmdir(nested.c_str())==0);
    {std::ofstream keep("calls/keep.txt");keep<<"unrelated root file";}
    store.LoadDetail(interrupted.c_str(),0);
    store.DeleteRecord(interrupted.c_str());
    assert(store.total==before_delete-1 && !store.view.detail.id[0]);
    assert(!ReadInfo(store.Path(interrupted.c_str(),"meta.json"),info));
    assert(ReadInfo(store.Path(id.c_str(),"meta.json"),info));
    {std::ifstream keep("calls/keep.txt");assert(keep.good());}
    // Simulate loss of power after the exact record directory was staged.
    const auto staged="calls/deleted-"+id;
    assert(rename(("calls/"+id).c_str(),staged.c_str())==0);
    store.Recover();const auto after_staging=store.total;
    assert(after_staging==before_delete-2); // never revive half-deleted media
    store.DeleteRecord(id.c_str());assert(store.total==after_staging);
    struct stat deleted_stat{};assert(stat(staged.c_str(),&deleted_stat)!=0);
    store.DeleteRecord(nullptr);assert(store.total==after_staging);
    // Diagnose each track without treating initial wait, delayed consecutive
    // media, or final WAV padding as a mid-call dropout.
    phone.call_id=9;store.Begin(phone,0);
    fake_us+=200000;
    service.Capture(false,pcm,320,16000,100,10);
    service.Capture(true,pcm,320,16000);store.Drain();
    assert(store.current.gap_samples==0);
    fake_us+=20000;
    service.Capture(false,pcm,320,16000,102,10); // one missing incoming frame
    service.Capture(true,pcm,320,16000);store.Drain();
    fake_us+=300000;
    service.Capture(false,pcm,320,16000,103,10); // delayed, still consecutive
    service.Capture(true,pcm,320,16000);store.Drain(); // real transmit-clock absence
    fake_us+=20000;
    service.Capture(false,pcm,320,16000,106,10); // two missing incoming frames
    service.Capture(true,pcm,320,16000);store.Drain();
    store.Finish(560,false);
    assert(ReadInfo(store.Path(store.current.id,"meta.json"),info));
    assert(info.gap_details_available && info.gap_samples==5440);
    assert(info.track_gap_samples[0]==960 && info.track_gap_samples[1]==4480);
    assert(info.track_gap_events[0]==2 && info.track_gap_events[1]==1);
    assert(info.track_max_gap_samples[0]==640 && info.track_max_gap_samples[1]==4480);
    assert(info.captured_samples[0]==1280 && info.captured_samples[1]==1280);
    assert(info.save==CallSaveState::Incomplete && !strcmp(info.error,"audio_gaps"));
    // Earlier metadata retains its aggregate loss, with per-track detail unknown.
    auto* legacy=InfoJson(info);
    for(const char* key:{"gap_details_available","caller_gap_samples","assistant_gap_samples",
                         "caller_gap_events","assistant_gap_events","caller_max_gap_samples",
                         "assistant_max_gap_samples"})cJSON_DeleteItemFromObject(legacy,key);
    assert(WriteJson(store.Path(store.current.id,"meta.json"),legacy));
    assert(ReadInfo(store.Path(store.current.id,"meta.json"),info));
    assert(!info.gap_details_available && info.gap_samples==5440);
    auto* restored=InfoJson(info);
    assert(!cJSON_GetObjectItem(restored,"caller_gap_samples"));cJSON_Delete(restored);
    // Outbound HFAP uses its media sequence too. Bursty scheduling used to
    // insert 120ms zero blocks into otherwise consecutive recorded speech.
    phone.call_id=91;store.Begin(phone,0);
    fake_us+=200000;
    service.Capture(true,pcm,320,16000,100,11);store.Drain();
    const auto outbound_origin=store.written[1]-320;
    fake_us+=140000;
    service.Capture(true,pcm,320,16000,101,11);store.Drain();
    assert(store.written[1]==outbound_origin+640 && store.current.gap_samples==0);
    // A failed/skipped send must remain a real sequence hole, not be hidden.
    fake_us+=20000;
    service.Capture(true,pcm,320,16000,103,11);store.Drain();
    assert(store.current.track_gap_samples[1]==320 && store.current.track_gap_events[1]==1);
    FILE* outbound=fopen(store.Path(store.current.id,"assistant.wav").c_str(),"rb");
    assert(fflush(store.tracks[1])==0 && outbound);
    assert(fseek(outbound,44+long(outbound_origin*2),SEEK_SET)==0);
    int16_t outbound_pcm[1280];assert(fread(outbound_pcm,2,1280,outbound)==1280);fclose(outbound);
    for(unsigned i=0;i<1280;++i)assert(outbound_pcm[i]==(i>=640 && i<960 ? 0 : 1000));
    store.Finish(400,false);
    // Circular storage: use real bundle sizes, not an unlink counter.
    CallRecords::Impl cycle;cycle.base="cycle";assert(mkdir("cycle",0775)==0);
    cycle.mounted=true;cycle.queue=new CallRecords::Impl::Event[kTextSlots];
    service.impl_=&cycle;
    std::vector<std::string> ids;
    for(unsigned n=0;n<5;++n){
        phone.call_id=100+n;cycle.Begin(phone,0);
        ids.emplace_back(cycle.current.id);
        service.Capture(false,pcm,320,16000);service.Capture(true,pcm,320,16000);
        cycle.Finish(20,false);assert(cycle.current.save==CallSaveState::Saved);
        // A bundle includes every sidecar, not just allowlisted exported files.
        FILE* payload=fopen(cycle.Path(ids.back().c_str(),"caller-asr.jsonl").c_str(),"wb");
        assert(payload && fseek(payload,4*1024*1024-1,SEEK_SET)==0);
        assert(fputc(0,payload)!=EOF);fclose(payload);
    }
    {std::ofstream keep("cycle/keep.txt");keep<<"unrelated";}
    Copy(cycle.post_id,ids[0].c_str());cycle.post_running=true;
    cycle.OpenPlayback(ids[1].c_str());assert(cycle.playback_files[0]);
    fake_root="cycle";fake_capacity=UsedSpace()+2500000;
    assert(cycle.EnsureSpace());
    assert(cycle.view.recycled_records==2 && cycle.total==3);
    assert(cycle.view.free_bytes>=kRecycleTargetBytes);
    for(unsigned n:{0,1,4})assert(ReadInfo(cycle.Path(ids[n].c_str(),"meta.json"),info));
    for(unsigned n:{2,3})assert(!std::filesystem::exists("cycle/"+ids[n]));
    assert(!std::filesystem::exists("cycle/deleted-"+ids[2]));
    assert(std::filesystem::exists("cycle/keep.txt"));
    cycle.ClosePlayback();
    phone.call_id=110;cycle.Begin(phone,0);const auto live=std::string(cycle.current.id);
    // A long call crosses the low watermark; Flush evicts an older completed
    // bundle without Recover changing current metadata, serial, or producer token.
    const auto live_token=cycle.token.load(),live_serial=cycle.serial;
    fake_capacity=UsedSpace()+2500000;
    service.Capture(false,pcm,320,16000);service.Capture(true,pcm,320,16000);
    cycle.Flush();
    assert(cycle.token==live_token && cycle.serial==live_serial && cycle.current.id==live);
    assert(cycle.current.save==CallSaveState::Recording);
    assert(ReadInfo(cycle.Path(live.c_str(),"meta.json"),info) && info.save==CallSaveState::Recording);
    assert(ReadInfo(cycle.Path(ids[0].c_str(),"meta.json"),info)); // cloud pin
    assert(!std::filesystem::exists("cycle/"+ids[1]));
    assert(!std::filesystem::exists("cycle/"+ids[4]));
    service.Capture(false,pcm,320,16000);service.Capture(true,pcm,320,16000);
    cycle.Finish(40,false);assert(cycle.current.save==CallSaveState::Saved);
    assert(cycle.current.dropped_frames==0 && cycle.current.captured_samples[0]==640);
    // A protected-only card fails honestly; an active record never gets renamed.
    cycle.OpenPlayback(live.c_str());
    fake_capacity=UsedSpace()+1000000;
    assert(!cycle.EnsureSpace());
    assert(cycle.total==2 && std::filesystem::exists("cycle/"+live));
    assert(!strcmp(cycle.view.recycle_error,"no_recyclable_records"));
    cycle.ClosePlayback();
    cycle.FinalizeTexts();
    // A nested directory and an index write failure leave canonical data intact.
    const auto nested_cycle=cycle.Path(live.c_str(),"unrelated");
    assert(mkdir(nested_cycle.c_str(),0775)==0);
    assert(!cycle.EnsureSpace() && cycle.total==2);
    assert(rmdir(nested_cycle.c_str())==0);
    assert(mkdir("cycle/index.new",0775)==0);
    assert(!cycle.EnsureSpace() && cycle.total==2);
    assert(std::filesystem::exists("cycle/"+live));
    assert(rmdir("cycle/index.new")==0);
    // Commit failure after staging must roll the directory back, preserving the
    // old committed index instead of running recovery on an active call.
    remove("cycle/index.bin.bak");assert(mkdir("cycle/index.bin.bak",0775)==0);
    {std::ofstream blocker("cycle/index.bin.bak/keep");blocker<<"block rename";}
    assert(!strcmp(cycle.RemoveBundle(live.c_str()),"index_commit_failed"));
    assert(cycle.total==2 && cycle.mounted && std::filesystem::exists("cycle/"+live));
    assert(!std::filesystem::exists("cycle/deleted-"+live));
    remove("cycle/index.bin.bak/keep");assert(rmdir("cycle/index.bin.bak")==0);
    // Power loss between directory rename and index commit: mount cleanup plus
    // Recover excludes the tombstone and retains a complete, readable index.
    const auto staged_cycle="cycle/deleted-"+live;
    assert(rename(("cycle/"+live).c_str(),staged_cycle.c_str())==0);
    assert(!cycle.PurgeTombstones());cycle.Recover();
    assert(cycle.total==1 && !std::filesystem::exists(staged_cycle));
    assert(cycle.Indexed(0,info) && info.id==ids[0]);
    // Releasing the final cloud pin lets an initially full card start recording.
    cycle.post_running=false;fake_capacity=UsedSpace()+1000000;
    phone.call_id=120;cycle.Begin(phone,0);
    assert(cycle.current.save==CallSaveState::Recording && cycle.total==1);
    assert(!std::filesystem::exists("cycle/"+ids[0]));
    service.Capture(false,pcm,320,16000);service.Capture(true,pcm,320,16000);
    cycle.Finish(20,false);assert(cycle.current.save==CallSaveState::Saved);
    fake_root=nullptr;fake_free=64000000;phone_fresh=false;
    // A completed model result persists both text and its provenance. An old
    // schema without summary_model remains readable with unknown provenance.
    Copy(cycle.post_id,cycle.current.id);cycle.post_running=true;cycle.post_ready=true;
    cycle.post_result.summary_complete=true;
    cycle.post_result.summary="Caller requested a delivery tomorrow.";
    fake_us+=1000000;cycle.Postprocess();
    assert(ReadInfo(cycle.Path(cycle.current.id,"meta.json"),info));
    assert(!strcmp(info.summary_model,kCallSummaryModel) && !strcmp(info.summary_state,"complete"));
    assert(!strcmp(info.summary,"Caller requested a delivery tomorrow."));
    assert(!strcmp(cycle.view.updated_record.id,info.id));
    assert(!strcmp(cycle.view.updated_record.summary,info.summary));
    // Equal-length padded WAVs cannot certify two complete capture tracks.
    // One track disappearing mid-call remains playable but must be Incomplete.
    service.impl_=&cycle;
    phone.call_id=121;cycle.Begin(phone,0);
    service.Capture(false,pcm,320,16000);service.Capture(true,pcm,320,16000);
    cycle.Drain();fake_us+=3000000;
    service.Capture(false,pcm,320,16000);cycle.Drain();
    cycle.Finish(3020,false);
    assert(cycle.current.audio_available && cycle.current.save==CallSaveState::Incomplete);
    assert(!strcmp(cycle.current.error,"media_ended_early"));
    assert(cycle.current.missing_tail_ms[1]==3000 && cycle.current.missing_tail_ms[0]==0);
    assert(ReadInfo(cycle.Path(cycle.current.id,"meta.json"),info));
    assert(info.last_media_end_ms[1]==20 && info.missing_tail_ms[1]==3000);
    // An ordinary short finalization tail is permitted, without hiding its size.
    phone.call_id=122;cycle.Begin(phone,0);
    service.Capture(false,pcm,320,16000);service.Capture(true,pcm,320,16000);
    cycle.Finish(500,false);assert(cycle.current.save==CallSaveState::Saved);
    assert(cycle.current.missing_tail_ms[0]==480);
    service.impl_=&store;
    // Text summary eligibility is independent of failed WAV saving.
    info.save=CallSaveState::Failed;info.audio_available=false;Copy(info.summary_state,"pending");
    assert(WriteJson(cycle.Path(info.id,"meta.json"),InfoJson(info)));
    cycle.FinalizeTexts();
    cycle.Recover();assert(ReadInfo(cycle.Path(info.id,"meta.json"),info));
    assert(!strcmp(info.summary_state,"pending"));
    // Model success is not saved success if the metadata commit fails.
    assert(mkdir(cycle.Path(info.id,"meta.json.tmp").c_str(),0775)==0);
    Copy(cycle.post_id,info.id);cycle.post_running=true;cycle.post_ready=true;
    cycle.post_result.summary_complete=true;cycle.post_result.summary="Not committed";
    cycle.Postprocess();
    assert(!cycle.view.updated_record.id[0]);
    assert(!strcmp(cycle.view.storage_error,"metadata_commit_failed"));
    assert(ReadInfo(cycle.Path(info.id,"meta.json"),info) && !strcmp(info.summary_state,"pending"));
    assert(rmdir(cycle.Path(info.id,"meta.json.tmp").c_str())==0);
    cycle.post_result={};cycle.post_result.empty=true;cycle.post_result.error="no_transcript";
    cycle.post_ready=true;cycle.post_running=true;cycle.Postprocess();
    assert(ReadInfo(cycle.Path(info.id,"meta.json"),info));
    assert(!strcmp(info.summary_state,"empty"));
    cycle.post_result={};cycle.post_result.canceled=true;
    cycle.post_result.error="preempted_by_call";
    cycle.post_ready=true;cycle.post_running=true;cycle.Postprocess();
    assert(ReadInfo(cycle.Path(info.id,"meta.json"),info));
    assert(!strcmp(info.summary_state,"pending") && cycle.post_scan_offset==0);
    cycle.post_result={};cycle.post_result.summary_complete=true;
    cycle.post_result.summary="Summary from available text despite audio failure.";
    cycle.post_ready=true;cycle.post_running=true;cycle.Postprocess();
    assert(ReadInfo(cycle.Path(info.id,"meta.json"),info));
    assert(!info.audio_available && !strcmp(info.summary_state,"complete"));
    delete[] cycle.queue;delete[] store.queue;service.impl_=nullptr;
}
'''
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            for name, content in stubs.items():
                target = path / name
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_text(content, encoding="utf8")
            src, exe = path / "storage.cc", path / "storage.exe"
            src.write_text(code, encoding="utf8")
            compiler = [CXX]
            if Path(CXX).name.lower() in ("zig", "zig.exe"):
                compiler.append("c++")
            cjson = ROOT / "managed_components/espressif__cjson/cJSON"
            c_compiler = [CXX, "cc"] if Path(CXX).name.lower() in ("zig", "zig.exe") else [os.environ.get("CC") or shutil.which("cc") or "gcc"]
            cjson_object = path / "cjson.o"
            result = subprocess.run(c_compiler + ["-c", str(cjson / "cJSON.c"), "-o", str(cjson_object)],
                                    capture_output=True, text=True, timeout=180)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            result = subprocess.run(compiler + ["-std=c++23", "-UNDEBUG", "-include", str(path / "platform.h"),
                "-I", str(path), "-I", str(ROOT / "main"), "-I", str(ROOT / "main/boards/common"),
                "-I", str(cjson), str(src), str(cjson_object),
                "-o", str(exe)], capture_output=True, text=True, timeout=180)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            result = subprocess.run([str(exe)], cwd=path, capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
