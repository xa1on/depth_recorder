// Multi-threaded C++20 offline ML dataset packer & QC inspector for depth_recorder clips.
// Zero external dependencies beyond existing libzstd_static + local ffmpeg.exe.
#include "common/win32_utils.h"
#include "packer/drd_log16.h"
#include "packer/fov_solver.h"
#include "recorder/depth_zstd_writer.h"

#include <windows.h>
#include <zstd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace fs = std::filesystem;
using namespace dr::packer;

namespace {

// Minimal flat-JSON extractors for our own clip_meta.json and frames.jsonl schemas.
// Walks JSON tokens so keys embedded inside string values cannot spoof real object keys.
bool json_find_value(std::string_view json, std::string_view key, std::string_view& out_val) {
    auto skip_ws = [&](size_t& p) {
        while (p < json.size() && (json[p] == ' ' || json[p] == '\t' || json[p] == '\r' || json[p] == '\n')) ++p;
    };
    auto parse_str = [&](size_t& p, std::string_view& content) -> bool {
        if (p >= json.size() || json[p] != '"') return false;
        const size_t start = ++p;
        while (p < json.size() && json[p] != '"') {
            if (json[p] == '\\') {
                if (p + 1 >= json.size()) return false;
                p += 2;
            } else {
                ++p;
            }
        }
        if (p >= json.size()) return false; // unterminated string
        content = json.substr(start, p - start);
        ++p; // consume closing '"'
        return true;
    };

    size_t pos = 0;
    int depth = 0;
    while (pos < json.size()) {
        const char ch = json[pos];
        if (ch == '{') { ++depth; ++pos; continue; }
        if (ch == '}') { if (depth > 0) --depth; ++pos; continue; }
        if (ch != '"') { ++pos; continue; }
        std::string_view tok;
        if (!parse_str(pos, tok)) return false;
        skip_ws(pos);
        if (pos >= json.size() || json[pos] != ':') continue;
        ++pos; // consume ':'
        skip_ws(pos);
        if (pos >= json.size()) return false;

        std::string_view val;
        if (json[pos] == '"') {
            if (!parse_str(pos, val)) return false;
        } else if (json[pos] == '{' || json[pos] == '[') {
            // Skip nested object/array value cleanly while respecting strings.
            const char open_c = json[pos], close_c = (open_c == '{') ? '}' : ']';
            int nest = 0;
            const size_t start = pos;
            while (pos < json.size()) {
                if (json[pos] == '"') {
                    std::string_view ignored;
                    if (!parse_str(pos, ignored)) return false;
                    continue;
                }
                if (json[pos] == open_c) ++nest;
                else if (json[pos] == close_c && --nest == 0) { ++pos; break; }
                ++pos;
            }
            val = json.substr(start, pos - start);
        } else {
            const size_t start = pos;
            while (pos < json.size() && json[pos] != ',' && json[pos] != '}' && json[pos] != '\n' && json[pos] != '\r') ++pos;
            size_t end = pos;
            while (end > start && (json[end - 1] == ' ' || json[end - 1] == '\t')) --end;
            val = json.substr(start, end - start);
        }
        if (depth == 1 && tok == key) {
            out_val = val;
            return true;
        }
    }
    return false;
}

std::string json_str(std::string_view json, std::string_view key, std::string def = {}) {
    std::string_view v;
    return json_find_value(json, key, v) ? std::string(v) : def;
}

double json_num(std::string_view json, std::string_view key, double def = 0.0) {
    std::string_view v;
    if (!json_find_value(json, key, v) || v == "null" || v.empty()) return def;
    return std::strtod(std::string(v).c_str(), nullptr);
}

int64_t json_i64(std::string_view json, std::string_view key, int64_t def = 0) {
    std::string_view v;
    if (!json_find_value(json, key, v) || v == "null" || v.empty()) return def;
    return std::strtoll(std::string(v).c_str(), nullptr, 10);
}

struct ClipInfo {
    fs::path dir;
    fs::path mkv_path;
    fs::path drd_path;
    std::string game_exe;
    std::string backend;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t target_fps = 30;
    uint64_t frames_written = 0;
    uint64_t frames_dropped = 0;
    float clear_depth = std::numeric_limits<float>::quiet_NaN();
    std::vector<FrameRowMeta> rows;
};

bool load_clip_info(const fs::path& dir, ClipInfo& out) {
    out = {};
    out.dir = dir;
    std::ifstream mf(dir / "clip_meta.json", std::ios::binary);
    if (!mf.is_open()) return false;
    std::ostringstream mss;
    mss << mf.rdbuf();
    const std::string mtxt = mss.str();

    out.game_exe = json_str(mtxt, "game_exe");
    out.backend = json_str(mtxt, "backend");
    const int64_t w_i64 = json_i64(mtxt, "swap_width");
    const int64_t h_i64 = json_i64(mtxt, "swap_height");
    if (w_i64 < 1 || w_i64 > dr::kDrdMaxDim || h_i64 < 1 || h_i64 > dr::kDrdMaxDim) return false;
    out.width = static_cast<uint32_t>(w_i64);
    out.height = static_cast<uint32_t>(h_i64);
    out.target_fps = static_cast<uint32_t>(std::clamp<int64_t>(json_i64(mtxt, "target_fps", 30), 1, 1000));
    out.frames_written = static_cast<uint64_t>(std::max<int64_t>(0, json_i64(mtxt, "frames_written")));
    out.frames_dropped = static_cast<uint64_t>(std::max<int64_t>(0, json_i64(mtxt, "frames_dropped")));
    const double cd = json_num(mtxt, "observed_clear_depth", std::numeric_limits<double>::quiet_NaN());
    out.clear_depth = static_cast<float>(cd);

    for (const auto& entry : fs::directory_iterator(dir)) {
        const auto name = entry.path().filename().string();
        if (name.ends_with("_color.mkv")) out.mkv_path = entry.path();
        if (name.ends_with("_depth.drd")) out.drd_path = entry.path();
    }
    if (out.mkv_path.empty() || out.drd_path.empty()) return false;

    std::ifstream jf(dir / "frames.jsonl", std::ios::binary);
    if (!jf.is_open()) return false;
    std::string line;
    while (std::getline(jf, line)) {
        if (line.empty()) continue;
        FrameRowMeta r{};
        r.seq = static_cast<uint64_t>(json_i64(line, "seq"));
        r.capture_frame_idx = static_cast<uint64_t>(json_i64(line, "capture_frame_idx"));
        r.qpc = json_i64(line, "qpc");
        r.qpc_freq = json_i64(line, "qpc_freq");
        r.delta_ms = json_num(line, "delta_ms");
        r.dropped_since_prev = static_cast<uint32_t>(json_i64(line, "dropped_since_prev"));
        r.flags = static_cast<uint32_t>(json_i64(line, "flags"));
        r.sky_frac = static_cast<float>(json_num(line, "sky_frac"));
        r.post_clear_frac = static_cast<float>(json_num(line, "post_clear_frac"));
        out.rows.push_back(r);
    }
    return !out.rows.empty();
}

std::wstring utf8_to_wide(std::string_view s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::wstring find_ffmpeg_exe() {
    wchar_t exe_dir[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe_dir, MAX_PATH);
    fs::path local = fs::path(exe_dir).parent_path() / L"ffmpeg.exe";
    if (fs::is_regular_file(local)) return local.wstring();
    fs::path build_rel = fs::current_path() / L"build" / L"Release" / L"ffmpeg.exe";
    if (fs::is_regular_file(build_rel)) return build_rel.wstring();
    return L"ffmpeg.exe";
}

// Indexed DRD1 reader supporting parallel random-access frame decompression across worker threads.
class DrdIndex {
public:
    bool open(const fs::path& path) {
        path_ = path;
        entries_.clear();
        std::ifstream in(path, std::ios::binary | std::ios::ate);
        if (!in.is_open()) return false;
        const auto end_pos = in.tellg();
        if (end_pos < static_cast<std::streamoff>(sizeof(hdr_))) return false;
        const uint64_t file_size = static_cast<uint64_t>(end_pos);
        in.seekg(0, std::ios::beg);
        in.read(reinterpret_cast<char*>(&hdr_), sizeof(hdr_));
        const bool pf_ok = (hdr_.pixel_format == dr::kDrdPixelFormatFloat32Le ||
                            hdr_.pixel_format == dr::kDrdPixelFormatLog16U16);
        if (!in.good() || std::memcmp(hdr_.magic, "DRD1", 4) != 0 ||
            hdr_.version != dr::kDrdVersion || !pf_ok ||
            hdr_.compression != dr::kDrdCompressionZstdByteShuffle ||
            hdr_.width == 0 || hdr_.height == 0 ||
            hdr_.width > dr::kDrdMaxDim || hdr_.height > dr::kDrdMaxDim) {
            return false;
        }
        const uint64_t bpp = (hdr_.pixel_format == dr::kDrdPixelFormatLog16U16) ? 2ULL : 4ULL;
        const uint64_t expected_ub = static_cast<uint64_t>(hdr_.width) * hdr_.height * bpp;
        while (true) {
            dr::DrdFrameHeader fh{};
            in.read(reinterpret_cast<char*>(&fh), sizeof(fh));
            if (in.eof() && in.gcount() == 0) break;
            if (!in.good() || fh.uncompressed_bytes != expected_ub || fh.compressed_bytes == 0) return false;
            const auto pos = in.tellg();
            if (pos < 0) return false;
            const uint64_t off = static_cast<uint64_t>(pos);
            if (off + fh.compressed_bytes > file_size) return false;
            entries_.push_back({off, fh.compressed_bytes, fh.uncompressed_bytes});
            in.seekg(static_cast<std::streamoff>(off + fh.compressed_bytes), std::ios::beg);
            if (!in.good()) return false;
        }
        return !entries_.empty();
    }

    size_t size() const { return entries_.size(); }
    const dr::DrdFileHeader& header() const { return hdr_; }
    bool is_log16() const { return hdr_.pixel_format == dr::kDrdPixelFormatLog16U16; }

    // Reads raw compressed bytes sequentially (fast OS page-cache read).
    bool read_compressed(std::ifstream& in, size_t idx, std::vector<uint8_t>& out_blob) const {
        if (idx >= entries_.size()) return false;
        const auto& e = entries_[idx];
        out_blob.resize(e.comp_bytes);
        in.seekg(static_cast<std::streamoff>(e.offset), std::ios::beg);
        in.read(reinterpret_cast<char*>(out_blob.data()), static_cast<std::streamsize>(e.comp_bytes));
        return in.good();
    }

    static bool decompress_shuf(ZSTD_DCtx* dctx, const std::vector<uint8_t>& blob,
                                uint32_t width, uint32_t height, uint32_t bpp,
                                std::vector<uint8_t>& out_shuf) {
        const size_t bytes = static_cast<size_t>(width) * height * bpp;
        out_shuf.resize(bytes);
        const size_t dsize = ZSTD_decompressDCtx(dctx, out_shuf.data(), bytes, blob.data(), blob.size());
        return !ZSTD_isError(dsize) && dsize == bytes;
    }

private:
    struct Entry { uint64_t offset; uint32_t comp_bytes; uint32_t uncomp_bytes; };
    fs::path path_;
    dr::DrdFileHeader hdr_{};
    std::vector<Entry> entries_;
};

// Minimal fuzz-safe EBML/Matroska keyframe & exact-PTS scanner (scans a 700 MB MKV in ~10 ms).
class MkvKeyframeIndex {
public:
    struct FrameInfo {
        int64_t pts_ns = 0;
        bool is_key = false;
    };

    bool open(const fs::path& path) {
        frames_.clear();
        timecode_scale_ = 1000000ULL; // Matroska default: 1 ms
        std::ifstream in(path, std::ios::binary | std::ios::ate);
        if (!in.is_open()) return false;
        const auto end_pos = in.tellg();
        if (end_pos <= 0) return false;
        const uint64_t file_size = static_cast<uint64_t>(end_pos);
        in.seekg(0, std::ios::beg);

        auto read_u8 = [&](uint8_t& b) -> bool {
            char c = 0;
            if (!in.get(c)) return false;
            b = static_cast<uint8_t>(c);
            return true;
        };
        auto read_vint = [&](uint64_t& val, bool keep_marker, bool& is_unknown) -> bool {
            is_unknown = false;
            uint8_t first = 0;
            if (!read_u8(first) || first == 0) return false;
            int len = 1;
            uint8_t mask = 0x80u;
            while (len <= 8 && (first & mask) == 0) { ++len; mask >>= 1; }
            if (len > 8) return false;
            val = keep_marker ? first : (first & ~mask);
            uint64_t all_ones = static_cast<uint64_t>(mask - 1);
            for (int i = 1; i < len; ++i) {
                uint8_t nb = 0;
                if (!read_u8(nb)) return false;
                val = (val << 8) | nb;
                all_ones = (all_ones << 8) | 0xFFu;
            }
            if (!keep_marker && val == all_ones) is_unknown = true;
            return true;
        };
        auto read_uint_be = [&](uint64_t nbytes, uint64_t& out) -> bool {
            if (nbytes > 8) return false;
            out = 0;
            for (uint64_t i = 0; i < nbytes; ++i) {
                uint8_t b = 0;
                if (!read_u8(b)) return false;
                out = (out << 8) | b;
            }
            return true;
        };

        auto cur_pos = [&]() -> uint64_t {
            const auto p = in.tellg();
            return (p < 0) ? file_size : static_cast<uint64_t>(p);
        };

        // Walk EBML -> Segment -> Info / Cluster -> Timecode / SimpleBlock / BlockGroup
        uint64_t cluster_tc = 0;
        while (cur_pos() < file_size) {
            uint64_t id = 0, sz = 0;
            bool unk_id = false, unk_sz = false;
            if (!read_vint(id, true, unk_id) || !read_vint(sz, false, unk_sz)) break;
            const uint64_t data_start = cur_pos();
            if (!unk_sz && data_start + sz > file_size) break;

            // Container elements we descend into: Segment, Info, Cluster, BlockGroup
            if (id == 0x18538067ULL || id == 0x1549A966ULL || id == 0x1F43B675ULL || id == 0xA0ULL) {
                if (id == 0x1F43B675ULL) cluster_tc = 0;
                continue;
            }
            if (id == 0x2AD7B1ULL && !unk_sz && sz <= 8) { // TimecodeScale
                uint64_t ts = 0;
                if (read_uint_be(sz, ts) && ts > 0) timecode_scale_ = ts;
                continue;
            }
            if (id == 0xE7ULL && !unk_sz && sz <= 8) { // Cluster Timecode
                uint64_t tc = 0;
                if (read_uint_be(sz, tc)) cluster_tc = tc;
                continue;
            }
            if ((id == 0xA3ULL || id == 0xA1ULL) && !unk_sz && sz >= 4) { // SimpleBlock or Block
                uint64_t track = 0;
                bool unk_tr = false;
                if (read_vint(track, false, unk_tr)) {
                    uint8_t hdr3[3]{};
                    in.read(reinterpret_cast<char*>(hdr3), 3);
                    if (in.good() && track == 1) {
                        const int16_t rel_tc = static_cast<int16_t>((static_cast<uint16_t>(hdr3[0]) << 8) | hdr3[1]);
                        const bool is_key = (id == 0xA3ULL) ? ((hdr3[2] & 0x80u) != 0) : false;
                        const int64_t pts_ns = (static_cast<int64_t>(cluster_tc) + rel_tc) * static_cast<int64_t>(timecode_scale_);
                        frames_.push_back({pts_ns, is_key});
                    }
                }
                in.seekg(static_cast<std::streamoff>(data_start + sz), std::ios::beg);
                continue;
            }
            if (unk_sz) break;
            in.seekg(static_cast<std::streamoff>(data_start + sz), std::ios::beg);
        }
        return !frames_.empty();
    }

    size_t size() const { return frames_.size(); }
    bool is_keyframe(size_t idx) const { return idx < frames_.size() && frames_[idx].is_key; }
    int64_t pts_ns(size_t idx) const { return idx < frames_.size() ? frames_[idx].pts_ns : 0; }

    bool supports_stream_copy(int clip_len, size_t n_frames) const {
        if (clip_len <= 0 || frames_.size() < n_frames || !frames_[0].is_key) return false;
        if (n_frames <= static_cast<size_t>(clip_len)) return true;
        // Require keyframes aligned to clip_len (e.g. -g 48 produces keyframes at 0, 48, 96, ...).
        size_t aligned_hits = 0, checks = 0;
        for (size_t i = static_cast<size_t>(clip_len); i < n_frames; i += static_cast<size_t>(clip_len)) {
            ++checks;
            if (frames_[i].is_key) ++aligned_hits;
        }
        return checks > 0 && aligned_hits * 2 >= checks;
    }

private:
    uint64_t timecode_scale_ = 1000000ULL;
    std::vector<FrameInfo> frames_;
};

// Streaming frame reader via FFmpeg stdout pipe: HalfGray (640 FPS for FOV) or Yuv444p (421 FPS for legacy encode).
class MkvFrameReader {
public:
    enum class Mode { HalfGray, Yuv444p };

    ~MkvFrameReader() { close(); }

    bool open(const std::wstring& ffmpeg, const fs::path& mkv_path, uint32_t width, uint32_t height,
              Mode mode, size_t max_frames = 0) {
        close();
        mode_ = mode;
        if (mode == Mode::HalfGray) {
            out_w_ = std::max(2u, width / 2);
            out_h_ = std::max(2u, height / 2);
            frame_bytes_ = static_cast<size_t>(out_w_) * out_h_;
        } else {
            out_w_ = width;
            out_h_ = height;
            frame_bytes_ = static_cast<size_t>(width) * height * 3;
        }

        SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
        HANDLE read_h = nullptr, write_h = nullptr;
        if (!CreatePipe(&read_h, &write_h, &sa, 16 * 1024 * 1024)) return false;
        SetHandleInformation(read_h, HANDLE_FLAG_INHERIT, 0);

        std::wstring cmd = L"\"" + ffmpeg + L"\" -nostdin -hide_banner -loglevel error -i \"" + mkv_path.wstring() + L"\"";
        if (max_frames > 0) cmd += L" -frames:v " + std::to_wstring(max_frames);
        if (mode == Mode::HalfGray) {
            cmd += L" -vf \"scale=" + std::to_wstring(out_w_) + L":" + std::to_wstring(out_h_) +
                   L":flags=fast_bilinear,format=gray\" -f rawvideo -pix_fmt gray -";
        } else {
            cmd += L" -f rawvideo -pix_fmt yuv444p -";
        }

        PROCESS_INFORMATION pi{};
        const bool ok = dr::spawn_process_with_handles(
            cmd, CREATE_NO_WINDOW, nullptr, write_h, GetStdHandle(STD_ERROR_HANDLE), pi);
        CloseHandle(write_h);
        if (!ok) {
            CloseHandle(read_h);
            return false;
        }
        CloseHandle(pi.hThread);
        pipe_ = read_h;
        proc_ = pi.hProcess;
        return true;
    }

    bool read_next(std::vector<uint8_t>& out_buf) {
        if (!pipe_) return false;
        out_buf.resize(frame_bytes_);
        size_t got = 0;
        while (got < frame_bytes_) {
            DWORD chunk = 0;
            const DWORD want = static_cast<DWORD>(std::min<size_t>(frame_bytes_ - got, 4 * 1024 * 1024));
            if (!ReadFile(pipe_, out_buf.data() + got, want, &chunk, nullptr) || chunk == 0) {
                return false;
            }
            got += chunk;
        }
        return true;
    }

    void close() {
        if (pipe_) { CloseHandle(pipe_); pipe_ = nullptr; }
        if (proc_) {
            if (WaitForSingleObject(proc_, 3000) != WAIT_OBJECT_0) {
                TerminateProcess(proc_, 1);
                WaitForSingleObject(proc_, 2000);
            }
            CloseHandle(proc_);
            proc_ = nullptr;
        }
    }

    uint32_t out_width() const { return out_w_; }
    uint32_t out_height() const { return out_h_; }
    Mode mode() const { return mode_; }

private:
    HANDLE pipe_ = nullptr;
    HANDLE proc_ = nullptr;
    size_t frame_bytes_ = 0;
    uint32_t out_w_ = 0;
    uint32_t out_h_ = 0;
    Mode mode_ = Mode::HalfGray;
};

bool probe_nvenc_444(const std::wstring& ffmpeg, uint32_t width, uint32_t height) {
    std::wstring cmd = L"\"" + ffmpeg + L"\" -nostdin -hide_banner -loglevel error "
                       L"-f lavfi -i color=size=" + std::to_wstring(width) + L"x" + std::to_wstring(height) +
                       L":rate=30,format=yuv444p -frames:v 1 -c:v h264_nvenc -preset p4 -profile:v high444p "
                       L"-rc constqp -qp 12 -f null -";
    STARTUPINFOW si{sizeof(si)};
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        return false;
    }
    CloseHandle(pi.hThread);
    WaitForSingleObject(pi.hProcess, 5000);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    return code == 0;
}

bool stream_copy_micro_clip_mkv(
    const std::wstring& ffmpeg,
    const fs::path& src_mkv,
    int64_t start_pts_ns,
    size_t num_frames,
    std::vector<uint8_t>& out_mkv_bytes) {
    // Nudge seek timestamp +0.5ms past keyframe PTS so FFmpeg input-seek never rounds to the previous GOP.
    wchar_t ss_buf[64]{};
    const double ss_sec = std::max(0.0, static_cast<double>(start_pts_ns + 500000LL) / 1e9);
    std::swprintf(ss_buf, std::size(ss_buf), L"%.6f", ss_sec);

    std::wstring cmd = L"\"" + ffmpeg + L"\" -nostdin -hide_banner -loglevel error";
    if (start_pts_ns > 0) cmd += L" -ss " + std::wstring(ss_buf);
    cmd += L" -i \"" + src_mkv.wstring() + L"\" -frames:v " + std::to_wstring(num_frames) +
           L" -c:v copy -f matroska pipe:1";

    HANDLE read_h = nullptr, write_h = nullptr;
    PROCESS_INFORMATION pi{};
    {
        SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
        if (!CreatePipe(&read_h, &write_h, &sa, 4 * 1024 * 1024)) {
            std::fprintf(stderr, "stream_copy CreatePipe failed (err=%lu)\n", static_cast<unsigned long>(GetLastError()));
            return false;
        }
        SetHandleInformation(read_h, HANDLE_FLAG_INHERIT, 0);

        const bool ok = dr::spawn_process_with_handles(
            cmd, CREATE_NO_WINDOW, nullptr, write_h, GetStdHandle(STD_ERROR_HANDLE), pi);
        CloseHandle(write_h);
        if (!ok) {
            const DWORD err = GetLastError();
            CloseHandle(read_h);
            std::fprintf(stderr, "stream_copy CreateProcessW failed (err=%lu)\n", static_cast<unsigned long>(err));
            return false;
        }
    }
    CloseHandle(pi.hThread);

    out_mkv_bytes.clear();
    out_mkv_bytes.reserve(8 * 1024 * 1024);
    uint8_t chunk[262144];
    DWORD got = 0;
    while (ReadFile(read_h, chunk, sizeof(chunk), &got, nullptr) && got > 0) {
        out_mkv_bytes.insert(out_mkv_bytes.end(), chunk, chunk + got);
    }
    CloseHandle(read_h);

    const DWORD wait_rc = WaitForSingleObject(pi.hProcess, 120000);
    DWORD exit_code = 1;
    if (wait_rc == WAIT_OBJECT_0) {
        GetExitCodeProcess(pi.hProcess, &exit_code);
    } else {
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 5000);
    }
    CloseHandle(pi.hProcess);

