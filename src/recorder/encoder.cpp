#include "encoder.h"
#include "common/depth_math.h"
#include "common/win32_utils.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <iterator>
#include <string_view>
#include <thread>
#include <vector>

namespace dr {

std::wstring VideoEncoder::find_ffmpeg() {
    wchar_t override_path[MAX_PATH]{};
    const DWORD len = GetEnvironmentVariableW(L"DEPTH_RECORDER_FFMPEG", override_path, MAX_PATH);
    if (len > 0 && len < MAX_PATH) {
        std::error_code ec;
        if (std::filesystem::is_regular_file(override_path, ec)) {
            return override_path;
        }
    }
    wchar_t exe_dir[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe_dir, MAX_PATH);
    std::filesystem::path local_ffmpeg = std::filesystem::path(exe_dir).parent_path() / L"ffmpeg.exe";
    if (std::filesystem::exists(local_ffmpeg)) {
        return local_ffmpeg.wstring();
    }
    return L"";
}

namespace {

constexpr DWORD kWriteTimeoutMs = 10000;

std::wstring h264_options(const std::string& h264_codec, uint32_t quality) {
    const uint32_t q = std::clamp<uint32_t>(quality, 1, 100);
    const uint32_t qp = 42 - (q * 32) / 100;
    const uint32_t mbps = std::max<uint32_t>(2, (q * 16) / 100);
    if (h264_codec == "h264_nvenc") {
        return L"-preset p1 -tune ull -rc vbr -cq " + std::to_wstring(qp) + L" -b:v 0";
    }
    if (h264_codec == "h264_amf") {
        return L"-quality speed -rc cqp -qp_i " + std::to_wstring(qp) + L" -qp_p " + std::to_wstring(qp);
    }
    if (h264_codec == "h264_qsv") {
        return L"-preset veryfast -global_quality " + std::to_wstring(qp);
    }
    if (h264_codec == "h264_mf") {
        return L"-hw_encoding 1 -b:v " + std::to_wstring(mbps) + L"M";
    }
    if (h264_codec == "libx264") {
        return L"-preset ultrafast -crf " + std::to_wstring(qp);
    }
    return L"-b:v " + std::to_wstring(mbps) + L"M -maxrate " + std::to_wstring(mbps * 2) + L"M";
}

std::wstring output_padding(uint32_t width, uint32_t height) {
    return ((width | height) & 1u) ? L" -vf \"pad=ceil(iw/2)*2:ceil(ih/2)*2\"" : L"";
}

std::wstring h264_output_options(const std::string& codec, uint32_t width, uint32_t height,
                                 uint32_t quality, bool rgb_input, const std::wstring& extra_flags) {
    std::wstring pixel_format = L" -pix_fmt yuv420p";
    // NVENC accepts BGRA/RGBA/RGB0 directly and converts to YUV 4:2:0 on GPU, avoiding CPU swscale.
    if (codec == "h264_nvenc") pixel_format = rgb_input ? L"" : L" -pix_fmt nv12";
    if (codec == "h264_amf" || codec == "h264_mf") pixel_format = L" -pix_fmt nv12";
    const std::wstring extra = extra_flags.empty() ? L"" : (L" " + extra_flags);
    return output_padding(width, height) + L" -c:v " + std::wstring(codec.begin(), codec.end()) + L" " +
           h264_options(codec, quality) + pixel_format + extra;
}

std::wstring depth_output_options(const std::string& codec, uint32_t width, uint32_t height,
                                  const EncoderSettings& settings) {
    if (settings.depth_mode == DepthMode::Rgb24Lossless) {
        const std::wstring extra = settings.extra_ffmpeg_flags.empty() ? L"" : (L" " + settings.extra_ffmpeg_flags);
        return output_padding(width, height) + L" -c:v utvideo -pix_fmt rgb24" + extra;
    }
    return h264_output_options(codec, width, height, settings.h264_quality,
                               settings.depth_mode != DepthMode::Gray8, settings.extra_ffmpeg_flags);
}

std::wstring ml_color_output_options(const std::string& codec, uint32_t width, uint32_t height,
                                     const std::wstring& extra_flags, bool yuv444_input = false) {
    const std::wstring extra = extra_flags.empty() ? L"" : (L" " + extra_flags);
    std::wstring vf_arg;
    if (!yuv444_input) {
        std::wstring vf = L"scale=in_range=full:out_range=full:out_color_matrix=bt709";
        if ((width | height) & 1u) {
            vf = L"pad=ceil(iw/2)*2:ceil(ih/2)*2," + vf;
        }
        vf_arg = L" -vf \"" + vf + (codec == "h264_nvenc" ? L",format=yuv444p\"" : L"\"");
    }
    const std::wstring color_tags = L" -colorspace bt709 -color_primaries bt709 -color_trc iec61966-2-1 -color_range pc";
    if (codec == "h264_nvenc") {
        // Fallback when libx264 is unavailable. Avoid -rgb_mode yuv444 (forces BT.601 TV range in NVENC VUI);
        // feed full-range BT.709 yuv444p so NVENC embeds complete pc/bt709/bt709/iec61966-2-1 VUI in SPS.
        return vf_arg + L" -c:v h264_nvenc -preset p1 -profile:v high444p -rc constqp -qp 12"
               L" -g 48 -bf 0 -no-scenecut 1 -forced-idr 1" + color_tags + extra;
    }
    // Primary ML encoder: CPU libx264 4:4:4 full-range BT.709 (-preset ultrafast -crf 8).
    // Even resolutions receive preconverted AVX2 yuv444p (zero FFmpeg swscale threads, 25% less pipe traffic).
    // Cap threads to ~1/4 of logical cores (3..5) so libx264 sustains >140 FPS @ 1080p with zero pipe
    // stalls under heavy game CPU load while leaving physical cores free on 8-core / 16-thread CPUs.
    // Embed explicit VUI in the H.264 SPS via -x264-params so muxing and -c:v copy preserve primaries/TRC.
    const unsigned hw = std::thread::hardware_concurrency();
    const unsigned threads = std::clamp(hw ? hw / 4u : 4u, 3u, 5u);
    return vf_arg + L" -c:v libx264 -preset ultrafast -crf 8 -pix_fmt yuv444p"
           L" -threads " + std::to_wstring(threads) +
           L" -g 48 -keyint_min 48 -sc_threshold 0 -bf 0"
           L" -x264-params colorprim=bt709:transfer=iec61966-2-1:colormatrix=bt709:fullrange=on" + color_tags + extra;
}

std::string json_escape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) >= 0x20) out.push_back(c);
                break;
        }
    }
    return out;
}

