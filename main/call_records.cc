#include "call_records.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#if CONFIG_PHONE_RECORDS
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include <atomic>
#include <cerrno>
#include <ctime>
#include <mutex>
#include <string>
#include "application.h"
#include "background_work.h"
#include "board.h"
#include "cJSON.h"
#include "call_record_cloud.h"
#include "call_record_format.h"
#include "call_record_memory.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "gateway_manager.h"

namespace {
constexpr char kTag[] = "call_records";
// At two 20 ms tracks, PSRAM retains about ten seconds of SD/task stalls.
// Text has its own small bound; increasing PCM capacity must not multiply it.
constexpr size_t kPcmSlots = 1024, kTextSlots = 64, kIndexSize = 18;
constexpr uint64_t kReserveBytes = 2 * 1024 * 1024;
constexpr uint64_t kRecycleLowBytes = 4 * 1024 * 1024, kRecycleTargetBytes = 8 * 1024 * 1024;
constexpr unsigned kRecycleBatch = 8, kBundleFiles = 128;
// Keep the storage identity through a short control reconnect. This does not
// extend the phone/media lease or declare the interrupted speech successful.
constexpr int64_t kRecordStateGraceUs = 30000000;
constexpr int64_t kTranscriptGraceUs = 1000000;
const char* SaveName(CallSaveState s) {
    static const char* names[] = {"unavailable", "ready",      "recording", "saving",
                                  "saved",       "incomplete", "failed"};
    return names[unsigned(s)];
}
template <size_t N>
void Copy(char (&out)[N], const char* text) {
    snprintf(out, N, "%s", text ? text : "");
}
bool Sync(FILE* file) { return file && fflush(file) == 0 && fsync(fileno(file)) == 0; }
bool ReadJson(const std::string& path, cJSON** json) {
    *json = nullptr;
    for (const auto& candidate : {path, path + ".bak"}) {
        FILE* f = fopen(candidate.c_str(), "rb");
        if (!f)
            continue;
        struct stat st{};
        if (!fstat(fileno(f), &st) && st.st_size > 0 && st.st_size <= 16384) {
            auto buffer = call_record::Buffer(st.st_size + 1, "metadata_read");
            if (buffer && fread(buffer.get(), 1, st.st_size, f) == size_t(st.st_size)) {
                buffer.get()[st.st_size] = 0;
                *json = cJSON_Parse(buffer.get());
            }
        }
        fclose(f);
        if (*json)
            return true;
    }
    return false;
}
const char* String(const cJSON* j, const char* key) {
    const auto* p = cJSON_GetObjectItemCaseSensitive(j, key);
    return cJSON_IsString(p) ? p->valuestring : "";
}
double Number(const cJSON* j, const char* key) {
    const auto* p = cJSON_GetObjectItemCaseSensitive(j, key);
    return cJSON_IsNumber(p) ? p->valuedouble : 0;
}
bool WriteJson(const std::string& path, cJSON* j) {
    if (!j)
        return false;
    char* text = cJSON_PrintUnformatted(j);
    cJSON_Delete(j);
    if (!text)
        return false;
    // Keep the last committed metadata until the replacement has been flushed.
    const auto temporary = path + ".tmp";
    FILE* f = fopen(temporary.c_str(), "wb");
    bool ok = f && fwrite(text, 1, strlen(text), f) == strlen(text) && Sync(f);
    if (f && fclose(f))
        ok = false;
    cJSON_free(text);
    if (ok)
        ok = call_record::CommitFile(temporary.c_str(), path.c_str());
    return ok;
}
cJSON* InfoJson(const CallRecordInfo& r) {
    auto* j = cJSON_CreateObject();
    if (!j)
        return nullptr;
    cJSON_AddNumberToObject(j, "schema", 1);
    cJSON_AddStringToObject(j, "id", r.id);
    cJSON_AddNumberToObject(j, "call_id", r.call_id);
    cJSON_AddBoolToObject(j, "assistant_tail_check_required", r.audio_tap_version < 2);
    for (unsigned t = 0; t < 2; ++t) {
        cJSON_AddNumberToObject(j, t ? "assistant_first_media_ms" : "caller_first_media_ms",
                                r.first_media_ms[t]);
        cJSON_AddNumberToObject(j, t ? "assistant_captured_samples" : "caller_captured_samples",
                                r.captured_samples[t]);
        cJSON_AddNumberToObject(j, t ? "assistant_last_media_end_ms" : "caller_last_media_end_ms",
                                r.last_media_end_ms[t]);
        cJSON_AddNumberToObject(j, t ? "assistant_missing_tail_ms" : "caller_missing_tail_ms",
                                r.missing_tail_ms[t]);
        if (r.gap_details_available) {
            cJSON_AddNumberToObject(j, t ? "assistant_gap_samples" : "caller_gap_samples",
                                    r.track_gap_samples[t]);
            cJSON_AddNumberToObject(j, t ? "assistant_gap_events" : "caller_gap_events",
                                    r.track_gap_events[t]);
            cJSON_AddNumberToObject(j, t ? "assistant_max_gap_samples" : "caller_max_gap_samples",
                                    r.track_max_gap_samples[t]);
        }
    }
    cJSON_AddBoolToObject(j, "gap_details_available", r.gap_details_available);
    cJSON_AddStringToObject(j, "caller", r.caller);
    cJSON_AddStringToObject(j, "save", SaveName(r.save));
    cJSON_AddStringToObject(j, "error", r.error);
    cJSON_AddNumberToObject(j, "started_at", r.started_at);
    cJSON_AddNumberToObject(j, "ended_at", r.ended_at);
    cJSON_AddNumberToObject(j, "duration_ms", r.duration_ms);
    cJSON_AddStringToObject(j, "answer_mode", r.answer_mode);
    cJSON_AddBoolToObject(j, "taken_over", r.taken_over);
    cJSON_AddNumberToObject(j, "takeover_ms", r.takeover_ms);
    cJSON_AddBoolToObject(j, "audio_available", r.audio_available);
    cJSON_AddNumberToObject(j, "dropped_frames", r.dropped_frames);
    cJSON_AddNumberToObject(j, "gap_samples", r.gap_samples);
    if (r.audio_tap_version) {
        cJSON_AddNumberToObject(j, "audio_tap_version", r.audio_tap_version);
        cJSON_AddStringToObject(j, "caller_audio_source",
                                "received_gateway_pcm_after_transport_decode");
        cJSON_AddStringToObject(j, "assistant_audio_source",
                                r.audio_tap_version >= 2
                                    ? "offered_reply_pcm_including_staged_cancelled_audio"
                                    : "sent_gateway_pcm_after_transport_decode");
        cJSON_AddStringToObject(j, "audio_timeline",
                                r.audio_tap_version >= 2
                                    ? "reply_offer_sequence_before_gateway_playout"
                                    : "hfap_sequence_with_actual_missing_packets");
    }
    cJSON_AddNumberToObject(j, "text_drops", r.text_drops);
    cJSON_AddNumberToObject(j, "queue_peak", r.queue_peak);
    cJSON_AddNumberToObject(j, "max_write_ms", r.max_write_ms);
    cJSON_AddNumberToObject(j, "max_sync_ms", r.max_sync_ms);
    cJSON_AddNumberToObject(j, "max_drain_gap_ms", r.max_drain_gap_ms);
    cJSON_AddStringToObject(j, "summary", r.summary);
    cJSON_AddStringToObject(j, "summary_state", r.summary_state);
    cJSON_AddStringToObject(j, "summary_model", r.summary_model);
    cJSON_AddStringToObject(j, "transcription_state", r.transcription_state);
    return j;
}
bool ReadInfo(const std::string& path, CallRecordInfo& r) {
    cJSON* j = nullptr;
    if (!ReadJson(path, &j))
        return false;
    r = {};
    Copy(r.id, String(j, "id"));
    r.call_id = Number(j, "call_id");
    for (unsigned t = 0; t < 2; ++t) {
        r.first_media_ms[t] = Number(j, t ? "assistant_first_media_ms" : "caller_first_media_ms");
        r.captured_samples[t] =
            Number(j, t ? "assistant_captured_samples" : "caller_captured_samples");
        r.last_media_end_ms[t] =
            Number(j, t ? "assistant_last_media_end_ms" : "caller_last_media_end_ms");
        r.missing_tail_ms[t] =
            Number(j, t ? "assistant_missing_tail_ms" : "caller_missing_tail_ms");
        r.track_gap_samples[t] = Number(j, t ? "assistant_gap_samples" : "caller_gap_samples");
        r.track_gap_events[t] = Number(j, t ? "assistant_gap_events" : "caller_gap_events");
        r.track_max_gap_samples[t] =
            Number(j, t ? "assistant_max_gap_samples" : "caller_max_gap_samples");
    }
    r.gap_details_available = cJSON_IsTrue(cJSON_GetObjectItem(j, "gap_details_available"));
    Copy(r.caller, String(j, "caller"));
    Copy(r.error, String(j, "error"));
    Copy(r.summary, String(j, "summary"));
    Copy(r.summary_state, String(j, "summary_state"));
    Copy(r.summary_model, String(j, "summary_model"));
    Copy(r.transcription_state, String(j, "transcription_state"));
    Copy(r.answer_mode, String(j, "answer_mode"));
    r.started_at = Number(j, "started_at");
    r.ended_at = Number(j, "ended_at");
    r.duration_ms = Number(j, "duration_ms");
    r.takeover_ms = Number(j, "takeover_ms");
    r.dropped_frames = Number(j, "dropped_frames");
    r.gap_samples = Number(j, "gap_samples");
    r.audio_tap_version = Number(j, "audio_tap_version");
    r.text_drops = Number(j, "text_drops");
    r.queue_peak = Number(j, "queue_peak");
    r.max_write_ms = Number(j, "max_write_ms");
    r.max_sync_ms = Number(j, "max_sync_ms");
    r.max_drain_gap_ms = Number(j, "max_drain_gap_ms");
    r.taken_over = cJSON_IsTrue(cJSON_GetObjectItem(j, "taken_over"));
    r.audio_available = cJSON_IsTrue(cJSON_GetObjectItem(j, "audio_available"));
    for (unsigned i = 0; i <= unsigned(CallSaveState::Failed); ++i)
        if (!strcmp(String(j, "save"), SaveName(CallSaveState(i))))
            r.save = CallSaveState(i);
    const bool valid = Number(j, "schema") == 1 && call_record::ValidId(r.id);
    cJSON_Delete(j);
    return valid;
}
}  // namespace