    if (wait_rc != WAIT_OBJECT_0 || exit_code != 0 || out_mkv_bytes.empty()) {
        std::fprintf(stderr, "stream_copy failed: start_pts_ns=%lld frames=%zu wait=%lu rc=%lu bytes=%zu\n",
                     static_cast<long long>(start_pts_ns), num_frames,
                     static_cast<unsigned long>(wait_rc), static_cast<unsigned long>(exit_code),
                     out_mkv_bytes.size());
        out_mkv_bytes.clear();
        return false;
    }
    return true;
}

bool encode_micro_clip_mkv_yuv444(
    const std::wstring& ffmpeg,
    const std::vector<const uint8_t*>& yuv_frames,
    uint32_t width,
    uint32_t height,
    uint32_t fps,
    bool use_nvenc,
    std::vector<uint8_t>& out_mkv_bytes) {
    if (yuv_frames.empty()) return false;
    static std::atomic<uint64_t> tmp_seq{0};
    wchar_t tmp_dir[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tmp_dir);
    const fs::path tmp_path = fs::path(tmp_dir) /
        (L"drp_mc_" + std::to_wstring(GetCurrentProcessId()) + L"_" + std::to_wstring(++tmp_seq) + L".mkv");

    std::wstring cmd = L"\"" + ffmpeg + L"\" -nostdin -y -hide_banner -loglevel error "
                       L"-f rawvideo -pixel_format yuv444p -video_size " +
                       std::to_wstring(width) + L"x" + std::to_wstring(height) +
                       L" -framerate " + std::to_wstring(fps) +
                       L" -colorspace bt709 -color_primaries bt709 -color_trc iec61966-2-1 -color_range pc -i pipe:0 ";
    const std::wstring color_tags = L" -colorspace bt709 -color_primaries bt709 -color_trc iec61966-2-1 -color_range pc";
    if (use_nvenc) {
        cmd += L"-c:v h264_nvenc -preset p4 -profile:v high444p -rc constqp -qp 12 -bf 0 -g " +
               std::to_wstring(yuv_frames.size()) + color_tags;
    } else {
        cmd += L"-c:v libx264 -preset superfast -crf 8 -pix_fmt yuv444p -bf 0 -g " +
               std::to_wstring(yuv_frames.size()) +
               L" -x264-params colorprim=bt709:transfer=iec61966-2-1:colormatrix=bt709:fullrange=on" + color_tags;
    }
    cmd += L" \"" + tmp_path.wstring() + L"\"";

    HANDLE read_h = nullptr, write_h = nullptr;
    PROCESS_INFORMATION pi{};
    {
        SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
        if (!CreatePipe(&read_h, &write_h, &sa, 16 * 1024 * 1024)) return false;
        SetHandleInformation(write_h, HANDLE_FLAG_INHERIT, 0);

        const bool ok = dr::spawn_process_with_handles(
            cmd, CREATE_NO_WINDOW, read_h, GetStdHandle(STD_OUTPUT_HANDLE), GetStdHandle(STD_ERROR_HANDLE), pi);
        CloseHandle(read_h);
        if (!ok) {
            CloseHandle(write_h);
            return false;
        }
    }
    CloseHandle(pi.hThread);

    const size_t frame_bytes = static_cast<size_t>(width) * height * 3;
    bool write_ok = true;
    for (const uint8_t* ptr : yuv_frames) {
        size_t sent = 0;
        while (sent < frame_bytes) {
            DWORD written = 0;
            const DWORD chunk = static_cast<DWORD>(std::min<size_t>(frame_bytes - sent, 4 * 1024 * 1024));
            if (!WriteFile(write_h, ptr + sent, chunk, &written, nullptr) || written == 0) {
                write_ok = false;
                break;
            }
            sent += written;
        }
        if (!write_ok) break;
    }
    CloseHandle(write_h);

    const DWORD wait_rc = WaitForSingleObject(pi.hProcess, 120000);
    DWORD exit_code = 1;
    if (wait_rc == WAIT_OBJECT_0) {
        GetExitCodeProcess(pi.hProcess, &exit_code);
    } else {
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 5000);
    }
    CloseHandle(pi.hProcess);

    bool read_ok = false;
    if (write_ok && wait_rc == WAIT_OBJECT_0 && exit_code == 0) {
        std::ifstream in(tmp_path, std::ios::binary | std::ios::ate);
        if (in.is_open()) {
            const auto sz = in.tellg();
            if (sz > 0) {
                out_mkv_bytes.resize(static_cast<size_t>(sz));
                in.seekg(0, std::ios::beg);
                in.read(reinterpret_cast<char*>(out_mkv_bytes.data()), sz);
                read_ok = in.good();
            }
        }
    }
    std::error_code ec;
    fs::remove(tmp_path, ec);
    if (!read_ok) {
        std::fprintf(stderr, "encode_micro_clip failed: write_ok=%d wait=%lu rc=%lu\n",
                     write_ok ? 1 : 0, static_cast<unsigned long>(wait_rc), static_cast<unsigned long>(exit_code));
    }
    return read_ok;
}

