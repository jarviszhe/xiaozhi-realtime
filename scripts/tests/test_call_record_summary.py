"""Exercise production text-only summaries with real JSON/files and a fake HTTP transport."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
CXX = os.environ.get("PHONE_AI_CXX") or shutil.which("c++") or shutil.which("g++")


@unittest.skipUnless(CXX, "requires a native C++ compiler (PHONE_AI_CXX)")
class CallRecordSummaryTests(unittest.TestCase):
    def test_final_text_only_empty_failure_cancel_and_bounded_input(self):
        stubs = {
            "esp_log.h": "#pragma once\n#define ESP_LOGI(...) ((void)0)\n#define ESP_LOGE(...) ((void)0)\n",
            "esp_timer.h": "#pragma once\n#include <cstdint>\ninline int64_t esp_timer_get_time(){return 1000000;}\n",
            "esp_heap_caps.h": r'''#pragma once
#include <cstdlib>
#define MALLOC_CAP_INTERNAL 1
#define MALLOC_CAP_SPIRAM 2
#define MALLOC_CAP_8BIT 4
inline bool fail_alloc=false;
inline void* heap_caps_malloc(size_t n,unsigned caps){if(caps!=6)std::abort();return fail_alloc?nullptr:std::malloc(n);}
inline void heap_caps_free(void* p){std::free(p);}
inline size_t heap_caps_get_free_size(unsigned){return 8000000;}
inline size_t heap_caps_get_minimum_free_size(unsigned){return 100000;}
inline size_t heap_caps_get_largest_free_block(unsigned){return 8000000;}
''',
            "platform.h": r'''#pragma once
#define BOARD_H
#define CONFIG_PHONE_RECORDS 1
#include <algorithm>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
inline unsigned requests=0;
inline bool open_ok=true,read_ok=true,cancel_now=false,cancel_on_read=false;
inline int status_code=200;
inline std::string request_body,request_url;
inline std::string response_body=R"({"choices":[{"finish_reason":"stop","message":{"content":"用户预约明天送货。"}}]})";
struct Http {
    size_t position=0;
    void SetTimeout(int){}
    void SetHeader(const std::string&,const std::string&){}
    void SetContent(const std::string& s){request_body=s;}
    bool Open(const char*,const char* url){++requests;request_url=url;return open_ok;}
    std::optional<int> GetStatusCode(){return status_code;}
    std::optional<int> Read(char* p,size_t n){
        if(cancel_on_read)cancel_now=true;
        if(!read_ok)return std::nullopt;
        n=std::min(n,response_body.size()-position);
        memcpy(p,response_body.data()+position,n);position+=n;return int(n);
    }
    void Close(){}
};
// Deliberately offers no WebSocket/ASR API: the production summary has no such dependency.
struct Network {std::unique_ptr<Http> CreateHttp(int){return std::make_unique<Http>();}};
struct Board {
    static Board& GetInstance(){static Board b;return b;}
    Network* GetNetwork(){static Network n;return &n;}
};
'''
        }
        code = r'''
#include "platform.h"
#include "call_record_cloud.cc"
#include <cassert>
#include <fstream>
bool AliyunRealtimeConfig::IsReady()const{return !workspace_id.empty() && !api_key.empty();}
int main(){
    AliyunRealtimeConfig config;config.workspace_id="test";config.api_key="placeholder";
    config.region="ap-southeast-1"; // No obsolete ASR region restriction.
    auto canceled=[](){return cancel_now;};
    auto write=[](const std::string& text){std::ofstream f("live-transcript.jsonl");f<<text;};
    const auto finals=std::string(R"({"speaker":"caller","final":true,"text":"明天送货。"})")+"\n"+
        R"({"speaker":"ai","final":true,"text":"好的。"})"+"\n"+
        R"({"speaker":"caller","final":false,"text":"INTERIM"})"+"\n"+
        R"({"speaker":"other","final":true,"text":"BAD_ROLE"})"+"\n"+
        R"({"speaker":"caller","final":true,"text":"  \t"})"+"\n"+
        "{broken json}\n";
    write(finals);
    auto r=SummarizeCallTranscript(".",config,canceled);
    assert(r.summary_complete && !r.canceled && !r.empty && requests==1);
    auto* root=cJSON_Parse(request_body.c_str());
    assert(!strcmp(Str(root,"model"),kCallSummaryModel));
    const auto* messages=cJSON_GetObjectItem(root,"messages");
    assert(!strcmp(Str(cJSON_GetArrayItem(messages,1),"content"),"用户: 明天送货。\nAI: 好的。\n"));
    cJSON_Delete(root);
    assert(request_url.find("test.ap-southeast-1.maas.aliyuncs.com/")!=std::string::npos);
    assert(!std::ifstream("caller.wav") && !std::ifstream("assistant.wav"));
    assert(!std::ifstream("caller-asr.jsonl") && !std::ifstream("transcript.jsonl"));
    // A single speaker or partial conversation is sufficient.
    write(R"({"speaker":"ai","final":true,"text":"你好。"})"+std::string("\n"));
    r=SummarizeCallTranscript(".",config,canceled);assert(r.summary_complete);
    // No finals/missing file are terminal empty and never make a cloud request.
    const auto before=requests;
    write(R"({"speaker":"caller","final":false,"text":"partial"})"+std::string("\n"));
    r=SummarizeCallTranscript(".",config,canceled);assert(r.empty && !r.summary_complete && requests==before);
    remove("live-transcript.jsonl");
    r=SummarizeCallTranscript(".",config,canceled);assert(r.empty && requests==before);
    write(finals);
    status_code=500;r=SummarizeCallTranscript(".",config,canceled);
    assert(!r.summary_complete && r.summary.empty() && r.error=="summary_failed");status_code=200;
    open_ok=false;r=SummarizeCallTranscript(".",config,canceled);assert(!r.summary_complete);open_ok=true;
    read_ok=false;r=SummarizeCallTranscript(".",config,canceled);assert(!r.summary_complete);read_ok=true;
    response_body=R"({"choices":[{"finish_reason":"length","message":{"content":"truncated"}}]})";
    r=SummarizeCallTranscript(".",config,canceled);assert(!r.summary_complete && r.summary.empty());
    response_body="broken";r=SummarizeCallTranscript(".",config,canceled);assert(!r.summary_complete);
    response_body=R"({"choices":[{"finish_reason":"stop","message":{"content":""}}]})";
    r=SummarizeCallTranscript(".",config,canceled);assert(!r.summary_complete);
    response_body=R"({"choices":[{"finish_reason":"stop","message":{"content":"valid"}}]})";
    cancel_now=true;const auto prior=requests;r=SummarizeCallTranscript(".",config,canceled);
    assert(r.canceled && !r.summary_complete && requests==prior);
    cancel_now=false;cancel_on_read=true;r=SummarizeCallTranscript(".",config,canceled);
    assert(r.canceled && r.summary.empty());cancel_now=false;cancel_on_read=false;
    // PSRAM failure does not spill into internal SRAM or start a request.
    fail_alloc=true;r=SummarizeCallTranscript(".",config,canceled);assert(r.error=="summary_memory");fail_alloc=false;
    AliyunRealtimeConfig missing;r=SummarizeCallTranscript(".",missing,canceled);assert(r.error=="cloud_not_configured");
    // Very long conversations use exactly one bounded request with whole utterances.
    std::string many;for(int i=0;i<1000;++i)many+=std::string(R"({"speaker":"caller","final":true,"text":")")+std::string(100,'a')+"\"}\n";
    write(many);const auto count=requests;r=SummarizeCallTranscript(".",config,canceled);
    assert(r.summary_complete && requests==count+1);
    root=cJSON_Parse(request_body.c_str());
    const auto* content=Str(cJSON_GetArrayItem(cJSON_GetObjectItem(root,"messages"),1),"content");
    assert(strlen(content)<=65536 && strlen(content)>65000 && content[strlen(content)-1]=='\n');
    cJSON_Delete(root);
}
'''
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            for name, content in stubs.items():
                (path / name).write_text(content, encoding="utf8")
            src, exe = path / "summary.cc", path / "summary.exe"
            src.write_text(code, encoding="utf8")
            compiler = [CXX]
            zig = Path(CXX).name.lower() in ("zig", "zig.exe")
            if zig:
                compiler.append("c++")
            cjson = ROOT / "managed_components/espressif__cjson/cJSON"
            cc = [CXX, "cc"] if zig else [os.environ.get("CC") or shutil.which("cc") or "gcc"]
            obj = path / "cjson.o"
            result = subprocess.run(cc + ["-c", str(cjson / "cJSON.c"), "-o", str(obj)], capture_output=True, text=True, timeout=180)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            result = subprocess.run(compiler + ["-std=c++17", "-UNDEBUG", "-include", str(path / "platform.h"),
                "-I", str(path), "-I", str(ROOT / "main"), "-I", str(ROOT / "main/boards/common"),
                "-I", str(cjson), str(src), str(obj), "-o", str(exe)], capture_output=True, text=True, timeout=180)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            result = subprocess.run([str(exe)], cwd=path, capture_output=True, text=True, encoding="utf8", timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