struct CallRecords::Impl {
    // Both media taps execute on PhoneBridge::Run, so this is a single-producer,
    // single-consumer ring. Text events have a separate queue and cannot contend
    // with the audio producer. Release/acquire publishes complete PCM frames.
    struct PcmEvent {
        uint64_t position;
        uint32_t token, ms;
        uint16_t samples;
        uint8_t type;
        int16_t pcm[320];
    };
    PcmEvent pcm_queue[kPcmSlots]{};
    std::atomic<uint32_t> pcm_head{0}, pcm_tail{0};
    std::atomic<uint32_t> queue_peak{0}, text_drops{0};
    int64_t last_drain_us = 0;
    call_record::MediaClock media_clock[2];
    struct Event {
        uint64_t position = UINT64_MAX;
        uint32_t token, ms;
        uint16_t samples;
        uint8_t type;  // 0 caller PCM, 1 transmitted PCM, 2/3 final text, 4/5 partial text
        union {
            int16_t pcm[320];
            char text[1536];
        };
    };
    enum class Request { None, Page, Detail, Play, Remount, Delete };
    std::mutex mutex, queue_mutex, file_mutex;
    CallRecordView view;
    Event* queue = nullptr;
    size_t head = 0, count = 0;
    std::atomic<uint32_t> token{0}, dropped{0};
    std::atomic<int64_t> began_us{0};
    std::atomic<bool> playback_stop{false}, playback_pause{false};
    std::atomic<int64_t> playback_seek{-1};
    Request request = Request::None;
    char requested_id[18]{};
    uint32_t requested_offset = 0;
    bool mounted = false, active = false, state_interrupted = false;
    int64_t next_mount_retry_us = 0;
    uint32_t mount_retry_ms = 5000;
    uint32_t call_id = 0, serial = 0, total = 0;
    uint32_t next_token = 0;
    // The queue lock protects the text producer identity independently of PCM.
    uint32_t text_token = 0, text_call_id = 0, closing_token = 0;
    int64_t text_began_us = 0, text_deadline_us = 0;
    int64_t fresh_us = 0, sync_us = 0;
    std::string base;
    CallRecordInfo current;
    FILE* tracks[2]{};
    FILE* texts = nullptr;
    char file_buffers[2][4096]{};
    uint64_t written[2]{};
    char last_partial[2][1536]{};
    FILE* playback_files[2]{};
    // Impl itself lives in PSRAM. Reuse these read-ahead buffers rather than
    // allocating stdio buffers from scarce internal SRAM on every replay.
    char playback_buffers[2][8192]{};
    char playback_id[18]{};
    uint64_t playback_samples = 0, playback_position = 0;
    std::atomic<uint32_t> playback_generation{0};
    std::atomic<uint32_t> playback_ready{0}, playback_progress_id{0}, playback_output_ms{0};
    std::atomic<int64_t> playback_last_output_us{0};
    std::atomic<uint32_t> playback_max_gap_ms{0}, playback_stalls{0};
    uint32_t playback_read_max_ms = 0;
    bool playback_wait_reset = false, playback_paused = false;
    Event event{};
    AliyunRealtimeConfig cloud_config;
    std::atomic<bool> post_running{false}, post_cancel{false};
    bool post_ready = false;
    CallRecordCloudResult post_result;
    char post_id[18]{};
    uint32_t post_scan_offset = 0;
    int64_t space_check_us = 0;
    bool reclaiming = false;