template <typename Fn>
void parallel_for(size_t count, unsigned num_threads, Fn&& fn) {
    if (count == 0) return;
    const unsigned threads = std::max(1u, std::min<unsigned>(num_threads, static_cast<unsigned>(count)));
    if (threads == 1) {
        for (size_t i = 0; i < count; ++i) fn(i, 0u);
        return;
    }
    std::atomic<size_t> next{0};
    std::vector<std::thread> pool;
    pool.reserve(threads);
    for (unsigned t = 0; t < threads; ++t) {
        pool.emplace_back([&, t] {
            while (true) {
                const size_t idx = next.fetch_add(1, std::memory_order_relaxed);
                if (idx >= count) break;
                fn(idx, t);
            }
        });
    }
    for (auto& th : pool) th.join();
}

int cmd_inspect(const fs::path& clip_dir, int qc_stride, int fov_pairs, int fov_stride, bool verbose, unsigned threads) {
    ClipInfo info;
    if (!load_clip_info(clip_dir, info)) {
        std::fprintf(stderr, "Failed to load clip metadata from %s\n", clip_dir.string().c_str());
        return 1;
    }
    DrdIndex drd;
    if (!drd.open(info.drd_path)) {
        std::fprintf(stderr, "Failed to index DRD1 file %s\n", info.drd_path.string().c_str());
        return 1;
    }
    if (drd.header().width != info.width || drd.header().height != info.height) {
        std::fprintf(stderr, "Dimension mismatch: clip_meta=%ux%u vs DRD1=%ux%u\n",
                     info.width, info.height, drd.header().width, drd.header().height);
        return 1;
    }
    fov_stride = std::max(1, fov_stride);

    const size_t n_frames = std::min(info.rows.size(), drd.size());
    const bool drd_log16 = drd.is_log16();
    const bool is_rev = drd_log16 ? (drd.header().reserved != 0) : infer_is_reversed_z(info.clear_depth);

    std::vector<size_t> qc_indices;
    for (size_t i = 0; i < n_frames; i += static_cast<size_t>(std::max(1, qc_stride))) qc_indices.push_back(i);

    std::vector<std::pair<size_t, size_t>> pairs;
    if (fov_pairs > 0 && n_frames > static_cast<size_t>(fov_stride) + 2) {
        const size_t span = n_frames - static_cast<size_t>(fov_stride) - 2;
        const int count = std::min<int>(fov_pairs, static_cast<int>(span));
        for (int k = 0; k < count; ++k) {
            const size_t s = 1 + (count > 1 ? (span * static_cast<size_t>(k)) / static_cast<size_t>(count - 1) : 0);
            if (pairs.empty() || pairs.back().first != s) pairs.push_back({s, s + static_cast<size_t>(fov_stride)});
        }
    }

    // Gather all unique depth frame indices needed
    std::vector<size_t> all_idx = qc_indices;
    for (auto [a, b] : pairs) { all_idx.push_back(a); all_idx.push_back(b); }
    std::sort(all_idx.begin(), all_idx.end());
    all_idx.erase(std::unique(all_idx.begin(), all_idx.end()), all_idx.end());

    // Read compressed blobs sequentially, then decompress + QC + disparity in parallel
    std::vector<std::vector<uint8_t>> blobs(all_idx.size());
    {
        std::ifstream in(info.drd_path, std::ios::binary);
        for (size_t k = 0; k < all_idx.size(); ++k) drd.read_compressed(in, all_idx[k], blobs[k]);
    }
    std::vector<FrameQcResult> qc_res(all_idx.size());
    std::vector<std::vector<float>> disps(all_idx.size());
    std::vector<ZSTD_DCtx*> dctxs(threads);
    std::vector<std::vector<uint8_t>> shuf_scratch(threads);
    for (unsigned t = 0; t < threads; ++t) dctxs[t] = ZSTD_createDCtx();

    const uint32_t half_w = std::max(1u, info.width / 2);
    const uint32_t half_h = std::max(1u, info.height / 2);
    std::atomic<bool> decomp_failed{false};
    parallel_for(all_idx.size(), threads, [&](size_t k, unsigned tid) {
        if (!DrdIndex::decompress_shuf(dctxs[tid], blobs[k], info.width, info.height, drd_log16 ? 2u : 4u, shuf_scratch[tid])) {
            decomp_failed.store(true, std::memory_order_relaxed);
            return;
        }
        const size_t fidx = all_idx[k];
        bool need_disp = false;
        for (auto [a, b] : pairs) if (a == fidx || b == fidx) { need_disp = true; break; }
        if (need_disp) disps[k].resize(static_cast<size_t>(half_w) * half_h);
        qc_res[k] = drd_log16
            ? qc_and_disp_from_shuf2_log16(
                  shuf_scratch[tid].data(), info.width, info.height,
                  need_disp ? disps[k].data() : nullptr)
            : convert_shuf4_to_shuf2_log16_and_qc(
                  shuf_scratch[tid].data(), info.width, info.height, info.clear_depth, true,
                  nullptr, nullptr, need_disp ? disps[k].data() : nullptr);
    });
    for (auto* d : dctxs) ZSTD_freeDCtx(d);
    if (decomp_failed.load(std::memory_order_relaxed)) {
        std::fprintf(stderr, "Failed to decompress one or more DRD1 frames in %s\n", info.drd_path.string().c_str());
        return 1;
    }

    auto find_slot = [&](size_t fidx) -> size_t {
        auto it = std::lower_bound(all_idx.begin(), all_idx.end(), fidx);
        return static_cast<size_t>(it - all_idx.begin());
    };

    int qc_pass = 0, qc_fail = 0;
    for (size_t fidx : qc_indices) {
        if (qc_res[find_slot(fidx)].passed) ++qc_pass; else ++qc_fail;
    }

    // Stream needed half-res gray frames once from MKV (640 FPS vs 267 FPS RGBA)
    std::vector<GrayPyramid> pyrs(all_idx.size());
    if (!pairs.empty()) {
        const size_t max_need = pairs.back().second + 1;
        MkvFrameReader reader;
        if (!reader.open(find_ffmpeg_exe(), info.mkv_path, info.width, info.height, MkvFrameReader::Mode::HalfGray, max_need)) {
            std::fprintf(stderr, "Failed to open MKV via ffmpeg.\n");
            return 1;
        }
        std::vector<uint8_t> frame_buf;
        for (size_t i = 0; i < max_need; ++i) {
            if (!reader.read_next(frame_buf)) break;
            for (auto [a, b] : pairs) {
                if (a == i || b == i) {
                    const size_t slot = find_slot(i);
                    if (!pyrs[slot].valid()) {
                        pyrs[slot] = build_gray_pyramid_from_half_u8(frame_buf.data(), static_cast<int>(reader.out_width()), static_cast<int>(reader.out_height()));
                    }
                    break;
                }
            }
        }
    }

    // Solve FOV pairs in parallel across all CPU cores using cached pyramids + half-res disparity
    std::vector<PairFovEstimate> ests(pairs.size());
    parallel_for(pairs.size(), threads, [&](size_t k, unsigned) {
        const size_t sa = find_slot(pairs[k].first);
        const size_t sb = find_slot(pairs[k].second);
        if (pyrs[sa].valid() && pyrs[sb].valid() && !disps[sa].empty() && !disps[sb].empty()) {
            ests[k] = solve_pair_fov_from_pyramids(
                pyrs[sa], disps[sa].data(), pyrs[sb], disps[sb].data(),
                static_cast<int>(info.width), static_cast<int>(info.height),
                static_cast<int>(half_w), static_cast<int>(half_h),
                true, static_cast<uint32_t>(k));
        }
    });

    const double dur = (n_frames > 1 && info.rows[0].qpc_freq > 0)
        ? static_cast<double>(info.rows[n_frames - 1].qpc - info.rows[0].qpc) / static_cast<double>(info.rows[0].qpc_freq)
        : 0.0;
    const uint64_t gf = (n_frames > 1) ? (info.rows[n_frames - 1].capture_frame_idx - info.rows[0].capture_frame_idx) : 0;
    std::vector<double> dts;
    for (size_t i = 1; i < n_frames; ++i) dts.push_back(info.rows[i].delta_ms);
    std::sort(dts.begin(), dts.end());
    const double p50 = dts.empty() ? 0.0 : dts[dts.size() / 2];
    const double p99 = dts.empty() ? 0.0 : dts[(dts.size() * 99) / 100];
    const double dmax = dts.empty() ? 0.0 : dts.back();

    std::printf("Clip: %s\n", clip_dir.filename().string().c_str());
    std::printf("  Game: %s (%s) | %ux%u | %s (clear=%.4g)\n",
                info.game_exe.c_str(), info.backend.c_str(), info.width, info.height,
                is_rev ? "Reversed-Z" : "Forward-Z", info.clear_depth);
    std::printf("  Frames: %zu (%.2fs) | rec=%.2f fps | game=%.1f fps | drops=%llu\n",
                n_frames, dur, dur > 0 ? (n_frames - 1) / dur : 0.0, dur > 0 ? gf / dur : 0.0,
                static_cast<unsigned long long>(info.frames_dropped));
    std::printf("  delta_ms: p50=%.2f p99=%.2f max=%.2f\n", p50, p99, dmax);
    std::printf("  QC sampled (stride=%d): %d passed, %d rejected\n", qc_stride, qc_pass, qc_fail);

    std::vector<std::pair<double, double>> confident;
    for (size_t k = 0; k < ests.size(); ++k) {
        const auto& e = ests[k];
        if (verbose) {
            std::printf("    pair (%zu->%zu): fov_y=%s conf=%.2f inl=%d/%d rmse=%.2fpx b=%.5f (%s)\n",
                        pairs[k].first, pairs[k].second,
                        e.has_fov ? std::to_string(e.fov_y_deg).substr(0, 6).c_str() : "None",
                        e.confidence, e.inliers, e.total_tracks, e.reproj_rmse_px, e.far_shift_b, e.reason.c_str());
        }
        if (e.has_fov && e.confidence > 0.1) confident.push_back({e.fov_y_deg, e.confidence});
    }
    if (!confident.empty()) {
        std::sort(confident.begin(), confident.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        double wsum = 0.0;
        for (const auto& [v, w] : confident) wsum += w;
        double acc = 0.0, med_fov = confident.back().first;
        for (const auto& [v, w] : confident) { acc += w; if (acc >= 0.5 * wsum) { med_fov = v; break; } }
        const double aspect = static_cast<double>(info.width) / static_cast<double>(info.height);
        const double hfov = 2.0 * std::atan(std::tan(med_fov * kPi / 360.0) * aspect) * (180.0 / kPi);
        std::printf("  FOV solver (%zu/%zu confident pairs): fov_y=%.2f deg (fov_x=%.2f deg @ %u:%u), mean_conf=%.2f\n",
                    confident.size(), ests.size(), med_fov, hfov, info.width, info.height, wsum / confident.size());
    } else {
        std::printf("  FOV solver: 0/%zu confident pairs\n", ests.size());
    }
    return 0;
}

std::string sanitize_game_id(std::string_view game_exe) {
    // Strip path components & trailing .exe, keep only safe lowercase [a-z0-9_-] to prevent path traversal.
    const size_t slash = game_exe.find_last_of("\\/");
    if (slash != std::string_view::npos) game_exe.remove_prefix(slash + 1);
    if (game_exe.size() > 4) {
        const std::string_view tail = game_exe.substr(game_exe.size() - 4);
        if ((tail[0] == '.') &&
            (tail[1] == 'e' || tail[1] == 'E') &&
            (tail[2] == 'x' || tail[2] == 'X') &&
            (tail[3] == 'e' || tail[3] == 'E')) {
            game_exe.remove_suffix(4);
        }
    }
    std::string out;
    out.reserve(std::min<size_t>(game_exe.size(), 64));
    for (char c : game_exe) {
        if (out.size() >= 64) break;
        const unsigned char u = static_cast<unsigned char>(c);
        if (u >= 'A' && u <= 'Z') out.push_back(static_cast<char>(u - 'A' + 'a'));
        else if ((u >= 'a' && u <= 'z') || (u >= '0' && u <= '9') || u == '_' || u == '-') out.push_back(c);
        else if (!out.empty() && out.back() != '_') out.push_back('_');
    }
    while (!out.empty() && out.back() == '_') out.pop_back();
    return out.empty() ? "unknown" : out;
}

struct ShardState {
    fs::path root_dir;
    fs::path out_dir;
    std::string active_game;
    uint64_t max_bytes = 384ULL * 1024 * 1024;
    uint32_t index = 0;
    TarWriter tar;
    std::vector<fs::path> written_shards;

    bool switch_game(std::string_view game_exe) {
        const std::string gid = sanitize_game_id(game_exe);
        if (gid == active_game && !out_dir.empty()) return true;
        if (tar.is_open() && !tar.close()) return false;
        active_game = gid;
        index = 0;
        out_dir = root_dir / gid;
        std::error_code ec;
        fs::create_directories(out_dir, ec);
        return !ec;
    }

    bool ensure_open() {
        if (tar.is_open() && tar.bytes_written() >= max_bytes) {
            if (!tar.close()) return false;
            ++index;
        }
        if (!tar.is_open()) {
            fs::path p;
            while (true) {
                char name[64]{};
                std::snprintf(name, sizeof(name), "shard_%05u.tar", index);
                p = out_dir / name;
                if (!fs::exists(p)) break;
                ++index;
            }
            if (!tar.open(p.string())) return false;
            written_shards.push_back(p);
        }
        return true;
    }
};

// Cooperatively pauses packing while depth_recorder is actively recording (must never be called while holding a mutex).
void wait_if_paused(HANDLE resume_ev, const std::atomic<bool>* stop_flag = nullptr) {
    if (!resume_ev) return;
    while (WaitForSingleObject(resume_ev, 50) == WAIT_TIMEOUT) {
        if (stop_flag && stop_flag->load(std::memory_order_acquire)) break;
    }
}

int pack_one_clip(
    const fs::path& clip_dir,
    ShardState& shard,
    const std::wstring& ffmpeg,
    bool use_nvenc,
    int clip_len,
    int clip_stride,
    int zstd_level,
    int fov_step,
    bool mask_post_clear,
    int max_windows,
    unsigned threads,
    HANDLE resume_ev = nullptr) {
    const auto t_start = std::chrono::steady_clock::now();
    ClipInfo info;
    if (!load_clip_info(clip_dir, info)) {
        std::fprintf(stderr, "Skip %s: failed to load metadata\n", clip_dir.string().c_str());
        return 1;
    }
    DrdIndex drd;
    if (!drd.open(info.drd_path)) {
        std::fprintf(stderr, "Skip %s: failed to open DRD1\n", clip_dir.string().c_str());
        return 1;
    }
    if (drd.header().width != info.width || drd.header().height != info.height) {
        std::fprintf(stderr, "Skip %s: dimension mismatch clip_meta=%ux%u vs DRD1=%ux%u\n",
                     clip_dir.string().c_str(), info.width, info.height, drd.header().width, drd.header().height);
        return 1;
    }
    if (!shard.switch_game(info.game_exe)) {
        std::fprintf(stderr, "Skip %s: failed to prepare per-game shard directory\n", clip_dir.string().c_str());
        return 1;
    }

    const size_t n_frames = std::min(info.rows.size(), drd.size());
    const size_t pixels = static_cast<size_t>(info.width) * info.height;
    const uint32_t half_w = std::max(1u, info.width / 2);
    const uint32_t half_h = std::max(1u, info.height / 2);
    const size_t half_pixels = static_cast<size_t>(half_w) * half_h;
    const double nominal_dt = 1000.0 / std::max<double>(info.target_fps, 1.0);
    const double max_dt = nominal_dt * 2.5;
    const bool drd_log16 = drd.is_log16();
    const bool is_rev = drd_log16 ? (drd.header().reserved != 0) : infer_is_reversed_z(info.clear_depth);

    const size_t max_stream = (max_windows > 0)
        ? std::min(n_frames, static_cast<size_t>(max_windows - 1) * static_cast<size_t>(clip_stride) + static_cast<size_t>(clip_len))
        : n_frames;

    // Scan MKV keyframes & exact PTS (~10 ms): enables zero-reencode stream-copy + 640 FPS half-gray decode!
    MkvKeyframeIndex mkv_idx;
    const bool have_mkv_idx = mkv_idx.open(info.mkv_path);
    const bool stream_copy_mode =
        have_mkv_idx && (clip_stride % clip_len == 0) && mkv_idx.supports_stream_copy(clip_len, max_stream);

    // Pre-create per-thread ZSTD_DCtx + 8.3 MB scratch once (eliminates per-frame VirtualAlloc page faults).
    std::vector<ZSTD_DCtx*> dctxs(threads);
    std::vector<std::vector<uint8_t>> shuf_scratch(threads);
    for (unsigned t = 0; t < threads; ++t) {
        dctxs[t] = ZSTD_createDCtx();
        shuf_scratch[t].resize(pixels * 4);
    }

    MkvFrameReader mkv_reader;
    const auto mkv_mode = stream_copy_mode ? MkvFrameReader::Mode::HalfGray : MkvFrameReader::Mode::Yuv444p;
    if (!mkv_reader.open(ffmpeg, info.mkv_path, info.width, info.height, mkv_mode, max_stream)) {
        std::fprintf(stderr, "Failed to open MKV stream for %s\n", clip_dir.string().c_str());
        for (auto* d : dctxs) ZSTD_freeDCtx(d);
        return 1;
    }

    struct BufferedFrame {
        size_t idx = 0;
        std::vector<uint8_t> color_buf; // HalfGray (0.52 MB) in stream-copy mode, Yuv444p (6.22 MB) in fallback mode
        std::vector<uint8_t> drd_blob;
        std::vector<uint8_t> u16_lo;    // Pre-shuffled byte-plane 0 (2.07 MB)
        std::vector<uint8_t> u16_hi;    // Pre-shuffled byte-plane 1 (2.07 MB)
        std::vector<float> disp_half;   // Half-res disparity (2.07 MB), populated only when needed
        FrameQcResult qc{};
    };

    // Reusable frame buffer pool eliminates Windows kernel zero-page faults across the entire clip.
    std::mutex pool_mtx;
    std::vector<BufferedFrame> frame_pool;
    auto acquire_frame = [&]() -> BufferedFrame {
        std::lock_guard lk(pool_mtx);
        if (!frame_pool.empty()) {
            BufferedFrame f = std::move(frame_pool.back());
            frame_pool.pop_back();
            return f;
        }
        return BufferedFrame{};
    };
    auto release_frame = [&](BufferedFrame&& f) {
        std::lock_guard lk(pool_mtx);
        if (frame_pool.size() < static_cast<size_t>(clip_len) * 8) {
            frame_pool.push_back(std::move(f));
        }
    };

    // Async prefetch thread overlaps MKV decode + DRD file read with AVX2 log16 & FOV solving.
    std::mutex pf_mtx;
    std::condition_variable pf_cv;
    std::deque<std::vector<BufferedFrame>> pf_queue;
    bool pf_done = false;
    std::atomic<bool> pf_stop{false};
    std::thread prefetch_thread([&] {
        std::ifstream drd_in(info.drd_path, std::ios::binary);
        size_t cur = 0;
        while (cur < max_stream && !pf_stop.load(std::memory_order_relaxed)) {
            const size_t batch_n = std::min(static_cast<size_t>(clip_len), max_stream - cur);
            std::vector<BufferedFrame> batch;
            batch.reserve(batch_n);
            for (size_t k = 0; k < batch_n; ++k) {
                wait_if_paused(resume_ev, &pf_stop);
                if (pf_stop.load(std::memory_order_relaxed)) break;
                BufferedFrame fr = acquire_frame();
                fr.idx = cur + k;
                if (!mkv_reader.read_next(fr.color_buf) || !drd.read_compressed(drd_in, fr.idx, fr.drd_blob)) {
                    release_frame(std::move(fr));
                    cur = max_stream;
                    break;
                }
                batch.push_back(std::move(fr));
            }
            if (batch.empty()) break;
            cur += batch.size();
            {
                std::unique_lock lk(pf_mtx);
                pf_cv.wait(lk, [&] { return pf_queue.size() < 2 || pf_stop.load(std::memory_order_relaxed); });
                if (pf_stop.load(std::memory_order_relaxed)) {
                    for (auto& fr : batch) release_frame(std::move(fr));
                    break;
                }
                pf_queue.push_back(std::move(batch));
            }
            pf_cv.notify_all();
        }
        {
            std::lock_guard lk(pf_mtx);
            pf_done = true;
        }
        pf_cv.notify_all();
    });

    auto stop_prefetch = [&] {
        pf_stop.store(true, std::memory_order_release);
        pf_cv.notify_all();
        mkv_reader.close();
        if (prefetch_thread.joinable()) prefetch_thread.join();
    };

    std::vector<BufferedFrame> run_buf;
    run_buf.reserve(static_cast<size_t>(clip_len) * 2);

    size_t packed_windows = 0;
    size_t qc_rejected = 0;
    std::unordered_map<std::string, size_t> qc_reasons;
    std::atomic<size_t> enc_done_windows{0};
    std::atomic<size_t> progress_cursor{0};
    std::atomic<size_t> progress_queued{0};
    std::atomic<bool> reading_done{false};
    std::atomic<uint64_t> tot_depth_bytes{0};
    std::atomic<uint64_t> tot_color_bytes{0};
    double t_read_s = 0.0, t_drd_s = 0.0, t_fov_s = 0.0;

    std::mutex prog_mtx;
    auto emit_progress = [&](bool finished = false) {
        std::lock_guard lk(prog_mtx);
        const size_t done_f = progress_cursor.load(std::memory_order_relaxed);
        const size_t q_wins = progress_queued.load(std::memory_order_relaxed);
        const size_t e_wins = enc_done_windows.load(std::memory_order_relaxed);
        int pct = 0;
        if (finished) {
            pct = 100;
        } else if (reading_done.load(std::memory_order_relaxed)) {
            pct = q_wins ? static_cast<int>(std::min<size_t>(99, 75 + (e_wins * 25) / q_wins)) : 99;
        } else if (max_stream > 0) {
            const double rf = std::min(1.0, static_cast<double>(done_f) / static_cast<double>(max_stream));
            const double ef = q_wins ? std::min(1.0, static_cast<double>(e_wins) / static_cast<double>(q_wins)) : 0.0;
            pct = std::clamp(static_cast<int>(std::lround(rf * 75.0 + ef * 20.0)), 0, 99);
        }
        std::printf("PROGRESS %d %zu %zu %zu %zu\n", pct, e_wins, q_wins, done_f, max_stream);
        std::fflush(stdout);
    };
    emit_progress(false);

    // 3-worker async encode pool overlaps Zstd depth compression + MKV stream-copy/NVENC + Tar I/O.
    struct EncJob {
        std::vector<BufferedFrame> frames;
        std::vector<double> fovs;
        std::vector<bool> has_fov;
        std::vector<double> confs;
        double b_med = 0.0;
        size_t win_idx = 0;
        bool use_stream_copy = false;
        int64_t start_pts_ns = 0;
    };
    constexpr size_t kEncWorkers = 3;
    std::mutex q_mtx, tar_mtx;
    std::condition_variable q_cv;
    std::deque<EncJob> enc_queue;
    bool enc_stop = false;
    std::atomic<bool> enc_ok{true};
    std::vector<std::thread> enc_workers;
    enc_workers.reserve(kEncWorkers);
    for (size_t wi = 0; wi < kEncWorkers; ++wi) {
        enc_workers.emplace_back([&, clip_len, zstd_level, use_nvenc, is_rev] {
            ZSTD_CCtx* w_cctx = ZSTD_createCCtx();
            ZSTD_CCtx_setParameter(w_cctx, ZSTD_c_compressionLevel, zstd_level);
            ZSTD_CCtx_setParameter(w_cctx, ZSTD_c_nbWorkers, 2);
            std::vector<uint8_t> shuf_buf;
            std::vector<uint8_t> comp_buf;
            while (true) {
                EncJob job;
                {
                    std::unique_lock lk(q_mtx);
                    q_cv.wait(lk, [&] { return !enc_queue.empty() || enc_stop; });
                    if (enc_queue.empty()) break;
                    job = std::move(enc_queue.front());
                    enc_queue.pop_front();
                }
                q_cv.notify_all();
                if (!enc_ok.load(std::memory_order_relaxed)) {
                    for (auto& f : job.frames) release_frame(std::move(f));
                    continue;
                }
                wait_if_paused(resume_ev);

                const size_t W = job.frames.size();
                std::vector<uint8_t> color_blob;
                bool color_ok = false;
                std::thread color_thread([&] {
                    if (job.use_stream_copy) {
                        color_ok = stream_copy_micro_clip_mkv(ffmpeg, info.mkv_path, job.start_pts_ns, W, color_blob);
                    } else {
                        const size_t yuv_bytes = pixels * 3;
                        bool bufs_valid = true;
                        std::vector<const uint8_t*> yuv_ptrs(W);
                        for (size_t k = 0; k < W; ++k) {
                            if (job.frames[k].color_buf.size() < yuv_bytes) { bufs_valid = false; break; }
                            yuv_ptrs[k] = job.frames[k].color_buf.data();
                        }
                        color_ok = bufs_valid &&
                            encode_micro_clip_mkv_yuv444(ffmpeg, yuv_ptrs, info.width, info.height, info.target_fps, use_nvenc, color_blob);
                    }
                });

                // Planes u16_lo and u16_hi are already pre-shuffled by the fused AVX2 pass — straight memcpy!
                const size_t total_u16 = W * pixels;
                const size_t raw_u16_bytes = total_u16 * 2;
                shuf_buf.resize(raw_u16_bytes);
                uint8_t* p0 = shuf_buf.data();
                uint8_t* p1 = shuf_buf.data() + total_u16;
                for (size_t k = 0; k < W; ++k) {
                    std::memcpy(p0 + k * pixels, job.frames[k].u16_lo.data(), pixels);
                    std::memcpy(p1 + k * pixels, job.frames[k].u16_hi.data(), pixels);
                }
                comp_buf.resize(ZSTD_compressBound(raw_u16_bytes));
                const size_t csize = ZSTD_compress2(w_cctx, comp_buf.data(), comp_buf.size(),
                                                    shuf_buf.data(), raw_u16_bytes);
                color_thread.join();

                // Save metadata indices before returning frame buffers to the reusable pool.
                std::vector<size_t> f_indices(W);
                for (size_t k = 0; k < W; ++k) f_indices[k] = job.frames[k].idx;
                for (auto& f : job.frames) release_frame(std::move(f));
                job.frames.clear();

                if (!color_ok || ZSTD_isError(csize)) {
                    if (!color_ok) {
                        std::fprintf(stderr, "Worker failed on micro-clip %zu: color %s failed\n",
                                     job.win_idx, job.use_stream_copy ? "stream_copy" : "encode");
                    } else {
                        std::fprintf(stderr, "Worker failed on micro-clip %zu: zstd error: %s\n",
                                     job.win_idx, ZSTD_getErrorName(csize));
                    }
                    enc_ok.store(false, std::memory_order_release);
                    continue;
                }

                std::ostringstream js;
                js << "{\n"
                   << "  \"schema_version\": 1,\n"
                   << "  \"source_clip\": \"" << clip_dir.filename().string() << "\",\n"
                   << "  \"game_exe\": \"" << info.game_exe << "\",\n"
                   << "  \"backend\": \"" << info.backend << "\",\n"
                   << "  \"width\": " << info.width << ",\n"
                   << "  \"height\": " << info.height << ",\n"
                   << "  \"num_frames\": " << W << ",\n"
                   << "  \"target_fps\": " << info.target_fps << ",\n"
                   << "  \"reversed_z_source\": " << (is_rev ? "true" : "false") << ",\n"
                   << "  \"log16_eps\": 1e-6,\n"
                   << "  \"log16_sky\": 0,\n"
                   << "  \"log16_invalid\": 65535,\n"
                   << "  \"source_frame_indices\": [";
                for (size_t k = 0; k < W; ++k) js << (k ? ", " : "") << f_indices[k];
                js << "],\n  \"delta_ms\": [";
                for (size_t k = 0; k < W; ++k) {
                    char num[32]{};
                    std::snprintf(num, sizeof(num), "%.3f", info.rows[f_indices[k]].delta_ms);
                    js << (k ? ", " : "") << num;
                }
                js << "],\n  \"per_frame_fov_y_deg\": [";
                for (size_t k = 0; k < W; ++k) {
                    if (k) js << ", ";
                    if (job.has_fov[k]) {
                        char num[32]{};
                        std::snprintf(num, sizeof(num), "%.3f", job.fovs[k]);
                        js << num;
                    } else {
                        js << "null";
                    }
                }
                js << "],\n  \"per_frame_fov_conf\": [";
                for (size_t k = 0; k < W; ++k) {
                    char num[32]{};
                    std::snprintf(num, sizeof(num), "%.3f", job.confs[k]);
                    js << (k ? ", " : "") << num;
                }
                char bbuf[32]{};
                std::snprintf(bbuf, sizeof(bbuf), "%.6f", job.b_med);
                js << "],\n  \"far_shift_b_median\": " << bbuf << "\n}\n";
                const std::string meta_str = js.str();

                char key[160]{};
                std::snprintf(key, sizeof(key), "%s_w%04zu", clip_dir.filename().string().c_str(), job.win_idx);
                const std::string ks(key);

                {
                    std::lock_guard tlk(tar_mtx);
                    if (!enc_ok.load(std::memory_order_acquire)) continue;
                    if (!shard.ensure_open() ||
                        !shard.tar.add_file(ks + ".color.mkv", color_blob.data(), color_blob.size()) ||
                        !shard.tar.add_file(ks + ".depth.u16.zst", comp_buf.data(), csize) ||
                        !shard.tar.add_file(ks + ".json", meta_str.data(), meta_str.size())) {
                        std::fprintf(stderr, "Worker failed on micro-clip %zu: shard tar write failed\n", job.win_idx);
                        enc_ok.store(false, std::memory_order_release);
                        continue;
                    }
                }
                tot_color_bytes.fetch_add(color_blob.size(), std::memory_order_relaxed);
                tot_depth_bytes.fetch_add(csize, std::memory_order_relaxed);
                enc_done_windows.fetch_add(1, std::memory_order_relaxed);
                emit_progress(false);
            }
            ZSTD_freeCCtx(w_cctx);
        });
    }

    auto finish_bg_enc = [&]() -> bool {
        {
            std::lock_guard lk(q_mtx);
            enc_stop = true;
        }
        q_cv.notify_all();
        for (auto& w : enc_workers) if (w.joinable()) w.join();
        return enc_ok.load(std::memory_order_acquire);
    };

    auto flush_window = [&](size_t start_pos) -> bool {
        const size_t W = static_cast<size_t>(clip_len);
        const auto tf0 = std::chrono::steady_clock::now();
        std::vector<size_t> solve_ks;
        std::vector<uint8_t> need_pyr(W, 0);
        for (size_t k = 0; k < W; k += static_cast<size_t>(fov_step)) {
            solve_ks.push_back(k);
            size_t a = k;
            size_t b = std::min(k + static_cast<size_t>(fov_step), W - 1);
            if (a == b) a = (k >= static_cast<size_t>(fov_step)) ? (k - static_cast<size_t>(fov_step)) : 0;
            need_pyr[a] = 1;
            need_pyr[b] = 1;
        }
        std::vector<size_t> unique_pyr_ks;
        for (size_t k = 0; k < W; ++k) if (need_pyr[k]) unique_pyr_ks.push_back(k);

        // Build each frame's 4-level grayscale pyramid ONCE instead of twice across overlapping pairs.
        wait_if_paused(resume_ev);
        std::vector<GrayPyramid> pyrs(W);
        parallel_for(unique_pyr_ks.size(), threads, [&](size_t ui, unsigned) {
            const size_t k = unique_pyr_ks[ui];
            const auto& fr = run_buf[start_pos + k];
            if (stream_copy_mode) {
                pyrs[k] = build_gray_pyramid_from_half_u8(fr.color_buf.data(), static_cast<int>(half_w), static_cast<int>(half_h));
            } else {
                pyrs[k] = build_gray_pyramid_from_y_plane(fr.color_buf.data(), static_cast<int>(info.width), static_cast<int>(info.height));
            }
        });

        wait_if_paused(resume_ev);
        std::vector<PairFovEstimate> ests(W);
        parallel_for(solve_ks.size(), threads, [&](size_t si, unsigned) {
            const size_t k = solve_ks[si];
            size_t a = k;
            size_t b = std::min(k + static_cast<size_t>(fov_step), W - 1);
            if (a == b) a = (k >= static_cast<size_t>(fov_step)) ? (k - static_cast<size_t>(fov_step)) : 0;
            const auto& fa = run_buf[start_pos + a];
            const auto& fb = run_buf[start_pos + b];
            ests[k] = solve_pair_fov_from_pyramids(
                pyrs[a], fa.disp_half.data(), pyrs[b], fb.disp_half.data(),
                static_cast<int>(info.width), static_cast<int>(info.height),
                static_cast<int>(half_w), static_cast<int>(half_h),
                true, static_cast<uint32_t>(k));
        });

        EncJob job;
        smooth_segment_fov(ests, job.fovs, job.has_fov, job.confs);
        std::vector<double> bs;
        bs.reserve(solve_ks.size());
        for (size_t k : solve_ks) bs.push_back(ests[k].far_shift_b);
        std::sort(bs.begin(), bs.end());
        job.b_med = bs.empty() ? 0.0 : bs[bs.size() / 2];
        job.win_idx = packed_windows++;
        job.use_stream_copy = stream_copy_mode && mkv_idx.is_keyframe(run_buf[start_pos].idx);
        job.start_pts_ns = mkv_idx.pts_ns(run_buf[start_pos].idx);
        progress_queued.store(packed_windows, std::memory_order_relaxed);
        t_fov_s += std::chrono::duration<double>(std::chrono::steady_clock::now() - tf0).count();

        if (!enc_ok.load(std::memory_order_acquire)) return false;

        job.frames.resize(W);
        for (size_t k = 0; k < W; ++k) {
            if (clip_stride >= clip_len) {
                job.frames[k] = std::move(run_buf[start_pos + k]);
            } else {
                job.frames[k] = acquire_frame();
                job.frames[k].idx = run_buf[start_pos + k].idx;
                if (!job.use_stream_copy) job.frames[k].color_buf = run_buf[start_pos + k].color_buf;
                job.frames[k].u16_lo = run_buf[start_pos + k].u16_lo;
                job.frames[k].u16_hi = run_buf[start_pos + k].u16_hi;
            }
        }

        {
            std::unique_lock lk(q_mtx);
            q_cv.wait(lk, [&] { return enc_queue.size() < kEncWorkers || !enc_ok.load(std::memory_order_relaxed); });
            if (!enc_ok.load(std::memory_order_acquire)) {
                for (auto& f : job.frames) release_frame(std::move(f));
                return false;
            }
            enc_queue.push_back(std::move(job));
        }
        q_cv.notify_one();
        return true;
    };

    // Drain prefetched batches while overlapping MKV+DRD I/O with fused AVX2 log16 + cached FOV
    size_t cursor = 0;
    while (true) {
        if (max_windows > 0 && static_cast<int>(packed_windows) >= max_windows) break;
        std::vector<BufferedFrame> incoming;
        const auto tr0 = std::chrono::steady_clock::now();
        {
            std::unique_lock lk(pf_mtx);
            pf_cv.wait(lk, [&] { return !pf_queue.empty() || pf_done; });
            if (pf_queue.empty()) break;
            incoming = std::move(pf_queue.front());
            pf_queue.pop_front();
        }
        pf_cv.notify_all();
        t_read_s += std::chrono::duration<double>(std::chrono::steady_clock::now() - tr0).count();

        cursor += incoming.size();
        progress_cursor.store(cursor, std::memory_order_relaxed);
        emit_progress(false);

        // Parallel fused ZSTD decompress + log16 + QC + half-res disparity
        wait_if_paused(resume_ev);
        const auto td0 = std::chrono::steady_clock::now();
        parallel_for(incoming.size(), threads, [&](size_t k, unsigned tid) {
            if (!DrdIndex::decompress_shuf(dctxs[tid], incoming[k].drd_blob, info.width, info.height, drd_log16 ? 2u : 4u, shuf_scratch[tid])) {
                incoming[k].qc.passed = false;
                return;
            }
            incoming[k].u16_lo.resize(pixels);
            incoming[k].u16_hi.resize(pixels);
            incoming[k].disp_half.resize(half_pixels);
            if (drd_log16) {
                std::memcpy(incoming[k].u16_lo.data(), shuf_scratch[tid].data(), pixels);
                std::memcpy(incoming[k].u16_hi.data(), shuf_scratch[tid].data() + pixels, pixels);
                incoming[k].qc = qc_and_disp_from_shuf2_log16(
                    shuf_scratch[tid].data(), info.width, info.height, incoming[k].disp_half.data());
            } else {
                incoming[k].qc = convert_shuf4_to_shuf2_log16_and_qc(
                    shuf_scratch[tid].data(), info.width, info.height, info.clear_depth, mask_post_clear,
                    incoming[k].u16_lo.data(), incoming[k].u16_hi.data(), incoming[k].disp_half.data());
            }
            if (incoming[k].qc.passed) {
                const uint32_t lw = stream_copy_mode ? half_w : info.width;
                const uint32_t lh = stream_copy_mode ? half_h : info.height;
                if (incoming[k].color_buf.size() >= static_cast<size_t>(lw) * lh) {
                    const char* rgb_reason = nullptr;
                    if (!check_luma_qc(incoming[k].color_buf.data(), lw, lh, &rgb_reason)) {
                        incoming[k].qc.passed = false;
                        incoming[k].qc.reason = rgb_reason;
                    }
                }
            }
        });
        t_drd_s += std::chrono::duration<double>(std::chrono::steady_clock::now() - td0).count();

        auto clear_run = [&] {
            for (auto& f : run_buf) release_frame(std::move(f));
            run_buf.clear();
        };

        for (auto& fr : incoming) {
            if (!fr.qc.passed) {
                ++qc_rejected;
                if (fr.qc.reason) ++qc_reasons[fr.qc.reason];
                clear_run();
                release_frame(std::move(fr));
                continue;
            }
            const auto& row = info.rows[fr.idx];
            if (!run_buf.empty() &&
                (row.dropped_since_prev > 0 || !std::isfinite(row.delta_ms) || row.delta_ms < 0.0 || row.delta_ms > max_dt)) {
                clear_run();
            }
            // In stream-copy mode, align the start of a new clean run to a keyframe (loses <=47f after a menu/drop,
            // guaranteeing 100% zero-reencode single-generation video quality).
            if (stream_copy_mode && run_buf.empty() && !mkv_idx.is_keyframe(fr.idx)) {
                release_frame(std::move(fr));
                continue;
            }
            run_buf.push_back(std::move(fr));

            while (run_buf.size() >= static_cast<size_t>(clip_len)) {
                if (stream_copy_mode && !mkv_idx.is_keyframe(run_buf[0].idx)) {
                    release_frame(std::move(run_buf[0]));
                    run_buf.erase(run_buf.begin());
                    continue;
                }
                if (!flush_window(0)) {
                    std::fprintf(stderr, "Error writing micro-clip %zu for %s\n", packed_windows, clip_dir.string().c_str());
                    stop_prefetch();
                    finish_bg_enc();
                    for (auto* d : dctxs) ZSTD_freeDCtx(d);
                    return 1;
                }
                const size_t erase_n = std::min(static_cast<size_t>(clip_stride), run_buf.size());
                if (clip_stride < clip_len) {
                    for (size_t e = 0; e < erase_n; ++e) release_frame(std::move(run_buf[e]));
                }
                run_buf.erase(run_buf.begin(), run_buf.begin() + static_cast<std::ptrdiff_t>(erase_n));
                if (max_windows > 0 && static_cast<int>(packed_windows) >= max_windows) break;
            }
            if (max_windows > 0 && static_cast<int>(packed_windows) >= max_windows) break;
        }
    }

    stop_prefetch();
    for (auto& f : run_buf) release_frame(std::move(f));
    run_buf.clear();
    reading_done.store(true, std::memory_order_relaxed);
    emit_progress(false);
    const bool final_ok = finish_bg_enc();
    for (auto* d : dctxs) ZSTD_freeDCtx(d);
    if (!final_ok) return 1;
    emit_progress(true);

    const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - t_start).count();
    const size_t packed_frames = packed_windows * static_cast<size_t>(clip_len);
    const double fps_eff = elapsed > 0 ? static_cast<double>(packed_frames) / elapsed : 0.0;
    const double d_mbf = packed_frames ? (static_cast<double>(tot_depth_bytes.load()) / 1e6 / packed_frames) : 0.0;
    const double c_mbf = packed_frames ? (static_cast<double>(tot_color_bytes.load()) / 1e6 / packed_frames) : 0.0;
    std::string rej_detail;
    if (!qc_reasons.empty()) {
        std::vector<std::pair<std::string, size_t>> sorted(qc_reasons.begin(), qc_reasons.end());
        std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
        rej_detail = " (";
        for (size_t i = 0; i < sorted.size() && i < 3; ++i) {
            if (i) rej_detail += ", ";
            rej_detail += sorted[i].first + ":" + std::to_string(sorted[i].second);
        }
        rej_detail += ")";
    }
    std::printf("Packed %s: %zu micro-clips (%zuf) in %.2fs (%.1f fps) | qc_rej=%zu%s | depth=%.3f MB/f | color=%.3f MB/f | enc=%s\n",
                clip_dir.filename().string().c_str(), packed_windows, packed_frames, elapsed, fps_eff,
                qc_rejected, rej_detail.c_str(), d_mbf, c_mbf, stream_copy_mode ? "copy(-g48)" : (use_nvenc ? "h264_nvenc" : "libx264"));
    std::printf("  stage breakdown: mkv_wait=%.2fs drd+log16=%.2fs fov=%.2fs (async prefetch + 3x enc overlapped)\n",
                t_read_s, t_drd_s, t_fov_s);
    return 0;
}

