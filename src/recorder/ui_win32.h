#pragma once
#include "common/config.h"
#include "common/ipc_ring.h"
#include "encoder.h"
#include "logger.h"
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <utility>
#include <vector>
#include <windows.h>

namespace dr {

enum class RecordingStatus { Idle, Starting, Recording, Saving, Saved, Failed };

struct RecordingControl {
    std::mutex mutex;
    RecordingStatus status = RecordingStatus::Idle;
    EncoderSettings settings;
    bool drop_dead_frames = false;
    LONG generation = 0;
    HWND window = nullptr;
    int64_t start_requested = 0;
    int64_t stop_requested = 0;
    std::wstring message;
    std::wstring folder;
    FrameHeader preview_profile{};
};

struct AutoPackState {
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<std::pair<std::wstring, bool>> queue; // (clip_folder, delete_raw_on_success)
    bool stop = false;
    bool cancel_requested = false;
    bool packing = false;
    bool paused_for_recording = false;
    int progress_pct = 0; // 0..100
    std::wstring status_text = L"Idle";
    HANDLE active_process = nullptr;
    HANDLE active_job = nullptr;
    HANDLE resume_event = nullptr; // manual-reset event: signaled = run, reset = pause while recording
    std::wstring resume_event_name;

    ~AutoPackState() {
        if (resume_event) CloseHandle(resume_event);
    }
};

struct RecorderAppState {
    SharedConfigView config_view;
    IpcRing ring;
    VideoEncoder encoder;
    RecorderLog log;
    std::wstring output_dir = L".\\recordings";
    std::wstring shards_dir = L".\\shards";
    std::wstring hook_dll_path;
    std::wstring extra_ffmpeg_flags;
    uint32_t recording_fps = 60;
    bool drop_dead_frames = false;
    bool ml_capture = false;
    bool dev_mode = false;
    bool auto_pack_ml = false;
    bool auto_delete_raw_clip = false;
    bool prefer_ml_nvenc = false;
    bool auto_config_all_passes = false;
    std::string game_name_override;
    std::atomic<uint32_t> h264_quality{85};
    UINT hotkey_record_vk = VK_F9;
    UINT hotkey_record_mod = 0;
    std::atomic<bool> running{true};
    RecordingControl recording;
    AutoPackState autopack;
    std::atomic<LONG> ready_generation{-1};
    std::atomic<LONG> encoder_ready_generation{-1};
    std::atomic<LONG> encoder_failed_generation{-1};
    std::atomic<int64_t> ready_qpc{0};
    std::atomic<uint64_t> received_pairs{0};
    std::atomic<uint64_t> inbox_full_pairs{0};
    std::atomic<uint64_t> written_pairs{0};
    std::atomic<uint64_t> unique_written_pairs{0};
    std::atomic<int64_t> clip_started_qpc{0};
    std::atomic<int64_t> encoder_write_qpc{0};
    std::atomic<LONG> present_fps_x10{0};
    std::atomic<bool> show_preview{true};
    bool discard_output = false;
    bool software_encoder = false;

    std::mutex preview_mutex;
    std::vector<uint8_t> preview_bgra;
    uint32_t preview_w = 0;
    uint32_t preview_h = 0;
    uint32_t preview_source_w = 0;
    uint32_t preview_source_h = 0;
    std::vector<float> preview_raw_depth;
    uint32_t preview_raw_w = 0;
    uint32_t preview_raw_h = 0;
    bool preview_raw_is_linearized = false;
    float preview_clear_depth = 0.0f;
    bool preview_has_clear_depth = false;
    LONG preview_generation = -1;
    uint64_t preview_seq = 0;
};

bool start_recording(RecorderAppState& app, bool require_ready = true);
void stop_recording(RecorderAppState& app);
void cancel_autopack(RecorderAppState& app);

int run_win32_ui(HINSTANCE hInstance, RecorderAppState& app);

} // namespace dr