    std::string Path(const char* id, const char* file) const {
        return base + "/" + id + "/" + file;
    }
    void Publish() {
        std::lock_guard<std::mutex> lock(mutex);
        view.mounted = mounted;
        view.total = total;
        view.save = current.save;
        view.circular_enabled = true;
        ++view.revision;
    }
    void Failure(const char* reason) {
        if (!current.error[0])
            Copy(current.error, reason);
        current.save = CallSaveState::Failed;
        ESP_LOGE(kTag, "write_failed id=%s reason=%s errno=%d", current.id, reason, errno);
        Publish();
    }
    bool Space() {
        uint64_t capacity = 0, available = 0;
        if (mounted && esp_vfs_fat_info("/sdcard", &capacity, &available) != ESP_OK) {
            std::lock_guard<std::mutex> lock(mutex);
            Copy(view.storage_error, "storage_read_failed");
            view.free_bytes = 0;
            return false;
        }
        std::lock_guard<std::mutex> lock(mutex);
        view.total_bytes = capacity;
        view.free_bytes = available;
        if (!strcmp(view.storage_error, "storage_read_failed"))
            view.storage_error[0] = 0;
        return mounted;
    }
    bool Protected(const char* id) const {
        return ((active || texts) && !strcmp(current.id, id)) ||
               (post_running && !strcmp(post_id, id)) ||
               (playback_id[0] && !strcmp(playback_id, id));
    }
    // FatFS has no symlinks. Reject them on host filesystems as well.
    static bool EntryStat(const char* path, struct stat* st) {
#if defined(__unix__) || defined(__APPLE__)
        return lstat(path, st) == 0;
#else
        return stat(path, st) == 0;
#endif
    }
    const char* CheckBundle(const std::string& path) {
        struct stat st{};
        if (!EntryStat(path.c_str(), &st) || !S_ISDIR(st.st_mode))
            return "directory_read_failed";
        DIR* dir = opendir(path.c_str());
        if (!dir)
            return "directory_read_failed";
        const char* error = nullptr;
        unsigned files = 0;
        while (auto* entry = readdir(dir)) {
            if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
                continue;
            if (++files > kBundleFiles || !EntryStat((path + "/" + entry->d_name).c_str(), &st) ||
                !S_ISREG(st.st_mode)) {
                error = "unexpected_directory_entry";
                break;
            }
        }
        closedir(dir);
        return error;
    }
    const char* PurgeBundle(const std::string& path) {
        if (auto* error = CheckBundle(path))
            return error;
        DIR* dir = opendir(path.c_str());
        if (!dir)
            return "staged_read_failed";
        const char* error = nullptr;
        while (auto* entry = readdir(dir)) {
            if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
                continue;
            if (unlink((path + "/" + entry->d_name).c_str())) {
                error = "unlink_failed";
                break;
            }
        }
        closedir(dir);
        if (!error && rmdir(path.c_str()))
            error = "directory_remove_failed";
        return error;
    }
    // Resume tombstones before rebuilding the index, even if the card is full.
    // A deleted-* directory can never be interpreted as a recording again.
    const char* PurgeTombstones() {
        DIR* dir = opendir(base.c_str());
        if (!dir)
            return "directory_read_failed";
        const char* error = nullptr;
        unsigned n = 0;
        while (auto* entry = readdir(dir)) {
            if (strncmp(entry->d_name, "deleted-", 8) || !call_record::ValidId(entry->d_name + 8))
                continue;
            struct stat st{};
            if (Protected(entry->d_name + 8) ||
                EntryStat((base + "/" + (entry->d_name + 8)).c_str(), &st)) {
                error = "staged_conflict";
                continue;
            }
            if (++n > kRecycleBatch)
                break;
            if (auto* failure = PurgeBundle(base + "/" + entry->d_name))
                error = failure;
        }
        closedir(dir);
        return error;
    }
    void IndexChanged(const char* removed = nullptr) {
        post_scan_offset = 0;
        std::lock_guard<std::mutex> lock(mutex);
        ++view.index_generation;
        if (removed && !strcmp(view.detail.id, removed)) {
            view.detail = {};
            Copy(view.detail.error, "record_recycled");
            view.transcript[0] = 0;
            view.transcript_offset = view.transcript_next = view.transcript_previous = 0;
            view.transcript_more = false;
            view.playback_ms = view.playback_duration_ms = 0;
        }
    }
    // Caller holds file_mutex. Never use Recover while recording: it repairs
    // Recording metadata and would corrupt the currently open call's identity.
    const char* RemoveBundle(const char* id) {
        if (Protected(id))
            return "record_in_use";
        const auto source = base + "/" + id, trash = base + "/deleted-" + id;
        struct stat st{};
        const bool staged = EntryStat(trash.c_str(), &st);
        if (staged && EntryStat(source.c_str(), &st))
            return "staged_conflict";
        if (!staged) {
            CallRecordInfo info;
            if (!ReadInfo(Path(id, "meta.json"), info) || strcmp(info.id, id) ||
                info.save == CallSaveState::Recording || info.save == CallSaveState::Saving ||
                info.save == CallSaveState::Unavailable)
                return "not_finalized";
        }
        if (auto* error = CheckBundle(staged ? trash : source))
            return error;
        // Build an index replacement first. The old committed index remains valid
        // until staging succeeds; a failed commit attempts to restore the bundle.
        FILE* old = fopen((base + "/index.bin").c_str(), "rb");
        FILE* next = fopen((base + "/index.new").c_str(), "wb");
        bool ok = next && (old || !total);
        uint32_t kept = 0;
        char entry[kIndexSize]{};
        for (uint32_t i = 0; ok && i < total; ++i) {
            ok = fread(entry, 1, sizeof(entry), old) == sizeof(entry) && !entry[17] &&
                 call_record::ValidId(entry);
            if (ok && strcmp(entry, id)) {
                ok = fwrite(entry, 1, sizeof(entry), next) == sizeof(entry);
                ++kept;
            }
        }
        if (old)
            fclose(old);
        if (next) {
            ok &= Sync(next);
            ok &= fclose(next) == 0;
        }
        if (!ok)
            return "index_write_failed";
        if (!staged && rename(source.c_str(), trash.c_str()))
            return "stage_failed";
        if (!call_record::CommitFile((base + "/index.new").c_str(),
                                     (base + "/index.bin").c_str())) {
            if (!staged && rename(trash.c_str(), source.c_str())) {
                mounted = false;
                std::lock_guard<std::mutex> lock(mutex);
                Copy(view.storage_error, "index_recovery_required");
            }
            return "index_commit_failed";
        }
        total = kept;
        IndexChanged(id);
        return PurgeBundle(trash);
    }
    // Bounded work on the storage task. Capture remains a lock-free PSRAM queue.
    // Refresh actual FAT free space after each bundle; never trust estimated sizes.
    bool EnsureSpace(uint64_t extra = 0) {
        space_check_us = esp_timer_get_time();
        if (!Space())
            return false;
        const uint64_t hard = kReserveBytes + extra;
        if (view.free_bytes < std::max(kRecycleLowBytes, hard))
            reclaiming = true;
        if (!reclaiming)
            return true;
        std::unique_lock<std::mutex> files(file_mutex, std::try_to_lock);
        if (!files.owns_lock())
            return view.free_bytes >= hard;
        const auto start = esp_timer_get_time();
        const char* error = PurgeTombstones();
        if (!Space())
            return false;
        const uint64_t target = std::max(kRecycleTargetBytes, hard);
        unsigned removed = 0;
        // Offset total-1 is oldest. On removal total shrinks and the next oldest
        // has the same offset; skipped protected/invalid records are never retried
        // in this pass. No list proportional to card contents is allocated.
        uint32_t offset = total;
        while (mounted && view.free_bytes < target && offset && removed < kRecycleBatch &&
               esp_timer_get_time() - start < 250000) {
            CallRecordInfo record;
            if (!Indexed(--offset, record) || Protected(record.id))
                continue;
            const uint32_t before = total;
            const char* failure = RemoveBundle(record.id);
            if (failure) {
                error = failure;
            } else {
                ++removed;
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    ++view.recycled_records;
                    Copy(view.last_recycled_id, record.id);
                }
                ESP_LOGI(kTag, "recycled id=%s", record.id);
            }
            // A failed purge may still have committed removal from the index.
            if (total != before)
                offset = std::min(offset, total);
            if (!Space())
                return false;
            if (active)
                DrainAudio();
        }
        reclaiming = view.free_bytes < target;
        {
            std::lock_guard<std::mutex> lock(mutex);
            Copy(view.recycle_error, !reclaiming ? ""
                                     : error     ? error
                                     : offset    ? "recycle_pending"
                                                 : "no_recyclable_records");
            view.recycle_max_ms =
                std::max<uint32_t>(view.recycle_max_ms, (esp_timer_get_time() - start) / 1000);
        }
        if (removed) {
            LoadPage(0);
            Publish();
        }
        return mounted && view.free_bytes >= hard;
    }
    void DeleteRecord(const char* id) {
        if (!call_record::ValidId(id)) {
            puts("RECORDS_DELETE success=0 error=invalid_id");
            return;
        }
        const char* error = nullptr;
        phone_status_t phone{};
        int64_t age;
        uint32_t duration;
        if (!mounted || active || post_running || playback_files[0] || playback_files[1] ||
            !gateway_manager_get_phone_status(&phone, &age, &duration) ||
            (phone.phase != PHONE_IDLE && phone.phase != PHONE_ENDED) ||
            Application::GetInstance().GetDeviceState() != kDeviceStateIdle)
            error = "busy_or_unavailable";
        std::unique_lock<std::mutex> files(file_mutex, std::try_to_lock);
        if (!error && !files.owns_lock())
            error = "record_in_use";
        if (!error)
            error = RemoveBundle(id);
        LoadPage(0);
        Space();
        Publish();
        printf("RECORDS_DELETE id=%s success=%d error=%s\n", id, !error, error ? error : "none");
    }
    void Mount() {
        if (active || post_running || texts)
            return;
        next_mount_retry_us = 0;
        std::lock_guard<std::mutex> files(file_mutex);
        ClosePlayback();
        if (mounted)
            Board::GetInstance().UnmountCallStorage();
        const char* path = nullptr;
        std::string error;
        mounted = Board::GetInstance().MountCallStorage(&path, error);
        if (mounted) {
            base = std::string(path) + "/calls";
            if (mkdir(base.c_str(), 0775) && errno != EEXIST) {
                error = "calls_directory_failed";
                mounted = false;
            }
        }
        {
            std::lock_guard<std::mutex> lock(mutex);
            Copy(view.storage_error, error.c_str());
        }
        if (mounted) {
            const char* cleanup_error = PurgeTombstones();
            if (cleanup_error) {
                std::lock_guard<std::mutex> lock(mutex);
                Copy(view.recycle_error, cleanup_error);
            }
            Recover();
            Space();
            current.save = mounted ? CallSaveState::Ready : CallSaveState::Unavailable;
            LoadPage(0);
        } else {
            current.save = CallSaveState::Unavailable;
        }
        if (mounted) {
            next_mount_retry_us = 0;
            mount_retry_ms = 5000;
        } else if (!error.compare(0, 9, "sd_mount_")) {
            next_mount_retry_us = esp_timer_get_time() + int64_t(mount_retry_ms) * 1000;
            mount_retry_ms = std::min<uint32_t>(mount_retry_ms * 3, 60000);
        }
        Publish();
        ESP_LOGI(kTag, "mount=%d error=%s total=%lu", mounted, error.c_str(), (unsigned long)total);
    }
    bool Header(unsigned track) {
        uint8_t h[44];
        if (!tracks[track] || !call_record::WavHeader(h, written[track]))
            return false;
        return fseek(tracks[track], 0, SEEK_SET) == 0 && fwrite(h, 1, 44, tracks[track]) == 44 &&
               fseek(tracks[track], 0, SEEK_END) == 0 && Sync(tracks[track]);
    }
    void Recover() {
        // Rebuild the small fixed-width index, preserving every recording directory.
        // A power loss can leave metadata, headers or the old index incomplete.
        DIR* dir = opendir(base.c_str());
        FILE* index = fopen((base + "/index.new").c_str(), "wb");
        if (!dir || !index) {
            if (dir)
                closedir(dir);
            if (index)
                fclose(index);
            mounted = false;
            std::lock_guard<std::mutex> lock(mutex);
            Copy(view.storage_error, "index_recovery_failed");
            return;
        }
        // Repeated bounded selection avoids an unbounded list in PSRAM. This runs
        // at mount only, before recording is accepted.
        char previous[18]{};
        total = serial = 0;
        bool ok = true;
        while (ok) {
            char next[18]{};
            rewinddir(dir);
            while (auto* entry = readdir(dir))
                if (call_record::ValidId(entry->d_name) && strcmp(entry->d_name, previous) > 0 &&
                    (!next[0] || strcmp(entry->d_name, next) < 0))
                    Copy(next, entry->d_name);
            if (!next[0])
                break;
            CallRecordInfo r;
            if (!ReadInfo(Path(next, "meta.json"), r)) {
                Copy(r.id, next);
                Copy(r.caller, "unknown");
                Copy(r.summary_state, "failed");
            }
            if (r.save == CallSaveState::Recording || r.save == CallSaveState::Saving ||
                r.save == CallSaveState::Unavailable) {
                r.save = CallSaveState::Incomplete;
                Copy(r.error, "interrupted_save");
                Copy(r.transcription_state, "partial");
                uint64_t largest = 0;
                bool audio = true;
                for (unsigned t = 0; t < 2; ++t) {
                    const auto file = Path(next, t ? "assistant.wav" : "caller.wav");
                    FILE* f = fopen(file.c_str(), "r+b");
                    struct stat st{};
                    if (!f || fstat(fileno(f), &st) || st.st_size < 44) {
                        if (f)
                            fclose(f);
                        audio = false;
                        continue;
                    }
                    const uint64_t n = (st.st_size - 44) / 2;
                    uint8_t h[44];
                    audio &= call_record::WavHeader(h, n) && fseek(f, 0, SEEK_SET) == 0 &&
                             fwrite(h, 1, 44, f) == 44 && Sync(f);
                    fclose(f);
                    largest = std::max(largest, n);
                }
                r.duration_ms = largest / 16;
                r.audio_available = audio && largest > 0;
                ok = WriteJson(Path(next, "meta.json"), InfoJson(r));
            }
            char entry[kIndexSize]{};
            memcpy(entry, next, 17);
            ok &= fwrite(entry, 1, kIndexSize, index) == kIndexSize;
            Copy(previous, next);
            serial = std::max(serial, uint32_t(strtoul(next, nullptr, 16)));
            ++total;
        }
        ok &= Sync(index);
        ok &= fclose(index) == 0;
        closedir(dir);
        if (!ok || !call_record::CommitFile((base + "/index.new").c_str(),
                                            (base + "/index.bin").c_str())) {
            mounted = false;
            std::lock_guard<std::mutex> lock(mutex);
            Copy(view.storage_error, "index_recovery_failed");
        }
        IndexChanged();
    }
    bool Indexed(uint32_t offset, CallRecordInfo& result) {
        if (offset >= total)
            return false;
        FILE* f = fopen((base + "/index.bin").c_str(), "rb");
        char id[kIndexSize]{};
        bool ok = f && fseek(f, (total - offset - 1) * kIndexSize, SEEK_SET) == 0 &&
                  fread(id, 1, sizeof(id), f) == sizeof(id) && call_record::ValidId(id);
        if (f)
            fclose(f);
        if (!ok)
            return false;
        if (!ReadInfo(Path(id, "meta.json"), result) || strcmp(result.id, id)) {
            result = {};
            Copy(result.id, id);
            Copy(result.error, "metadata_read_failed");
            result.save = CallSaveState::Failed;
        }
        return true;
    }
    void LoadPage(uint32_t offset) {
        CallRecordInfo rows[3], recent[2];
        unsigned n = 0;
        bool ok = mounted;
        for (unsigned i = 0; i < 3 && offset + i < total; ++i) {
            ok &= Indexed(offset + i, rows[i]);
            ++n;
        }
        for (unsigned i = 0; i < 2 && i < total; ++i)
            ok &= Indexed(i, recent[i]);
        std::lock_guard<std::mutex> lock(mutex);
        std::copy_n(rows, 3, view.rows);
        std::copy_n(recent, 2, view.recent);
        view.count = n;
        view.offset = offset;
        view.total = total;
        view.loading = false;
        if (!ok && mounted)
            Copy(view.storage_error, "index_read_failed");
        ++view.revision;
    }
    void LoadDetail(const char* id, uint32_t offset) {
        bool changed = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            changed = strcmp(view.detail.id, id) != 0;
        }
        if (changed)
            ClosePlayback();
        CallRecordInfo r;
        bool ok = call_record::ValidId(id) && ReadInfo(Path(id, "meta.json"), r);
        if (!ok) {
            r = {};
            Copy(r.error, "metadata_read_failed");
        }
        // Build the page outside the display lock; persistent text is JSONL.
        char* text =
            static_cast<char*>(heap_caps_calloc(1, 12288, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!text)
            call_record::AllocationFailure("transcript_page", 12288,
                                           MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        FILE* f =
            ok ? fopen(Path(id, !strcmp(r.transcription_state, "complete") ||
                                        !strcmp(r.transcription_state, "complete_with_audio_gaps")
                                    ? "transcript.jsonl"
                                    : "live-transcript.jsonl")
                           .c_str(),
                       "rb")
               : nullptr;
        size_t used = 0;
        uint32_t line = 0, shown = 0;
        size_t preceding_used = 0;
        uint32_t preceding_start = 0, preceding_shown = 0;
        bool more = false;
        auto buffer = call_record::Buffer(call_record::kJsonLineBytes, "transcript_line");
        bool invalid = false;
        if (text && f && buffer) {
            while (call_record::ReadLine(f, buffer.get(), call_record::kJsonLineBytes, invalid)) {
                cJSON* j = cJSON_Parse(buffer.get());
                if (!j) {
                    Copy(r.error, "transcript_read_failed");
                    break;
                }
                if (!cJSON_IsTrue(cJSON_GetObjectItem(j, "final"))) {
                    cJSON_Delete(j);
                    continue;
                }
                const uint32_t index = line++;
                const unsigned ms = Number(j, "ms");
                const char* role = String(j, "speaker");
                const char* speaker = !strcmp(role, "caller") ? "来电人"
                                      : !strcmp(role, "me")   ? "我"
                                                              : "AI";
                const char* sentence = String(j, "text");
                if (index < offset) {
                    // Recreate earlier page boundaries while doing the existing
                    // streaming scan. Long sentences can fill a page before its
                    // eight-row limit; subtracting one row or eight rows cannot
                    // recover the previous page reliably.
                    if (preceding_shown >= 8 || preceding_used + strlen(sentence) + 100 >= 12288) {
                        preceding_start = index;
                        preceding_used = 0;
                        preceding_shown = 0;
                    }
                    preceding_used += snprintf(nullptr, 0, "%02u:%02u %s\n%s\n\n", ms / 60000,
                                               ms / 1000 % 60, speaker, sentence);
                    ++preceding_shown;
                } else {
                    if (shown >= 8 || used + strlen(String(j, "text")) + 100 >= 12288) {
                        more = true;
                        cJSON_Delete(j);
                        break;
                    }
                    used += snprintf(text + used, 12288 - used, "%02u:%02u %s\n%s\n\n", ms / 60000,
                                     ms / 1000 % 60, speaker, String(j, "text"));
                    ++shown;
                }
                cJSON_Delete(j);
            }
            if (ferror(f) || invalid)
                Copy(r.error, "transcript_read_failed");
        } else {
            Copy(r.error, !text || !buffer ? "transcript_memory" : "transcript_missing");
        }
        if (f)
            fclose(f);
        {
            std::lock_guard<std::mutex> lock(mutex);
            view.detail = r;
            if (changed) {
                view.playback_ms = 0;
                view.playback_duration_ms = r.duration_ms;
            }
            Copy(view.transcript, text ? text : "");
            view.transcript_offset = offset;
            view.transcript_next = offset + shown;
            view.transcript_previous = preceding_start;
            view.transcript_more = more;
            view.loading = false;
            ++view.revision;
        }
        heap_caps_free(text);
    }
    void Begin(const phone_status_t& p, uint32_t duration) {
        FinalizeTexts();
        ClosePlayback();
        current = {};
        current.gap_details_available = true;
        written[0] = written[1] = 0;
        std::memset(last_partial, 0, sizeof(last_partial));
        dropped = 0;
        text_drops = 0;
        queue_peak = 0;
        last_drain_us = 0;
        call_id = p.call_id;
        current.call_id = p.call_id;
#if CONFIG_PHONE_REPLY_STREAM
        current.audio_tap_version = 2;
#else
        current.audio_tap_version = 1;
#endif
        active = true;
        state_interrupted = false;
        began_us = esp_timer_get_time() - int64_t(duration) * 1000;
        fresh_us = sync_us = esp_timer_get_time();
        Copy(current.caller, p.caller_length ? p.caller : "unknown");
        Copy(current.answer_mode, "ai");
        Copy(current.summary_state, "pending");
        Copy(current.transcription_state, "partial_live");
        const time_t now = time(nullptr);
        current.started_at = now >= 1704067200 ? now - duration / 1000 : 0;
        current.save = CallSaveState::Recording;
        snprintf(current.id, sizeof(current.id), "%08lx-%08lx", (unsigned long)++serial,
                 (unsigned long)esp_random());
        if (!mounted) {
            Failure("storage_unavailable");
            return;
        }
        if (!EnsureSpace()) {
            Failure(view.storage_error[0] ? "storage_read_failed" : "storage_full");
            return;
        }
        if (mkdir((base + "/" + current.id).c_str(), 0775)) {
            Failure("record_directory_failed");
            return;
        }
        for (unsigned t = 0; t < 2; ++t) {
            tracks[t] = fopen(Path(current.id, t ? "assistant.wav" : "caller.wav").c_str(), "w+b");
            if (tracks[t]) {
                setvbuf(tracks[t], file_buffers[t], _IOFBF, sizeof(file_buffers[t]));
                uint8_t h[44];
                call_record::WavHeader(h, 0);
                if (fwrite(h, 1, 44, tracks[t]) != 44)
                    Failure("audio_create_failed");
            } else {
                Failure("audio_create_failed");
            }
        }
        texts = fopen(Path(current.id, "live-transcript.jsonl").c_str(), "ab");
        if (!texts || !WriteJson(Path(current.id, "meta.json"), InfoJson(current)))
            Failure("metadata_create_failed");
        FILE* f = fopen((base + "/index.bin").c_str(), "ab");
        const bool indexed = f && fwrite(current.id, 1, kIndexSize, f) == kIndexSize && Sync(f);
        if (f)
            fclose(f);
        if (indexed) {
            ++total;
            IndexChanged();
        } else
            Failure("index_write_failed");
        if (!++next_token)
            ++next_token;
        token.store(next_token);
        {
            std::lock_guard<std::mutex> lock(queue_mutex);
            text_token = texts ? next_token : 0;
            text_call_id = p.call_id;
            text_began_us = began_us.load();
            text_deadline_us = 0;
        }
        Publish();
        ESP_LOGI(kTag, "begin id=%s call_id=%lu state=%s", current.id, (unsigned long)call_id,
                 SaveName(current.save));
    }
    bool Pad(unsigned t, uint64_t until) {
        if (!tracks[t] || until > call_record::kMaxSamples)
            return false;
        int16_t silence[320]{};
        while (written[t] < until) {
            const size_t n = std::min<uint64_t>(320, until - written[t]);
            if (fwrite(silence, 2, n, tracks[t]) != n)
                return false;
            written[t] += n;
        }
        return true;
    }
    void Consume(const Event& e, uint32_t finishing_token = 0) {
        const auto expected = finishing_token ? finishing_token : token.load();
        if (e.type < 2 ? (!active || e.token != expected)
                       : (e.token != expected && (active || e.token != closing_token)))
            return;
        if (e.type < 2) {
            if (current.save == CallSaveState::Failed)
                return;
            const uint64_t start = e.position == UINT64_MAX
                                       ? call_record::FramePosition(written[e.type], e.ms)
                                       : std::max(written[e.type], e.position);
            if (!current.captured_samples[e.type])
                current.first_media_ms[e.type] = e.ms;
            else if (start > written[e.type]) {
                const uint32_t missing = start - written[e.type];
                current.gap_samples += missing;
                current.track_gap_samples[e.type] += missing;
                ++current.track_gap_events[e.type];
                current.track_max_gap_samples[e.type] =
                    std::max(current.track_max_gap_samples[e.type], missing);
                ESP_LOGW(kTag,
                         "media_gap id=%s track=%u at_ms=%llu gap_ms=%lu clock=%s captured_ms=%lu",
                         current.id, unsigned(e.type), (unsigned long long)(written[e.type] / 16),
                         (unsigned long)(missing / 16),
                         e.position == UINT64_MAX ? "arrival" : "sequence", (unsigned long)e.ms);
            }
            const auto write_begin = esp_timer_get_time();
            const bool ok = Pad(e.type, start) && start + e.samples <= call_record::kMaxSamples &&
                            fwrite(e.pcm, 2, e.samples, tracks[e.type]) == e.samples;
            current.max_write_ms = std::max<uint32_t>(current.max_write_ms,
                                                      (esp_timer_get_time() - write_begin) / 1000);
            if (!ok) {
                Failure("audio_write_failed");
                return;
            }
            written[e.type] += e.samples;
            current.captured_samples[e.type] += e.samples;
            current.last_media_end_ms[e.type] =
                std::max(current.last_media_end_ms[e.type], e.ms + e.samples / 16);
        } else {
            if (!texts)
                return;
            auto* j = cJSON_CreateObject();
            if (!j) {
                Failure("transcript_memory");
                return;
            }
            const bool user = e.type == 2 || e.type == 4;
            cJSON_AddNumberToObject(j, "ms", e.ms);
            cJSON_AddStringToObject(j, "speaker", user ? "caller" : "ai");
            cJSON_AddBoolToObject(j, "final", e.type < 4);
            cJSON_AddStringToObject(j, "text", e.text);
            char* line = cJSON_PrintUnformatted(j);
            cJSON_Delete(j);
            if (!line || fprintf(texts, "%s\n", line) < 0)
                Failure("transcript_write_failed");
            cJSON_free(line);
        }
    }
    void Drain() {
        DrainAudio();
        for (size_t i = 0; i < kTextSlots; ++i) {
            {
                std::lock_guard<std::mutex> lock(queue_mutex);
                if (!count)
                    break;
                event = queue[head];
                head = (head + 1) % kTextSlots;
                --count;
            }
            Consume(event);
        }
    }
    void DrainAudio(uint32_t finishing_token = 0) {
        const auto now = esp_timer_get_time();
        if (active && last_drain_us)
            current.max_drain_gap_ms =
                std::max<uint32_t>(current.max_drain_gap_ms, (now - last_drain_us) / 1000);
        last_drain_us = now;
        uint32_t tail = pcm_tail.load(std::memory_order_relaxed);
        for (size_t n = 0; n < kPcmSlots && tail != pcm_head.load(std::memory_order_acquire); ++n) {
            const auto& frame = pcm_queue[tail % kPcmSlots];
            event.position = frame.position;
            event.token = frame.token;
            event.ms = frame.ms;
            event.type = frame.type;
            event.samples = frame.samples;
            std::copy_n(frame.pcm, frame.samples, event.pcm);
            pcm_tail.store(++tail, std::memory_order_release);
            Consume(event, finishing_token);
        }
    }
    void Flush() {
        const auto sync_begin = esp_timer_get_time();
        if (current.save != CallSaveState::Failed && !EnsureSpace())
            Failure(view.storage_error[0] ? "storage_read_failed" : "storage_full");
        current.duration_ms = std::max<int64_t>(0, (esp_timer_get_time() - began_us) / 1000);
        current.dropped_frames = dropped.load();
        current.text_drops = text_drops.load();
        current.queue_peak = queue_peak.load();
        if (current.save != CallSaveState::Failed && (!Header(0) || !Header(1) || !Sync(texts)))
            Failure("storage_sync_failed");
        if (!WriteJson(Path(current.id, "meta.json"), InfoJson(current)))
            Failure("metadata_write_failed");
        Space();
        current.max_sync_ms =
            std::max<uint32_t>(current.max_sync_ms, (esp_timer_get_time() - sync_begin) / 1000);
        ESP_LOGI(kTag,
                 "storage id=%s queued=%lu peak=%lu/%u drops=%lu text_drops=%lu "
                 "write_max_ms=%lu sync_max_ms=%lu drain_gap_max_ms=%lu",
                 current.id, (unsigned long)(pcm_head.load() - pcm_tail.load()),
                 (unsigned long)queue_peak.load(), unsigned(kPcmSlots),
                 (unsigned long)dropped.load(), (unsigned long)text_drops.load(),
                 (unsigned long)current.max_write_ms, (unsigned long)current.max_sync_ms,
                 (unsigned long)current.max_drain_gap_ms);
        Publish();
    }
    void Finish(uint32_t duration, bool interrupted) {
        interrupted |= state_interrupted;
        // Close the producer gate before draining; queued audio still belongs to
        // this call until Drain completes. No next-call data can enter these files.
        const auto old = token.exchange(0);
        DrainFinished(old);
        current.duration_ms = duration;
        current.ended_at = current.started_at ? current.started_at + duration / 1000 : 0;
        const bool failed = current.save == CallSaveState::Failed;
        current.save = failed ? CallSaveState::Failed : CallSaveState::Saving;
        Publish();
        bool ok = !failed;
        if (ok) {
            const uint64_t target =
                std::max<uint64_t>(uint64_t(duration) * 16, std::max(written[0], written[1]));
            const uint64_t extra = (target - written[0] + target - written[1]) * 2;
            ok = EnsureSpace(extra) && Pad(0, target) && Pad(1, target) && Header(0) && Header(1);
            if (!ok && !current.error[0] && view.free_bytes < kReserveBytes + extra)
                Copy(current.error, "storage_full");
        }
        for (auto& f : tracks)
            if (f) {
                ok &= fclose(f) == 0;
                f = nullptr;
            }
        if (texts && !Sync(texts) && !current.error[0])
            Copy(current.error, "transcript_write_failed");
        {
            std::lock_guard<std::mutex> lock(queue_mutex);
            closing_token = old;
            text_deadline_us = esp_timer_get_time() + kTranscriptGraceUs;
        }
        current.dropped_frames = dropped.load();
        current.text_drops = text_drops.load();
        current.queue_peak = queue_peak.load();
        current.audio_available = ok && written[0] && written[1];
        // Final padding makes equal-length WAVs, not evidence of captured media.
        // Preserve both idle-tail measurements. Version 2 assistant offers
        // legitimately end before hangup; only continuous streams require a tail.
        for (unsigned t = 0; t < 2; ++t)
            current.missing_tail_ms[t] = duration > current.last_media_end_ms[t]
                                             ? duration - current.last_media_end_ms[t]
                                             : 0;
        const bool ended_early = call_record::MediaEndedEarly(
            current.audio_tap_version, current.missing_tail_ms[0], current.missing_tail_ms[1]);
        // Text summaries remain eligible even when independent audio saving fails.
        if (!mounted)
            Copy(current.summary_state, "failed");
        if (!ok)
            current.save = CallSaveState::Failed;
        else if (interrupted || current.dropped_frames || current.gap_samples > 3200 ||
                 !current.captured_samples[0] || !current.captured_samples[1] || ended_early) {
            current.save = CallSaveState::Incomplete;
            if (!current.error[0])
                Copy(current.error, interrupted ? "call_state_lost"
                                    : !current.captured_samples[0] || !current.captured_samples[1]
                                        ? "missing_media"
                                    : ended_early ? "media_ended_early"
                                                  : "audio_gaps");
        } else
            current.save = CallSaveState::Saved;
        if (!ok && !current.error[0])
            Copy(current.error, "save_failed");
        if (!WriteJson(Path(current.id, "meta.json"), InfoJson(current)))
            Failure("metadata_commit_failed");
        active = false;
        post_scan_offset = 0;
        Publish();
        LoadPage(0);
        ESP_LOGI(kTag, "end id=%s save=%s duration_ms=%lu drops=%lu gaps=%lu", current.id,
                 SaveName(current.save), (unsigned long)duration,
                 (unsigned long)current.dropped_frames, (unsigned long)current.gap_samples);
    }
    void FinalizeTexts() {
        if (!texts)
            return;
        uint32_t old;
        {
            std::lock_guard<std::mutex> lock(queue_mutex);
            old = text_token;
            text_token = 0;
            text_call_id = 0;
            text_deadline_us = 0;
        }
        DrainFinished(old);
        bool ok = Sync(texts);
        ok &= fclose(texts) == 0;
        texts = nullptr;
        closing_token = 0;
        current.text_drops = text_drops.load();
        Copy(current.transcription_state, "live_final");
        if (!ok && !current.error[0])
            Copy(current.error, "transcript_write_failed");
        if (!WriteJson(Path(current.id, "meta.json"), InfoJson(current))) {
            std::lock_guard<std::mutex> lock(mutex);
            Copy(view.storage_error, "metadata_commit_failed");
        }
        ESP_LOGI(kTag, "transcript_finalized id=%s source=realtime_final drops=%lu synced=%d",
                 current.id, (unsigned long)current.text_drops, ok);
        Publish();
        LoadPage(0);
    }
    void DrainFinished(uint32_t old) {
        DrainAudio(old);
        // The worker is the sole consumer; retain the old identity only locally.
        while (true) {
            {
                std::lock_guard<std::mutex> lock(queue_mutex);
                if (!count)
                    break;
                event = queue[head];
                head = (head + 1) % kTextSlots;
                --count;
            }
            Consume(event, old);
        }
    }
    void Observe() {
        phone_status_t p{};
        int64_t age = 0;
        uint32_t duration = 0;
        const bool fresh = gateway_manager_get_phone_status(&p, &age, &duration);
        const auto now = esp_timer_get_time();
        if (fresh) {
            fresh_us = now;
            if (p.phase == PHONE_INCOMING || p.phase == PHONE_OUTGOING || p.phase == PHONE_ACTIVE) {
                post_cancel = true;
                ClosePlayback();
            }
            if (active && (p.call_id != call_id || p.phase == PHONE_ENDED || p.phase == PHONE_IDLE))
                Finish(p.call_id == call_id ? duration : current.duration_ms, false);
            if (!active && p.phase == PHONE_ACTIVE)
                Begin(p, duration);
        } else if (active) {
            if (!state_interrupted) {
                state_interrupted = true;
                ESP_LOGI(kTag, "control_interrupted id=%s call_id=%lu grace_ms=%lu", current.id,
                         (unsigned long)call_id, (unsigned long)(kRecordStateGraceUs / 1000));
            }
            if (now - fresh_us > kRecordStateGraceUs)
                Finish((now - began_us) / 1000, true);
        }
        if (active && now - sync_us >= 2000000) {
            sync_us = now;
            Flush();
        }
    }
    void Postprocess() {
        if (!active && texts) {
            if (esp_timer_get_time() < text_deadline_us)
                return;
            FinalizeTexts();
        }
        // Defer SD scans, metadata commits and new cloud work until replay ends.
        if (playback_files[0] || playback_files[1])
            return;
        CallRecordCloudResult result;
        char id[18]{};
        bool ready = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (post_ready) {
                post_ready = false;
                ready = true;
                result = std::move(post_result);
                Copy(id, post_id);
            }
        }
        if (ready) {
            CallRecordInfo record;
            if (ReadInfo(Path(id, "meta.json"), record)) {
                Copy(record.summary_state, result.summary_complete ? "complete"
                                           : result.canceled       ? "pending"
                                           : result.empty          ? "empty"
                                                                   : "failed");
                if (result.summary_complete) {
                    Copy(record.summary, result.summary.c_str());
                    Copy(record.summary_model, kCallSummaryModel);
                }
                if (!result.error.empty() && !result.canceled && !record.error[0])
                    Copy(record.error, result.error.c_str());
                const bool committed = WriteJson(Path(id, "meta.json"), InfoJson(record));
                if (!committed)
                    ESP_LOGE(kTag, "postprocess metadata_commit_failed id=%s", id);
                uint32_t offset, transcript_offset;
                bool showing;
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    view.updated_record = committed ? record : CallRecordInfo{};
                    if (!committed)
                        Copy(view.storage_error, "metadata_commit_failed");
                    offset = view.offset;
                    transcript_offset = view.transcript_offset;
                    showing = !strcmp(view.detail.id, id);
                }
                LoadPage(offset);
                if (showing)
                    LoadDetail(id, transcript_offset);
                ESP_LOGI(kTag, "postprocess id=%s transcript=%s summary=%s error=%s", id,
                         record.transcription_state, record.summary_state, result.error.c_str());
            }
            if (result.canceled)
                post_scan_offset = 0;
            post_running = false;
        }
        if (post_running || active || texts || !mounted)
            return;
        phone_status_t p{};
        int64_t age;
        uint32_t duration;
        if (!gateway_manager_get_phone_status(&p, &age, &duration) ||
            (p.phase != PHONE_IDLE && p.phase != PHONE_ENDED) ||
            Application::GetInstance().GetDeviceState() != kDeviceStateIdle)
            return;
        if (post_scan_offset >= total)
            return;
        CallRecordInfo record;
        if (!Indexed(post_scan_offset++, record) || strcmp(record.summary_state, "pending"))
            return;
        AliyunRealtimeConfig config;
        {
            std::lock_guard<std::mutex> lock(mutex);
            config = cloud_config;
            Copy(post_id, record.id);
        }
        post_cancel = false;
        post_running = true;
        const auto directory = base + "/" + record.id;
        if (!StartBackgroundWork("call_cloud", 28672, 1, [this, directory, config] {
                auto result = SummarizeCallTranscript(directory, config,
                                                      [this] { return post_cancel.load(); });
                std::lock_guard<std::mutex> lock(mutex);
                post_result = std::move(result);
                post_ready = true;
            })) {
            post_running = false;
            Copy(record.summary_state, "failed");
            Copy(record.error, "postprocess_worker_memory");
            WriteJson(Path(record.id, "meta.json"), InfoJson(record));
        }
    }
    void ClosePlayback() {
        const auto generation = ++playback_generation;
        playback_progress_id = 0;
        playback_seek = -1;
        bool had = false;
        for (auto& file : playback_files)
            if (file) {
                fclose(file);
                file = nullptr;
                had = true;
            }
        playback_stop = false;
        playback_pause = false;
        playback_id[0] = 0;
        if (had)
            Application::GetInstance().Schedule([this, generation] {
                phone_status_t phone{};
                int64_t age;
                uint32_t duration;
                const bool calling = gateway_manager_get_phone_status(&phone, &age, &duration) &&
                                     (phone.phase == PHONE_INCOMING ||
                                      phone.phase == PHONE_OUTGOING || phone.phase == PHONE_ACTIVE);
                if (generation != playback_generation || calling ||
                    Application::GetInstance().GetDeviceState() != kDeviceStateIdle)
                    return;
                auto& audio = Application::GetInstance().GetAudioService();
                audio.ResetDecoder();
                audio.EnableWakeWordDetection(true);
            });
        std::lock_guard<std::mutex> lock(mutex);
        if (view.playback != CallPlaybackState::Failed)
            view.playback = CallPlaybackState::Stopped;
    }
    void OpenPlayback(const char* id) {
        uint32_t initial_ms = 0;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!strcmp(view.detail.id, id) && view.playback_ms < view.playback_duration_ms)
                initial_ms = view.playback_ms;
        }
        ClosePlayback();
        phone_status_t phone{};
        int64_t age;
        uint32_t duration;
        if (Application::GetInstance().GetDeviceState() != kDeviceStateIdle ||
            (gateway_manager_get_phone_status(&phone, &age, &duration) &&
             (phone.phase == PHONE_INCOMING || phone.phase == PHONE_OUTGOING ||
              phone.phase == PHONE_ACTIVE)))
            return;
        CallRecordInfo info;
        bool ok = !active && call_record::ValidId(id) && ReadInfo(Path(id, "meta.json"), info) &&
                  info.audio_available;
        uint64_t samples = 0;
        for (unsigned t = 0; t < 2 && ok; ++t) {
            playback_files[t] = fopen(Path(id, t ? "assistant.wav" : "caller.wav").c_str(), "rb");
            if (playback_files[t])
                setvbuf(playback_files[t], playback_buffers[t], _IOFBF,
                        sizeof(playback_buffers[t]));
            uint8_t header[44];
            struct stat st{};
            FILE* f = playback_files[t];
            ok = f && fstat(fileno(f), &st) == 0 && fread(header, 1, 44, f) == 44 &&
                 call_record::ValidWav(header, st.st_size);
            if (ok)
                samples = std::max<uint64_t>(samples, call_record::Get32(header + 40) / 2);
        }
        if (!ok) {
            ClosePlayback();
            std::lock_guard<std::mutex> lock(mutex);
            view.playback = CallPlaybackState::Failed;
            Copy(view.detail.error, "audio_missing_or_read_failed");
            ++view.revision;
            return;
        }
        playback_samples = samples;
        Copy(playback_id, id);
        playback_paused = false;
        playback_max_gap_ms = playback_stalls = 0;
        playback_read_max_ms = 0;
        post_cancel = true;
        ESP_LOGI(kTag, "playback_start id=%s rate=16000 samples=%llu", id,
                 (unsigned long long)samples);
        if (!ResetPlayback(initial_ms))
            return;
        std::lock_guard<std::mutex> lock(mutex);
        view.playback = CallPlaybackState::Playing;
        view.playback_duration_ms = samples / 16;
        ++view.revision;
    }
    bool ResetPlayback(uint32_t ms) {
        playback_position = std::min<uint64_t>(uint64_t(ms) * 16, playback_samples);
        for (auto* f : playback_files)
            if (fseek(f, 44 + playback_position * 2, SEEK_SET)) {
                ClosePlayback();
                std::lock_guard<std::mutex> lock(mutex);
                view.playback = CallPlaybackState::Failed;
                Copy(view.detail.error, "audio_seek_failed");
                return false;
            }
        const uint32_t generation = ++playback_generation;
        playback_progress_id = 0x80000000U | (generation & 0x7fffffffU);
        playback_output_ms = playback_position / 16;
        playback_last_output_us = 0;
        playback_wait_reset = true;
        playback_ready = 0;
        Application::GetInstance().Schedule([this, generation] {
            if (playback_generation != generation)
                return;
            auto& audio = Application::GetInstance().GetAudioService();
            audio.EnableWakeWordDetection(false);
            audio.ResetDecoder();
            playback_ready = generation;
        });
        std::lock_guard<std::mutex> lock(mutex);
        view.playback_ms = playback_output_ms;
        return true;
    }
    void Playback() {
        if (playback_stop.exchange(false))
            ClosePlayback();
        if (!playback_files[0] || !playback_files[1])
            return;
        const int64_t seek = playback_seek.exchange(-1);
        if (seek >= 0) {
            if (!ResetPlayback(seek))
                return;
            ESP_LOGI(kTag, "playback_seek id=%s position_ms=%lu", playback_id,
                     (unsigned long)playback_output_ms.load());
        }
        if (playback_pause != playback_paused) {
            playback_paused = playback_pause;
            // Discard read-ahead on pause and resume at the submitted output
            // position, not the file cursor which may be a second ahead.
            if (playback_paused && !ResetPlayback(playback_output_ms))
                return;
            playback_last_output_us = 0;
        }
        {
            std::lock_guard<std::mutex> lock(mutex);
            view.playback = playback_pause ? CallPlaybackState::Paused : CallPlaybackState::Playing;
            view.playback_ms = playback_output_ms;
            view.playback_max_gap_ms = playback_max_gap_ms;
            view.playback_stalls = playback_stalls;
            view.playback_read_max_ms = playback_read_max_ms;
        }
        auto& audio = Application::GetInstance().GetAudioService();
        if (playback_wait_reset) {
            if (playback_ready != playback_generation || !audio.IsPlaybackIdle())
                return;
            playback_wait_reset = false;
        }
        if (playback_pause)
            return;
        if (playback_position >= playback_samples) {
            if (audio.IsPlaybackIdle()) {
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    view.playback_ms = playback_samples / 16;
                }
                ESP_LOGI(kTag, "playback_end id=%s max_gap_ms=%lu stalls=%lu read_max_ms=%lu",
                         playback_id, (unsigned long)playback_max_gap_ms.load(),
                         (unsigned long)playback_stalls.load(),
                         (unsigned long)playback_read_max_ms);
                ClosePlayback();
            }
            return;
        }
        // Keep at most one second queued. Output consumption is the clock;
        // delayed storage iterations refill in a bounded burst instead of
        // permanently slowing playback to one frame per iteration.
        for (unsigned frame = 0;
             frame < 50 && playback_position < playback_samples &&
             playback_position < uint64_t(playback_output_ms.load() + 1000) * 16;
             ++frame) {
            if (playback_stop || playback_pause || playback_seek >= 0)
                break;
            const auto read_begin = esp_timer_get_time();
            int16_t a[320]{}, b[320]{};
            const size_t n = std::min<uint64_t>(320, playback_samples - playback_position);
            bool ok = true;
            for (unsigned t = 0; t < 2; ++t) {
                const size_t got = fread(t ? b : a, 2, n, playback_files[t]);
                ok &= got == n;
            }
            if (!ok) {
                ClosePlayback();
                std::lock_guard<std::mutex> lock(mutex);
                view.playback = CallPlaybackState::Failed;
                Copy(view.detail.error, "audio_read_failed");
                return;
            }
            auto packet = std::make_unique<AudioStreamPacket>();
            packet->pcm = true;
            packet->sample_rate = 16000;
            packet->frame_duration = 20;
            packet->playback_id = playback_progress_id;
            packet->media_position_ms = playback_position / 16;
            packet->payload.resize(n * 2);
            auto* out = reinterpret_cast<int16_t*>(packet->payload.data());
            for (size_t i = 0; i < n; ++i)
                out[i] = call_record::Mix(a[i], b[i]);
            playback_read_max_ms = std::max<uint32_t>(playback_read_max_ms,
                                                      (esp_timer_get_time() - read_begin) / 1000);
            if (!audio.PushPacketToDecodeQueue(std::move(packet))) {
                for (auto* f : playback_files)
                    fseek(f, -long(n * 2), SEEK_CUR);
                return;
            }
            playback_position += n;
        }
    }
    void Run() {
        Mount();
        while (true) {
            Observe();
            Drain();
            Request r;
            char id[18];
            uint32_t offset;
            {
                std::lock_guard<std::mutex> lock(mutex);
                r = request;
                request = Request::None;
                Copy(id, requested_id);
                offset = requested_offset;
            }
            if (r == Request::Page)
                LoadPage(offset);
            else if (r == Request::Detail)
                LoadDetail(id, offset);
            else if (r == Request::Play)
                OpenPlayback(id);
            else if (r == Request::Remount)
                Mount();
            else if (r == Request::Delete)
                DeleteRecord(id);
            if (!mounted && next_mount_retry_us && esp_timer_get_time() >= next_mount_retry_us &&
                !active && !post_running && !texts && !playback_files[0] && !playback_files[1]) {
                ESP_LOGW(kTag, "retrying SD mount after transient failure");
                next_mount_retry_us = 0;
                Mount();
            }
            Playback();
            // Playback deadlines take precedence over idle maintenance. During a
            // call Flush performs the same check every two seconds.
            if (!active && !playback_files[0] && !playback_files[1] && mounted &&
                esp_timer_get_time() - space_check_us >= 2000000) {
                EnsureSpace();
                Publish();
            }
            Postprocess();
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }
};
#endif

