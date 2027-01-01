#pragma once
#include "common/config.h"
#include "common/ipc_ring.h"
#include "depth_zstd_writer.h"
#include <algorithm>
#include <cstdint>
#include <fstream>
#include <immintrin.h>
#include <limits>
#include <memory>
#include <string>
#include <vector>
#include <windows.h>

namespace dr {

// Fast AVX2 (with scalar tail) RGBA8/BGRA8 -> planar full-range BT.709 YUV 4:4:4 (yuv444p).
// Coefficients in Q14 (scale=16384): Y sums to 16384, U/V sum to 0 so neutral grays map bit-exact (U=V=128).
inline void convert_rgbx_to_yuv444p_bt709_full(const uint8_t* src, uint8_t* dst,
                                               uint32_t width, uint32_t height, bool is_rgba) {
    const size_t pixels = static_cast<size_t>(width) * height;
    if (!src || !dst || pixels == 0) return;
    uint8_t* dst_y = dst;
    uint8_t* dst_u = dst + pixels;
    uint8_t* dst_v = dst + pixels * 2;
    size_t i = 0;
#ifdef __AVX2__
    const __m256i shuf_rg = is_rgba
        ? _mm256_setr_epi8(0,-1, 1,-1,  4,-1, 5,-1,  8,-1, 9,-1, 12,-1,13,-1,
                           0,-1, 1,-1,  4,-1, 5,-1,  8,-1, 9,-1, 12,-1,13,-1)
        : _mm256_setr_epi8(2,-1, 1,-1,  6,-1, 5,-1, 10,-1, 9,-1, 14,-1,13,-1,
                           2,-1, 1,-1,  6,-1, 5,-1, 10,-1, 9,-1, 14,-1,13,-1);
    const __m256i shuf_b = is_rgba
        ? _mm256_setr_epi8(2,-1,-1,-1,  6,-1,-1,-1, 10,-1,-1,-1, 14,-1,-1,-1,
                           2,-1,-1,-1,  6,-1,-1,-1, 10,-1,-1,-1, 14,-1,-1,-1)
        : _mm256_setr_epi8(0,-1,-1,-1,  4,-1,-1,-1,  8,-1,-1,-1, 12,-1,-1,-1,
                           0,-1,-1,-1,  4,-1,-1,-1,  8,-1,-1,-1, 12,-1,-1,-1);
    auto pair16 = [](int16_t lo, int16_t hi) {
        return _mm256_set1_epi32(static_cast<int32_t>(static_cast<uint16_t>(lo)) |
                                 (static_cast<int32_t>(static_cast<uint16_t>(hi)) << 16));
    };
    const __m256i c_y_rg = pair16( 3483, 11718), c_y_b = pair16( 1183, 0);
    const __m256i c_u_rg = pair16(-1877, -6315), c_u_b = pair16( 8192, 0);
    const __m256i c_v_rg = pair16( 8192, -7441), c_v_b = pair16( -751, 0);
    const __m256i bias_y  = _mm256_set1_epi32(8192);
    const __m256i bias_uv = _mm256_set1_epi32((128 << 14) + 8192);

    auto pack16 = [](__m256i a, __m256i b) -> __m128i {
        const __m256i p = _mm256_permute4x64_epi64(_mm256_packs_epi32(a, b), 0xD8);
        return _mm_packus_epi16(_mm256_castsi256_si128(p), _mm256_extracti128_si256(p, 1));
    };

    for (; i + 16 <= pixels; i += 16) {
        const __m256i px0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + i * 4));
        const __m256i px1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + (i + 8) * 4));
        const __m256i rg0 = _mm256_shuffle_epi8(px0, shuf_rg), b0 = _mm256_shuffle_epi8(px0, shuf_b);
        const __m256i rg1 = _mm256_shuffle_epi8(px1, shuf_rg), b1 = _mm256_shuffle_epi8(px1, shuf_b);

        const __m256i y0 = _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(_mm256_madd_epi16(rg0, c_y_rg), _mm256_madd_epi16(b0, c_y_b)), bias_y), 14);
        const __m256i y1 = _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(_mm256_madd_epi16(rg1, c_y_rg), _mm256_madd_epi16(b1, c_y_b)), bias_y), 14);
        const __m256i u0 = _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(_mm256_madd_epi16(rg0, c_u_rg), _mm256_madd_epi16(b0, c_u_b)), bias_uv), 14);
        const __m256i u1 = _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(_mm256_madd_epi16(rg1, c_u_rg), _mm256_madd_epi16(b1, c_u_b)), bias_uv), 14);
        const __m256i v0 = _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(_mm256_madd_epi16(rg0, c_v_rg), _mm256_madd_epi16(b0, c_v_b)), bias_uv), 14);
        const __m256i v1 = _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(_mm256_madd_epi16(rg1, c_v_rg), _mm256_madd_epi16(b1, c_v_b)), bias_uv), 14);

        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst_y + i), pack16(y0, y1));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst_u + i), pack16(u0, u1));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst_v + i), pack16(v0, v1));
    }
#endif
    for (; i < pixels; ++i) {
        const int32_t r = src[i * 4 + (is_rgba ? 0 : 2)];
        const int32_t g = src[i * 4 + 1];
        const int32_t b = src[i * 4 + (is_rgba ? 2 : 0)];
        dst_y[i] = static_cast<uint8_t>(std::clamp(( 3483 * r + 11718 * g + 1183 * b + 8192) >> 14, 0, 255));
        dst_u[i] = static_cast<uint8_t>(std::clamp((-1877 * r -  6315 * g + 8192 * b + (128 << 14) + 8192) >> 14, 0, 255));
        dst_v[i] = static_cast<uint8_t>(std::clamp(( 8192 * r -  7441 * g -  751 * b + (128 << 14) + 8192) >> 14, 0, 255));
    }
}

struct EncoderSettings {
    std::wstring output_dir = L".";
    DepthMode depth_mode = DepthMode::Rgb24Lossless;
    bool depth_enabled = true;
    uint32_t fps = 60;
    uint32_t h264_quality = 85; // 1..100
    bool color_is_rgba = false;
    bool software_only = false;
    bool prefer_ml_nvenc = false;
    std::wstring extra_ffmpeg_flags;
    bool ml_capture = false;
    std::string backend_name;
    std::string game_exe;
    float initial_clear_depth = std::numeric_limits<float>::quiet_NaN();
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
                               const uint8_t* depth_data, uint32_t dropped_since_prev,
                               std::shared_ptr<const void> depth_owner = {});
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
    bool last_drd_is_log16() const { return zstd_depth_.is_log16(); }
    double last_drd_mb_per_frame() const { return zstd_depth_.avg_mb_per_frame(); }
    double avg_pipe_wait_ms() const { return frames_written_ ? (pipe_wait_ms_ / static_cast<double>(frames_written_)) : 0.0; }
    double avg_zstd_wait_ms() const { return frames_written_ ? (zstd_wait_ms_ / static_cast<double>(frames_written_)) : 0.0; }
    float last_post_clear_frac() const { return last_post_clear_frac_; }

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
        bool rgba, software_only, prefer_ml_nvenc, ml_capture;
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
    float last_post_clear_frac_ = 0.0f;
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
    bool preconvert_yuv444_ = false;
    bool running_ = false;
    uint64_t frames_written_ = 0;
    double pipe_wait_ms_ = 0.0;
    double zstd_wait_ms_ = 0.0;
    std::vector<uint8_t> yuv_buf_;
};

} // namespace dr

