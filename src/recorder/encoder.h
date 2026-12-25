#pragma once
#include "common/config.h"
#include "common/ipc_ring.h"
#include "depth_zstd_writer.h"
#include <cstdint>
#include <fstream>
#include <limits>
#include <string>
#include <windows.h>

namespace dr {

struct EncoderSettings {
    std::wstring output_dir = L".";
    DepthMode depth_mode = DepthMode::Rgb24Lossless;
    bool depth_enabled = true;
    uint32_t fps = 60;
    uint32_t h264_quality = 85; // 1..100
    bool color_is_rgba = false;
    bool software_only = false;
    std::wstring extra_ffmpeg_flags;
    bool ml_capture = false;
    std::string backend_name;
    std::string game_exe;
};

class VideoEncoder {
public:
    ~VideoEncoder() { stop(false); }

    static std::wstring find_ffmpeg();

    bool prepare(uint32_t width, uint32_t height, const EncoderSettings& settings);
    bool start(uint32_t width, uint32_t height, const EncoderSettings& settings);
    bool write_frame(const uint8_t* color_bgra, uint32_t color_bytes,
                     const uint8_t* depth_data, uint32_t depth_bytes);
    bool write_frame_with_meta(const FrameHeader& hdr, const uint8_t* color_bgra,
                               const uint8_t* depth_data, uint32_t dropped_since_prev);
    bool stop(bool complete = true, const std::wstring& reason = {});

    bool is_running() const { return running_; }
    uint64_t frames_written() const { return frames_written_; }
    const std::wstring& last_folder() const { return last_folder_; }
    const std::wstring& error() const { return error_; }
    const std::string& prepared_codec() const { return prepared_codec_; }
    const std::wstring& last_color_path() const { return color_path_; }
    const std::wstring& last_depth_path() const { return depth_path_; }
    const std::wstring& last_meta_path() const { return meta_path_; }
    const std::wstring& last_frames_jsonl_path() const { return frames_jsonl_path_; }

private:
    struct PipeProcess {
        HANDLE write_pipe = nullptr;
        HANDLE write_event = nullptr;
        HANDLE process = nullptr;
        HANDLE stderr_file = nullptr;
    };

    static bool spawn_pipe(const std::wstring& cmdline, PipeProcess& out, DWORD pipe_buffer_bytes = 256 * 1024);
    static bool finish_process(PipeProcess& p, DWORD timeout, std::wstring& error);
    bool write_pipes(const uint8_t* color, uint32_t color_bytes,
                     const uint8_t* depth, uint32_t depth_bytes);

    struct EncoderKey {
        std::wstring ffmpeg;
        uint32_t width, height, fps, quality;
        bool depth_enabled;
        DepthMode depth_mode;
        bool rgba, software_only, ml_capture;
        std::wstring extra_flags;

        bool operator==(const EncoderKey&) const = default;
    };
    EncoderKey prepared_key_{};
    std::string prepared_codec_;
    PipeProcess color_proc_;
    PipeProcess depth_proc_;
    ZstdDepthWriter zstd_depth_;
    std::ofstream frames_jsonl_;
    EncoderSettings active_settings_{};
    uint32_t active_width_ = 0;
    uint32_t active_height_ = 0;
    uint32_t meta_depth_src_w_ = 0;
    uint32_t meta_depth_src_h_ = 0;
    uint32_t meta_depth_src_fmt_ = 0;
    float meta_observed_clear_depth_ = std::numeric_limits<float>::quiet_NaN();
    int64_t prev_frame_qpc_ = 0;
    uint64_t total_dropped_since_start_ = 0;
    std::wstring staging_folder_;
    std::wstring final_folder_;
    std::wstring last_folder_;
    std::wstring error_;
    std::wstring color_path_;
    std::wstring depth_path_;
    std::wstring meta_path_;
    std::wstring frames_jsonl_path_;
    uint32_t color_frame_bytes_ = 0;
    uint32_t depth_frame_bytes_ = 0;
    bool has_depth_ = false;
    bool use_zstd_depth_ = false;
    bool write_sidecar_ = false;
    bool running_ = false;
    uint64_t frames_written_ = 0;
};

} // namespace dr