void print_usage() {
    std::puts(
        "Usage:\n"
        "  drd_packer inspect <clip_dir> [--qc-stride 10] [--fov-pairs 16] [--fov-stride 3] [--threads N] [-v]\n"
        "  drd_packer pack <clip_or_recordings_dir> --out <shards_dir> [--clip-len 48] [--clip-stride 48]\n"
        "                  [--shard-mb 384] [--zstd-level 3] [--fov-step 2] [--max-windows 0] [--threads N]\n"
        "                  [--software-encoder] [--keep-post-clear] [--resume-event <win32_event_name>]");
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        print_usage();
        return 1;
    }
    const std::string cmd = argv[1];
    const fs::path input_path = fs::u8path(argv[2]);
    unsigned threads = std::max(1u, std::min(std::thread::hardware_concurrency(), 12u));

    if (cmd == "inspect") {
        int qc_stride = 10, fov_pairs = 16, fov_stride = 3;
        bool verbose = false;
        for (int i = 3; i < argc; ++i) {
            const std::string a = argv[i];
            if (a == "--qc-stride" && i + 1 < argc) qc_stride = std::max(1, std::atoi(argv[++i]));
            else if (a == "--fov-pairs" && i + 1 < argc) fov_pairs = std::clamp(std::atoi(argv[++i]), 0, 10000);
            else if (a == "--fov-stride" && i + 1 < argc) fov_stride = std::max(1, std::atoi(argv[++i]));
            else if (a == "--threads" && i + 1 < argc) threads = static_cast<unsigned>(std::clamp(std::atoi(argv[++i]), 1, 64));
            else if (a == "-v" || a == "--verbose") verbose = true;
        }
        return cmd_inspect(input_path, qc_stride, fov_pairs, fov_stride, verbose, threads);
    }

    if (cmd == "pack") {
        fs::path out_dir;
        int clip_len = 48, clip_stride = 48, zstd_level = 3, fov_step = 2, max_windows = 0;
        double shard_mb = 384.0;
        bool software_enc = false, mask_post_clear = true;
        std::string resume_event_name;
        for (int i = 3; i < argc; ++i) {
            const std::string a = argv[i];
            if (a == "--out" && i + 1 < argc) out_dir = fs::u8path(argv[++i]);
            else if (a == "--clip-len" && i + 1 < argc) clip_len = std::clamp(std::atoi(argv[++i]), 4, 240);
            else if (a == "--clip-stride" && i + 1 < argc) clip_stride = std::clamp(std::atoi(argv[++i]), 1, 240);
            else if (a == "--shard-mb" && i + 1 < argc) {
                const double v = std::atof(argv[++i]);
                shard_mb = std::isfinite(v) ? std::clamp(v, 16.0, 4096.0) : 384.0;
            }
            else if (a == "--zstd-level" && i + 1 < argc) zstd_level = std::clamp(std::atoi(argv[++i]), 1, 19);
            else if (a == "--fov-step" && i + 1 < argc) fov_step = std::clamp(std::atoi(argv[++i]), 1, 64);
            else if (a == "--max-windows" && i + 1 < argc) max_windows = std::max(0, std::atoi(argv[++i]));
            else if (a == "--threads" && i + 1 < argc) threads = static_cast<unsigned>(std::clamp(std::atoi(argv[++i]), 1, 64));
            else if (a == "--software-encoder") software_enc = true;
            else if (a == "--keep-post-clear") mask_post_clear = false;
            else if (a == "--resume-event" && i + 1 < argc) resume_event_name = argv[++i];
        }
        if (out_dir.empty()) {
            std::fprintf(stderr, "--out <shards_dir> is required.\n");
            return 1;
        }
        HANDLE resume_ev = nullptr;
        if (!resume_event_name.empty()) {
            resume_ev = OpenEventW(SYNCHRONIZE, FALSE, utf8_to_wide(resume_event_name).c_str());
        }
        struct HandleGuard {
            HANDLE h = nullptr;
            ~HandleGuard() { if (h) CloseHandle(h); }
        } resume_guard{resume_ev};

        std::vector<fs::path> clips;
        if (fs::is_regular_file(input_path / "clip_meta.json")) {
            clips.push_back(input_path);
        } else if (fs::is_directory(input_path)) {
            for (const auto& entry : fs::directory_iterator(input_path)) {
                if (entry.is_directory() && fs::is_regular_file(entry.path() / "clip_meta.json")) {
                    clips.push_back(entry.path());
                }
            }
            std::sort(clips.begin(), clips.end());
        }
        if (clips.empty()) {
            std::fprintf(stderr, "No clips with clip_meta.json found under %s\n", input_path.string().c_str());
            return 1;
        }

        fs::create_directories(out_dir);
        wait_if_paused(resume_ev);
        const std::wstring ffmpeg = find_ffmpeg_exe();
        ClipInfo probe_info;
        load_clip_info(clips[0], probe_info);
        const bool use_nvenc = !software_enc && probe_nvenc_444(ffmpeg, std::max(probe_info.width, 640u), std::max(probe_info.height, 480u));

        ShardState shard;
        shard.root_dir = out_dir;
        shard.max_bytes = static_cast<uint64_t>(shard_mb * 1024.0 * 1024.0);
        for (const auto& cd : clips) {
            wait_if_paused(resume_ev);
            if (pack_one_clip(cd, shard, ffmpeg, use_nvenc, clip_len, clip_stride, zstd_level,
                              fov_step, mask_post_clear, max_windows, threads, resume_ev) != 0) {
                shard.tar.abort();
                return 1;
            }
        }
        if (!shard.tar.close()) {
            std::fprintf(stderr, "Failed to finalize final shard.\n");
            return 1;
        }
        std::printf("Wrote %zu WebDataset shard(s) to %s\n", shard.written_shards.size(), out_dir.string().c_str());
        return 0;
    }

    print_usage();
    return 1;
}
