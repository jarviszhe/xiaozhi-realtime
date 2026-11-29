#pragma once

#include <functional>
#include <string>
#include "realtime/config.h"

// Text summarization uses the same regional workspace and key as Realtime.
inline constexpr char kCallSummaryModel[] = "qwen3.8-flash";

struct CallRecordCloudResult {
    bool empty = false;
    bool summary_complete = false;
    bool canceled = false;
    std::string summary;
    std::string error;
};

// Summarize available Realtime final text in receive order. No audio access,
// postcall ASR, or NVS access. Missing utterances are intentionally tolerated.
CallRecordCloudResult SummarizeCallTranscript(const std::string& directory,
                                              const AliyunRealtimeConfig& config,
                                              const std::function<bool()>& canceled);