CallRecords& CallRecords::Instance() {
    static CallRecords instance;
    return instance;
}
void CallRecords::Start() {
#if CONFIG_PHONE_RECORDS
    if (impl_)
        return;
    void* memory = heap_caps_calloc(1, sizeof(Impl), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!memory) {
        call_record::AllocationFailure("store", sizeof(Impl), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        return;
    }
    impl_ = new (memory) Impl;
    impl_->queue = static_cast<Impl::Event*>(
        heap_caps_calloc(kTextSlots, sizeof(Impl::Event), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!impl_->queue || !StartBackgroundWork("call_sd", 24576, 2, [this] { impl_->Run(); })) {
        Copy(impl_->view.storage_error, "storage_worker_memory");
        ESP_LOGE(kTag, "worker unavailable queue_bytes=%u",
                 unsigned(kTextSlots * sizeof(Impl::Event)));
        if (!impl_->queue)
            call_record::AllocationFailure("record_queue", kTextSlots * sizeof(Impl::Event),
                                           MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
#endif
}
void CallRecords::ConfigureCloud(const AliyunRealtimeConfig& config) {
#if CONFIG_PHONE_RECORDS
    if (impl_) {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->cloud_config = config;
    }
#endif
}
void CallRecords::Capture(bool outgoing, const int16_t* samples, size_t count, unsigned rate,
                          uint32_t sequence, uint32_t generation) {
#if CONFIG_PHONE_RECORDS
    auto* p = impl_;
    if (!p || !samples || !count || (rate != 8000 && rate != 16000))
        return;
    const auto token = p->token.load();
    if (!token)
        return;
    const size_t n = count * 16000 / rate;
    if (n > 320)
        return;
    const uint32_t head = p->pcm_head.load(std::memory_order_relaxed);
    const auto depth = head - p->pcm_tail.load(std::memory_order_acquire);
    if (depth >= kPcmSlots) {
        ++p->dropped;
        return;
    }
    auto& e = p->pcm_queue[head % kPcmSlots];
    e.token = token;
    e.ms = std::max<int64_t>(0, (esp_timer_get_time() - p->began_us) / 1000);
    e.type = outgoing ? 1 : 0;
    e.position = generation ? p->media_clock[e.type].Position(token, generation, sequence, e.ms)
                            : UINT64_MAX;
    e.samples = n;
    for (size_t i = 0; i < n; ++i)
        e.pcm[i] = samples[i * rate / 16000];
    if (token == p->token.load()) {
        p->pcm_head.store(head + 1, std::memory_order_release);
        // The PCM producer is unique; only the worker resets this between calls.
        if (depth + 1 > p->queue_peak.load(std::memory_order_relaxed))
            p->queue_peak.store(depth + 1, std::memory_order_relaxed);
    }
#endif
}
void CallRecords::Transcript(bool user, const char* text, bool final, uint32_t expected_call_id) {
#if CONFIG_PHONE_RECORDS
    auto* p = impl_;
    if (!p || !text || !*text)
        return;
    std::lock_guard<std::mutex> lock(p->queue_mutex);
    const auto now = esp_timer_get_time();
    if (!p->text_token || (expected_call_id && p->text_call_id != expected_call_id) ||
        (p->text_deadline_us && now >= p->text_deadline_us))
        return;
    if (p->count >= kTextSlots || strlen(text) >= sizeof(Impl::Event::text)) {
        ++p->text_drops;
        return;
    }
    auto& e = p->queue[(p->head + p->count++) % kTextSlots];
    e.token = p->text_token;
    e.ms = std::max<int64_t>(0, (now - p->text_began_us) / 1000);
    e.type = final ? (user ? 2 : 3) : (user ? 4 : 5);
    Copy(e.text, text);
#endif
}
void CallRecords::Snapshot(CallRecordView& view) {
#if CONFIG_PHONE_RECORDS
    if (impl_) {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        view = impl_->view;
        return;
    }
#endif
    view = {};
}
void CallRecords::RequestPage(uint32_t offset) {
#if CONFIG_PHONE_RECORDS
    if (impl_) {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->request = Impl::Request::Page;
        impl_->requested_offset = offset;
        impl_->view.loading = true;
    }
#endif
}
void CallRecords::RequestDetail(const char* id, uint32_t offset) {
#if CONFIG_PHONE_RECORDS
    if (impl_ && call_record::ValidId(id)) {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->request = Impl::Request::Detail;
        Copy(impl_->requested_id, id);
        impl_->requested_offset = offset;
        if (strcmp(impl_->view.detail.id, id)) {
            impl_->playback_stop = true;
            impl_->view.detail = {};
            impl_->view.transcript[0] = 0;
            impl_->view.playback_ms = 0;
            impl_->view.playback_duration_ms = 0;
        }
        impl_->view.loading = true;
    }
#endif
}
void CallRecords::Play(const char* id) {
#if CONFIG_PHONE_RECORDS
    if (impl_ && call_record::ValidId(id)) {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->request = Impl::Request::Play;
        Copy(impl_->requested_id, id);
    }
#endif
}
void CallRecords::Pause() {
#if CONFIG_PHONE_RECORDS
    if (impl_) {
        impl_->playback_pause = !impl_->playback_pause.load();
    }
#endif
}
void CallRecords::Seek(uint32_t ms) {
#if CONFIG_PHONE_RECORDS
    if (impl_) {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        ms = std::min(ms, impl_->view.playback_duration_ms);
        if (impl_->view.playback == CallPlaybackState::Playing ||
            impl_->view.playback == CallPlaybackState::Paused)
            impl_->playback_seek = ms;
        else
            impl_->view.playback_ms = ms;
    }
#endif
}
bool CallRecords::OnPlaybackProgress(uint32_t id, uint32_t ms) {
    if (!(id & 0x80000000U))
        return false;
#if CONFIG_PHONE_RECORDS
    auto* p = impl_;
    if (p && id == p->playback_progress_id.load()) {
        const auto now = esp_timer_get_time();
        const auto previous = p->playback_last_output_us.exchange(now);
        if (previous) {
            const uint32_t gap = std::max<int64_t>(0, now - previous) / 1000;
            p->playback_max_gap_ms = std::max(p->playback_max_gap_ms.load(), gap);
            if (gap > 60)
                ++p->playback_stalls;
        }
        p->playback_output_ms = ms;
    }
#endif
    return true;
}
void CallRecords::StopPlayback() {
#if CONFIG_PHONE_RECORDS
    if (impl_)
        impl_->playback_stop = true;
#endif
}
void CallRecords::Remount() {
#if CONFIG_PHONE_RECORDS
    if (impl_) {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->request = Impl::Request::Remount;
    }
#endif
}
bool CallRecords::Command(const char* line) {
#if CONFIG_PHONE_RECORDS
    if (!strncmp(line, "records delete ", 15)) {
        const char* id = line + 15;
        if (!impl_ || !call_record::ValidId(id)) {
            puts("RECORDS_DELETE success=0 error=invalid_id");
            return true;
        }
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (!impl_->cloud_config.debug_enabled || impl_->request != Impl::Request::None) {
            puts("RECORDS_DELETE success=0 error=debug_disabled_or_busy");
            return true;
        }
        impl_->request = Impl::Request::Delete;
        Copy(impl_->requested_id, id);
        puts("RECORDS_DELETE queued=1");
        return true;
    }
    if (!strcmp(line, "records status") || !strcmp(line, "records list")) {
        if (!impl_)
            return true;
        auto* state = static_cast<CallRecordView*>(
            heap_caps_malloc(sizeof(CallRecordView), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!state) {
            call_record::AllocationFailure("record_status", sizeof(CallRecordView),
                                           MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            return true;
        }
        Snapshot(*state);
        auto* j = cJSON_CreateObject();
        cJSON_AddBoolToObject(j, "mounted", state->mounted);
        cJSON_AddNumberToObject(j, "total", state->total);
        cJSON_AddNumberToObject(j, "free_bytes", double(state->free_bytes));
        cJSON_AddNumberToObject(j, "total_bytes", double(state->total_bytes));
        cJSON_AddStringToObject(j, "error", state->storage_error);
        cJSON_AddBoolToObject(j, "circular_enabled", state->circular_enabled);
        cJSON_AddNumberToObject(j, "index_generation", state->index_generation);
        cJSON_AddNumberToObject(j, "recycled_records", state->recycled_records);
        cJSON_AddNumberToObject(j, "recycle_max_ms", state->recycle_max_ms);
        cJSON_AddStringToObject(j, "last_recycled_id", state->last_recycled_id);
        cJSON_AddStringToObject(j, "recycle_error", state->recycle_error);
        cJSON_AddNumberToObject(j, "recycle_low_bytes", double(kRecycleLowBytes));
        cJSON_AddNumberToObject(j, "recycle_target_bytes", double(kRecycleTargetBytes));
        cJSON_AddStringToObject(j, "save", SaveName(state->save));
        cJSON_AddNumberToObject(j, "playback", unsigned(state->playback));
        cJSON_AddNumberToObject(j, "position_ms", state->playback_ms);
        cJSON_AddNumberToObject(j, "playback_duration_ms", state->playback_duration_ms);
        cJSON_AddNumberToObject(j, "playback_max_gap_ms", state->playback_max_gap_ms);
        cJSON_AddNumberToObject(j, "playback_stalls", state->playback_stalls);
        cJSON_AddNumberToObject(j, "playback_read_max_ms", state->playback_read_max_ms);
        cJSON_AddBoolToObject(j, "loading", state->loading);
        cJSON_AddNumberToObject(j, "offset", state->offset);
        cJSON_AddNumberToObject(j, "transcript_offset", state->transcript_offset);
        cJSON_AddNumberToObject(j, "transcript_next", state->transcript_next);
        cJSON_AddNumberToObject(j, "transcript_previous", state->transcript_previous);
        cJSON_AddBoolToObject(j, "transcript_more", state->transcript_more);
        if (state->detail.id[0])
            cJSON_AddItemToObject(j, "detail", InfoJson(state->detail));
        auto* rows = cJSON_AddArrayToObject(j, "records");
        for (unsigned i = 0; i < state->count; ++i)
            cJSON_AddItemToArray(rows, InfoJson(state->rows[i]));
        char* text = cJSON_PrintUnformatted(j);
        if (text) {
            printf("RECORDS %s\n", text);
            cJSON_free(text);
        }
        cJSON_Delete(j);
        heap_caps_free(state);
        return true;
    }
    if (!strcmp(line, "records remount")) {
        Remount();
        return true;
    }
    if (!strcmp(line, "records stop")) {
        StopPlayback();
        return true;
    }
#endif
    return false;
}
bool CallRecords::ReadFile(const char* id, const char* name, uint64_t offset, void* buffer,
                           size_t capacity, size_t& bytes, uint64_t& total) {
    bytes = 0;
    total = 0;
#if CONFIG_PHONE_RECORDS
    if (!impl_ || !call_record::ValidId(id) || !name || !buffer || capacity > 8192)
        return false;
    const char* allowed[] = {"meta.json", "caller.wav", "assistant.wav", "transcript.jsonl",
                             "live-transcript.jsonl"};
    bool match = false;
    for (const char* n : allowed)
        match |= !strcmp(n, name);
    if (!match)
        return false;
    // Export chunks and rename/unlink cannot race. The media producer never
    // acquires this mutex; a busy export defers automatic cleanup.
    std::lock_guard<std::mutex> files(impl_->file_mutex);
    CallRecordInfo r;
    if (!ReadInfo(impl_->Path(id, "meta.json"), r) || r.save == CallSaveState::Recording ||
        r.save == CallSaveState::Saving)
        return false;
    FILE* f = fopen(impl_->Path(id, name).c_str(), "rb");
    struct stat st{};
    if (!f)
        return false;
    bool ok = fstat(fileno(f), &st) == 0 && st.st_size >= 0 && offset <= uint64_t(st.st_size) &&
              offset <= LONG_MAX && fseek(f, offset, SEEK_SET) == 0;
    if (ok) {
        total = st.st_size;
        bytes = fread(buffer, 1, std::min<uint64_t>(capacity, total - offset), f);
        ok &= !ferror(f);
    }
    fclose(f);
    return ok;
#else
    return false;
#endif
}