std::wstring encoder_command(const std::wstring& ffmpeg, bool multi_filter_threads = false) {
    // Cap swscale to 2 threads in ML mode instead of spawning one filter thread per logical core.
    return L"\"" + ffmpeg + L"\" -nostdin -n -hide_banner -loglevel error" +
           (multi_filter_threads ? L" -filter_threads 2" : L" -filter_threads 1");
}

std::wstring make_id() {
    static std::atomic<uint32_t> sequence{0};
    SYSTEMTIME now{};
    GetLocalTime(&now);
    wchar_t id[100]{};
    swprintf_s(id, L"clip_%04u%02u%02u_%02u%02u%02u_%03u_%lu_%u",
               now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond,
               now.wMilliseconds, GetCurrentProcessId(), ++sequence);
    return id;
}

} // namespace

bool VideoEncoder::spawn_pipe(const std::wstring& cmdline, PipeProcess& out, DWORD pipe_buffer_bytes) {
    static std::atomic<uint32_t> sequence{0};
    const std::wstring name = LR"(\\.\pipe\DepthRecorderEncoder-)" +
                              std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(++sequence);
    out.write_pipe = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_OUTBOUND | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                     PIPE_TYPE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, pipe_buffer_bytes, 0, 0, nullptr);
    if (out.write_pipe == INVALID_HANDLE_VALUE) {
        out.write_pipe = nullptr;
        return false;
    }
    out.write_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!out.write_event) {
        CloseHandle(out.write_pipe);
        out.write_pipe = nullptr;
        return false;
    }

    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    const HANDLE read_pipe = CreateFileW(name.c_str(), GENERIC_READ, 0, &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (read_pipe == INVALID_HANDLE_VALUE) {
        CloseHandle(out.write_event);
        CloseHandle(out.write_pipe);
        out = {};
        return false;
    }

    wchar_t temp_dir[MAX_PATH]{};
    wchar_t err_file[MAX_PATH]{};
    if (GetTempPathW(MAX_PATH, temp_dir) && GetTempFileNameW(temp_dir, L"drf", 0, err_file)) {
        out.stderr_file = CreateFileW(err_file, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                      &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
        if (out.stderr_file == INVALID_HANDLE_VALUE) {
            out.stderr_file = nullptr;
            DeleteFileW(err_file);
        }
    }

    std::wstring mutable_cmd = cmdline;
    PROCESS_INFORMATION pi{};
    // libx264 is already capped to <=5 threads; NORMAL priority prevents complete CPU starvation under
    // 8-core AAA games (which caused pipe timeouts and 2s probe failures at BELOW_NORMAL).
    const bool ok = spawn_process_with_handles(
        mutable_cmd, CREATE_NO_WINDOW | NORMAL_PRIORITY_CLASS,
        read_pipe, GetStdHandle(STD_OUTPUT_HANDLE),
        out.stderr_file ? out.stderr_file : GetStdHandle(STD_ERROR_HANDLE), pi);
    CloseHandle(read_pipe);
    if (!ok) {
        if (out.stderr_file) CloseHandle(out.stderr_file);
        CloseHandle(out.write_event);
        CloseHandle(out.write_pipe);
        out = {};
        return false;
    }
    CloseHandle(pi.hThread);
    out.process = pi.hProcess;
    return true;
}

bool VideoEncoder::finish_process(PipeProcess& p, DWORD timeout, std::wstring& error) {
    if (p.write_pipe) CloseHandle(p.write_pipe);
    if (p.write_event) CloseHandle(p.write_event);
    bool ok = false;
    if (p.process) {
        if (WaitForSingleObject(p.process, timeout) != WAIT_OBJECT_0) {
            TerminateProcess(p.process, 1);
            WaitForSingleObject(p.process, 1000);
        }
        DWORD exit_code = 1;
        GetExitCodeProcess(p.process, &exit_code);
        ok = (exit_code == 0);
        CloseHandle(p.process);
    }
    if (p.stderr_file) {
        char message[512]{};
        DWORD size = 0;
        SetFilePointer(p.stderr_file, 0, nullptr, FILE_BEGIN);
        if (ReadFile(p.stderr_file, message, sizeof(message) - 1, &size, nullptr) && size) {
            // All commands use -loglevel error. Some failures (including -n) can still exit with code zero.
            if (ok) error = L"FFmpeg reported an error.";
            ok = false;
            wchar_t detail[std::size(message)]{};
            const int length = MultiByteToWideChar(CP_UTF8, 0, message, static_cast<int>(size),
                                                   detail, static_cast<int>(std::size(detail)));
            if (length > 0) error.append(L" ").append(detail, static_cast<size_t>(length));
        }
        CloseHandle(p.stderr_file);
    }
    p = {};
    return ok;
}

bool VideoEncoder::prepare(uint32_t width, uint32_t height, const EncoderSettings& settings) {
    const auto ffmpeg = find_ffmpeg();
    if (ffmpeg.empty()) {
        error_ = L"The portable package is missing ffmpeg.exe.";
        return false;
    }
    const bool ml_mode = settings.ml_capture || settings.depth_mode == DepthMode::RawFloat32;
    const bool zstd_depth = settings.depth_enabled && settings.depth_mode == DepthMode::RawFloat32;
    const EncoderKey key{ffmpeg, width, height, settings.fps, settings.h264_quality, settings.depth_enabled,
                         settings.depth_mode, settings.color_is_rgba, settings.software_only, settings.prefer_ml_nvenc,
                         ml_mode, settings.extra_ffmpeg_flags};
    if (key == prepared_key_ && !prepared_codec_.empty()) return true;

    prepared_key_ = key;
    prepared_codec_.clear();
    error_.clear();
    const auto command = encoder_command(ffmpeg, ml_mode);
    const auto size = std::to_wstring(width) + L"x" + std::to_wstring(height);
    const auto input = L" -f lavfi -i color=size=" + size + L":rate=" + std::to_wstring(settings.fps) + L",format=";
    const wchar_t* color = settings.color_is_rgba ? L"rgba" : L"bgra";
    const wchar_t* depth = settings.depth_mode == DepthMode::Gray8 ? L"gray" : L"rgb0";
    const std::wstring null_output = L" -frames:v 1 -f null -";
    if (ml_mode) {
        const bool yuv_direct = ((width | height) & 1u) == 0;
        const wchar_t* ml_in_fmt = yuv_direct ? L"yuv444p" : color;
        const char* ml_order[2] = {
            (settings.prefer_ml_nvenc && !settings.software_only) ? "h264_nvenc" : "libx264",
            (settings.prefer_ml_nvenc && !settings.software_only) ? "libx264" : "h264_nvenc"
        };
        for (const char* candidate : ml_order) {
            if (settings.software_only && std::string_view(candidate) == "h264_nvenc") continue;
            auto probe_cmd = command + input + ml_in_fmt;
            if (settings.depth_enabled && !zstd_depth) probe_cmd += input + depth;
            probe_cmd += L" -map 0:v" + ml_color_output_options(candidate, width, height, settings.extra_ffmpeg_flags, yuv_direct) + null_output;
            if (settings.depth_enabled && !zstd_depth) {
                probe_cmd += L" -map 1:v" + depth_output_options(candidate, width, height, settings) + null_output;
            }
            PipeProcess probe;
            std::wstring ignored;
            if (spawn_pipe(probe_cmd, probe, 64 * 1024) && finish_process(probe, 6000, ignored)) {
                prepared_codec_ = candidate;
                return true;
            }
        }
        error_ = L"FFmpeg 4:4:4 profile failed probe for ML capture mode.";
        return false;
    }
    for (const char* candidate : {"h264_nvenc", "h264_amf", "h264_qsv", "h264_mf", "libx264", "libopenh264"}) {
        if (settings.software_only && std::string_view(candidate).starts_with("h264_")) continue;
        auto probe_cmd = command + input + color;
        if (settings.depth_enabled && !zstd_depth) probe_cmd += input + depth;
        probe_cmd += L" -map 0:v" + h264_output_options(candidate, width, height, settings.h264_quality, true, settings.extra_ffmpeg_flags) + null_output;
        if (settings.depth_enabled && !zstd_depth) {
            probe_cmd += L" -map 1:v" + depth_output_options(candidate, width, height, settings) + null_output;
        }
        PipeProcess probe;
        std::wstring ignored;
        if (spawn_pipe(probe_cmd, probe, 64 * 1024) && finish_process(probe, 2000, ignored)) {
            prepared_codec_ = candidate;
            return true;
        }
    }
    error_ = L"No encoder supports this recording profile.";
    return false;
}

bool VideoEncoder::start(uint32_t width, uint32_t height, const EncoderSettings& settings) {
    if (running_) return false;
    if (!width || !height || width > kDrdMaxDim || height > kDrdMaxDim || settings.fps == 0) {
        error_ = L"Invalid recording resolution or FPS.";
        return false;
    }
    error_.clear();
    last_folder_.clear();
    meta_path_.clear();
    frames_jsonl_path_.clear();
    frames_written_ = 0;
    pipe_wait_ms_ = 0.0;
    zstd_wait_ms_ = 0.0;
    if (!prepare(width, height, settings)) return false;
    active_settings_ = settings;
    active_width_ = width;
    active_height_ = height;
    meta_depth_src_w_ = width;
    meta_depth_src_h_ = height;
    meta_depth_src_fmt_ = 0;
    meta_observed_clear_depth_ = settings.initial_clear_depth;
    last_post_clear_frac_ = 0.0f;
    prev_frame_qpc_ = 0;
    total_dropped_since_start_ = 0;
    has_depth_ = settings.depth_enabled;
    use_zstd_depth_ = has_depth_ && settings.depth_mode == DepthMode::RawFloat32;
    write_sidecar_ = settings.ml_capture || settings.depth_mode == DepthMode::RawFloat32;
    color_frame_bytes_ = width * height * 4;
    depth_frame_bytes_ = width * height * (settings.depth_mode == DepthMode::Gray8 ? 1 : 4);

    const bool ml_mode = settings.ml_capture || settings.depth_mode == DepthMode::RawFloat32;
    preconvert_yuv444_ = ml_mode && ((width | height) & 1u) == 0;
    if (preconvert_yuv444_) {
        yuv_buf_.resize(static_cast<size_t>(width) * height * 3);
    } else {
        yuv_buf_.clear();
    }
    const auto command = encoder_command(prepared_key_.ffmpeg, ml_mode && !preconvert_yuv444_);
    const std::wstring res = std::to_wstring(width) + L"x" + std::to_wstring(height);
    const std::wstring fps = std::to_wstring(settings.fps);
    const auto raw_input = [&](const wchar_t* format, bool tag_bt709, bool include_matrix) {
        std::wstring s = L" -probesize 32 -analyzeduration 0 -f rawvideo -pixel_format " + std::wstring(format) +
                         L" -video_size " + res + L" -framerate " + fps;
        if (tag_bt709) {
            if (include_matrix) s += L" -colorspace bt709";
            s += L" -color_primaries bt709 -color_trc iec61966-2-1 -color_range pc";
        }
        return s + L" -i pipe:0";
    };
    const wchar_t* color_format = preconvert_yuv444_ ? L"yuv444p" : (settings.color_is_rgba ? L"rgba" : L"bgra");
    const wchar_t* depth_format = settings.depth_mode == DepthMode::Gray8 ? L"gray" : L"rgb0";
    const uint32_t pipe_frame_bytes = preconvert_yuv444_ ? static_cast<uint32_t>(yuv_buf_.size()) : color_frame_bytes_;
    const DWORD color_pipe_bytes = std::clamp<DWORD>(pipe_frame_bytes * 2, 256 * 1024, 16 * 1024 * 1024);
    const DWORD depth_pipe_bytes = std::clamp<DWORD>(depth_frame_bytes_, 256 * 1024, 4 * 1024 * 1024);
    const bool spawn_depth_ffmpeg = has_depth_ && !use_zstd_depth_;
    const auto launch = [&](const std::wstring& color_output, const std::wstring& depth_output) {
        if (spawn_pipe(command + raw_input(color_format, ml_mode, preconvert_yuv444_) + color_output, color_proc_, color_pipe_bytes) &&
            (!spawn_depth_ffmpeg || spawn_pipe(command + raw_input(depth_format, false, false) + depth_output, depth_proc_, depth_pipe_bytes))) {
            running_ = true;
            return true;
        }
        std::wstring detail;
        finish_process(color_proc_, 250, detail);
        finish_process(depth_proc_, 250, detail);
        error_ = L"No usable encoder could start for this recording.";
        return false;
    };

    const std::wstring id = make_id();
    const auto parent = std::filesystem::path(settings.output_dir);
    final_folder_ = (parent / id).wstring();
    // Partial output remains identifiable even if the process or final rename fails.
    staging_folder_ = (parent / (id + L"_partial")).wstring();
    std::error_code ec;
    std::filesystem::create_directories(parent, ec);
    if (ec || !std::filesystem::create_directory(staging_folder_, ec)) {
        error_ = L"The recording folder could not be created.";
        return false;
    }
    const auto folder = std::filesystem::path(staging_folder_);
    color_path_ = (folder / (id + (ml_mode ? L"_color.mkv" : L"_color.mp4"))).wstring();

    if (use_zstd_depth_) {
        depth_path_ = (folder / (id + L"_depth.drd")).wstring();
        if (!zstd_depth_.open(depth_path_, width, height, 1, settings.initial_clear_depth)) {
            error_ = L"Could not open lossless Zstd depth file.";
            std::filesystem::remove_all(staging_folder_, ec);
            return false;
        }
    } else if (has_depth_) {
        const bool lossless = settings.depth_mode == DepthMode::Rgb24Lossless;
        depth_path_ = (folder / (id + (lossless ? L"_depth.mkv" : L"_depth.mp4"))).wstring();
    } else {
        depth_path_.clear();
    }

    if (write_sidecar_) {
        meta_path_ = (folder / L"clip_meta.json").wstring();
        frames_jsonl_path_ = (folder / L"frames.jsonl").wstring();
        frames_jsonl_.open(std::filesystem::path(frames_jsonl_path_), std::ios::binary | std::ios::trunc);
        if (!frames_jsonl_.is_open()) {
            zstd_depth_.close();
            error_ = L"Could not open frames.jsonl sidecar file.";
            std::filesystem::remove_all(staging_folder_, ec);
            return false;
        }
    }

    const auto color_options = ml_mode
        ? ml_color_output_options(prepared_codec_, width, height, settings.extra_ffmpeg_flags, preconvert_yuv444_)
        : h264_output_options(prepared_codec_, width, height, settings.h264_quality, true, settings.extra_ffmpeg_flags);
    if (launch(color_options + L" \"" + color_path_ + L"\"",
               spawn_depth_ffmpeg ? (depth_output_options(prepared_codec_, width, height, settings) + L" \"" + depth_path_ + L"\"") : L"")) {
        return true;
    }

    zstd_depth_.close();
    if (frames_jsonl_.is_open()) frames_jsonl_.close();
    prepared_codec_.clear();
    std::filesystem::remove_all(staging_folder_, ec);
    return false;
}

bool VideoEncoder::write_pipes(const uint8_t* color, uint32_t color_bytes, const uint8_t* depth, uint32_t depth_bytes) {
    struct PendingWrite {
        const PipeProcess& pipe;
        const uint8_t* data;
        uint32_t count;
        OVERLAPPED operation{};
        bool pending = false;
        bool ok = false;
    };
    const bool pipe_depth = has_depth_ && !use_zstd_depth_ && depth_proc_.write_pipe != nullptr;
    PendingWrite writes[] = {{color_proc_, color, color_bytes}, {depth_proc_, depth, depth_bytes}};
    const size_t count = pipe_depth ? 2 : 1;
    HANDLE pending_events[2]{};
    DWORD pending_count = 0;
    bool failed = false;
    for (size_t i = 0; i < count; ++i) {
        auto& write = writes[i];
        ResetEvent(write.pipe.write_event);
        write.operation.hEvent = write.pipe.write_event;
        DWORD transferred = 0;
        if (WriteFile(write.pipe.write_pipe, write.data, write.count, &transferred, &write.operation)) {
            write.ok = transferred == write.count;
            if (!write.ok) { failed = true; break; }
        } else if (GetLastError() == ERROR_IO_PENDING) {
            write.pending = true;
            pending_events[pending_count++] = write.pipe.write_event;
        } else {
            failed = true;
            break;
        }
    }

    const ULONGLONG deadline = GetTickCount64() + kWriteTimeoutMs;
    bool timed_out = false;
    while (!failed && pending_count) {
        const ULONGLONG now = GetTickCount64();
        const DWORD remaining = now < deadline ? static_cast<DWORD>(deadline - now) : 0;
        const DWORD result = WaitForMultipleObjects(pending_count, pending_events, FALSE, remaining);
        if (result < WAIT_OBJECT_0 || result >= WAIT_OBJECT_0 + pending_count) {
            timed_out = result == WAIT_TIMEOUT;
            failed = true;
            break;
        }
        const DWORD event = result - WAIT_OBJECT_0;
        for (size_t i = 0; i < count; ++i) {
            auto& write = writes[i];
            if (!write.pending || write.operation.hEvent != pending_events[event]) continue;
            DWORD transferred = 0;
            write.ok = GetOverlappedResult(write.pipe.write_pipe, &write.operation, &transferred, FALSE) &&
                       transferred == write.count;
            write.pending = false;
            failed = !write.ok;
            break;
        }
        pending_events[event] = pending_events[--pending_count];
    }

    if (failed) {
        // Cancel both before draining either. The buffers and OVERLAPPED objects
        // must stay alive until the local named-pipe cancellation completes.
        for (auto& write : writes) {
            if (write.pending) CancelIoEx(write.pipe.write_pipe, &write.operation);
        }
        for (auto& write : writes) {
            if (!write.pending) continue;
            DWORD ignored = 0;
            GetOverlappedResult(write.pipe.write_pipe, &write.operation, &ignored, TRUE);
        }
        error_ = timed_out ? L"The encoder timed out while writing a frame pair." :
                 !writes[0].ok && !writes[0].pending ? L"Writing the color video failed." : L"Writing the depth video failed.";
        return false;
    }
    return true;
}

bool VideoEncoder::write_frame(const uint8_t* color, uint32_t color_bytes, const uint8_t* depth, uint32_t depth_bytes) {
    if (!running_ || color_bytes != color_frame_bytes_ || (has_depth_ && (!depth || depth_bytes != depth_frame_bytes_))) {
        error_ = L"An incomplete frame pair reached the encoder.";
        return false;
    }
    const uint8_t* color_out = color;
    uint32_t color_out_bytes = color_bytes;
    if (preconvert_yuv444_) {
        convert_rgbx_to_yuv444p_bt709_full(color, yuv_buf_.data(), active_width_, active_height_, active_settings_.color_is_rgba);
        color_out = yuv_buf_.data();
        color_out_bytes = static_cast<uint32_t>(yuv_buf_.size());
    }
    if (!write_pipes(color_out, color_out_bytes, depth, depth_bytes)) return false;
    if (use_zstd_depth_) {
        if (!zstd_depth_.write_frame(depth, depth_bytes, frames_written_, 0)) {
            error_ = L"Writing the lossless Zstd depth frame failed.";
            return false;
        }
    }
    ++frames_written_;
    return true;
}

bool VideoEncoder::write_frame_with_meta(const FrameHeader& hdr, const uint8_t* color,
                                         const uint8_t* depth, uint32_t dropped_since_prev,
                                         std::shared_ptr<const void> depth_owner) {
    if (!running_ || hdr.color_bytes != color_frame_bytes_ ||
        (has_depth_ && (!depth || hdr.depth_bytes != depth_frame_bytes_))) {
        error_ = L"An incomplete frame pair reached the encoder.";
        return false;
    }
    const uint64_t seq = frames_written_;
    const double inv_ms = (hdr.qpc_freq > 0) ? (1000.0 / static_cast<double>(hdr.qpc_freq)) : 0.0;
    const int64_t t0 = qpc_now();
    const uint8_t* color_out = color;
    uint32_t color_out_bytes = hdr.color_bytes;
    if (preconvert_yuv444_) {
        convert_rgbx_to_yuv444p_bt709_full(color, yuv_buf_.data(), active_width_, active_height_, active_settings_.color_is_rgba);
        color_out = yuv_buf_.data();
        color_out_bytes = static_cast<uint32_t>(yuv_buf_.size());
    }
    if (!write_pipes(color_out, color_out_bytes, depth, hdr.depth_bytes)) return false;
    const int64_t t1 = qpc_now();
    pipe_wait_ms_ += static_cast<double>(t1 - t0) * inv_ms;
    if (use_zstd_depth_) {
        if (!zstd_depth_.write_frame(depth, hdr.depth_bytes, hdr.capture_frame_index, hdr.qpc_timestamp, std::move(depth_owner))) {
            error_ = L"Writing the lossless Zstd depth frame failed.";
            return false;
        }
        zstd_wait_ms_ += static_cast<double>(qpc_now() - t1) * inv_ms;
    }
    ++frames_written_;

    if (hdr.depth_src_width) meta_depth_src_w_ = hdr.depth_src_width;
    if (hdr.depth_src_height) meta_depth_src_h_ = hdr.depth_src_height;
    if (hdr.depth_src_format) meta_depth_src_fmt_ = hdr.depth_src_format;
    if (std::isfinite(hdr.clear_depth_value) && (!use_zstd_depth_ || !zstd_depth_.is_log16())) {
        meta_observed_clear_depth_ = hdr.clear_depth_value;
    }
    total_dropped_since_start_ += dropped_since_prev;

    if (write_sidecar_ && frames_jsonl_.is_open()) {
        const double delta_ms = (prev_frame_qpc_ > 0 && hdr.qpc_freq > 0)
            ? (1000.0 * static_cast<double>(hdr.qpc_timestamp - prev_frame_qpc_) / static_cast<double>(hdr.qpc_freq))
            : 0.0;
        prev_frame_qpc_ = hdr.qpc_timestamp;
        DepthFrameStats stats{};
        if (has_depth_ && depth && active_settings_.depth_mode == DepthMode::RawFloat32) {
            stats = compute_depth_stats(reinterpret_cast<const float*>(depth),
                                        static_cast<size_t>(active_width_) * active_height_,
                                        hdr.clear_depth_value);
            last_post_clear_frac_ = stats.post_clear_frac;
        }
        char line[512]{};
        const int n = std::snprintf(
            line, sizeof(line),
            "{\"seq\":%llu,\"capture_frame_idx\":%llu,\"qpc\":%lld,\"qpc_freq\":%lld,"
            "\"delta_ms\":%.3f,\"dropped_since_prev\":%u,\"flags\":%u,"
            "\"d_min\":%.7g,\"d_p50\":%.7g,\"d_max\":%.7g,\"sky_frac\":%.5f,\"post_clear_frac\":%.5f}\n",
            static_cast<unsigned long long>(seq),
            static_cast<unsigned long long>(hdr.capture_frame_index),
            static_cast<long long>(hdr.qpc_timestamp),
            static_cast<long long>(hdr.qpc_freq),
            delta_ms, dropped_since_prev, hdr.capture_flags,
            stats.min_val, stats.p50_val, stats.max_val, stats.sky_frac, stats.post_clear_frac);
        if (n > 0 && static_cast<size_t>(n) < sizeof(line)) {
            frames_jsonl_.write(line, n);
        }
    }
    return true;
}

bool VideoEncoder::stop(bool complete, const std::wstring& reason) {
    if (!running_) return false;
    if (!reason.empty()) error_ = reason;
    // Signal EOF on both pipes before waiting for either muxer.
    if (color_proc_.write_pipe) CloseHandle(color_proc_.write_pipe);
    if (depth_proc_.write_pipe) CloseHandle(depth_proc_.write_pipe);
    color_proc_.write_pipe = nullptr;
    depth_proc_.write_pipe = nullptr;
    std::wstring color_error, depth_error;
    const ULONGLONG deadline = GetTickCount64() + (complete ? 15000 : 3000);
    const auto remaining = [deadline] {
        const auto now = GetTickCount64();
        return now < deadline ? static_cast<DWORD>(deadline - now) : 0;
    };
    const bool color_ok = finish_process(color_proc_, remaining(), color_error);
    const bool depth_ok = use_zstd_depth_ ? zstd_depth_.close() :
                          (has_depth_ ? finish_process(depth_proc_, remaining(), depth_error) : true);
    bool sidecar_ok = true;
    if (write_sidecar_) {
        if (frames_jsonl_.is_open()) {
            frames_jsonl_.flush();
            sidecar_ok = frames_jsonl_.good();
            frames_jsonl_.close();
        }
        std::ofstream meta(std::filesystem::path(meta_path_), std::ios::binary | std::ios::trunc);
        if (meta.is_open()) {
            char clear_buf[32]{};
            if (std::isfinite(meta_observed_clear_depth_)) {
                std::snprintf(clear_buf, sizeof(clear_buf), "%.7g", meta_observed_clear_depth_);
            } else {
                std::snprintf(clear_buf, sizeof(clear_buf), "null");
            }
            const char* depth_enc = use_zstd_depth_
                ? (zstd_depth_.is_log16() ? "drd1_log16_u16_byteshuffle_zstd" : "drd1_f32_byteshuffle_zstd")
                : (active_settings_.depth_mode == DepthMode::Rgb24Lossless ? "utvideo_rgb24"
                : (active_settings_.depth_mode == DepthMode::ColorPhase ? "h264_color_phase" : "h264_gray8"));
            const char* color_enc = (prepared_codec_ == "h264_nvenc")
                ? "h264_nvenc_yuv444_constqp12"
                : "libx264_yuv444p_crf8_bt709_full";
            meta << "{\n"
                 << "  \"schema_version\": 1,\n"
                 << "  \"game_exe\": \"" << json_escape(active_settings_.game_exe) << "\",\n"
                 << "  \"backend\": \"" << json_escape(active_settings_.backend_name) << "\",\n"
                 << "  \"swap_width\": " << active_width_ << ",\n"
                 << "  \"swap_height\": " << active_height_ << ",\n"
                 << "  \"depth_src_width\": " << meta_depth_src_w_ << ",\n"
                 << "  \"depth_src_height\": " << meta_depth_src_h_ << ",\n"
                 << "  \"depth_src_format\": " << meta_depth_src_fmt_ << ",\n"
                 << "  \"target_fps\": " << active_settings_.fps << ",\n"
                 << "  \"frames_written\": " << frames_written_ << ",\n"
                 << "  \"frames_dropped\": " << total_dropped_since_start_ << ",\n"
                 << "  \"observed_clear_depth\": " << clear_buf << ",\n"
                 << "  \"color_encoding\": \"" << color_enc << "\",\n"
                 << "  \"depth_encoding\": \"" << depth_enc << "\"\n"
                 << "}\n";
            meta.flush();
            sidecar_ok = sidecar_ok && meta.good();
        } else {
            sidecar_ok = false;
        }
    }
    running_ = false;
    if (!color_error.empty()) error_ += (error_.empty() ? L"Color video. " : L" Color video. ") + color_error;
    if (!depth_error.empty()) error_ += (error_.empty() ? L"Depth video. " : L" Depth video. ") + depth_error;

    std::error_code ec;
    const bool color_exists = std::filesystem::is_regular_file(color_path_, ec);
    const bool depth_exists = !has_depth_ || std::filesystem::is_regular_file(depth_path_, ec);
    const bool success = complete && frames_written_ && color_ok && depth_ok && sidecar_ok && color_exists && depth_exists;
    if (!success) prepared_codec_.clear();
    ec.clear();
    if (success) rename_with_retry(staging_folder_, final_folder_, ec);
    last_folder_ = success && !ec ? final_folder_ : staging_folder_;
    color_path_ = (std::filesystem::path(last_folder_) / std::filesystem::path(color_path_).filename()).wstring();
    if (has_depth_) depth_path_ = (std::filesystem::path(last_folder_) / std::filesystem::path(depth_path_).filename()).wstring();
    if (write_sidecar_) {
        meta_path_ = (std::filesystem::path(last_folder_) / L"clip_meta.json").wstring();
        frames_jsonl_path_ = (std::filesystem::path(last_folder_) / L"frames.jsonl").wstring();
    }
    if (ec) error_ = L"Could not finalize the output folder (err=" + std::to_wstring(ec.value()) + L").";
    if (!success && error_.empty()) error_ = L"The recordings could not be finalized.";
    return success && !ec;
}

} // namespace dr
