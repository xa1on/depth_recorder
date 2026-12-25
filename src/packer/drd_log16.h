#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

namespace dr::packer {

inline constexpr float kLog16Eps = 1e-6f;
inline constexpr uint16_t kLog16Sky = 0;
inline constexpr uint16_t kLog16MinValid = 1;
inline constexpr uint16_t kLog16MaxValid = 65534;
inline constexpr uint16_t kLog16Invalid = 65535;

inline bool infer_is_reversed_z(float clear_depth, const float* sample = nullptr, size_t count = 0) {
    if (std::isfinite(clear_depth)) return clear_depth < 0.5f;
    if (sample && count > 0) {
        std::vector<float> vals;
        const size_t step = std::max<size_t>(1, count / 4096);
        vals.reserve(count / step + 1);
        for (size_t i = 0; i < count; i += step) {
            if (std::isfinite(sample[i])) vals.push_back(std::fabs(sample[i]));
        }
        if (!vals.empty()) {
            auto mid = vals.begin() + vals.size() / 2;
            std::nth_element(vals.begin(), mid, vals.end());
            return *mid < 0.5f;
        }
    }
    return true;
}

struct FrameQcResult {
    bool passed = false;
    float sky_frac = 0.0f;
    float invalid_frac = 0.0f;
    float depth_std = 0.0f;
    uint32_t unique_12bit_bins = 0;
    const char* reason = "ok";
};

// Single-pass Forward-Z-safe float32 -> uint16 log-disparity conversion fused with QC telemetry.
// Avoids intermediate allocations and handles both Reversed-Z (clear~0) and Forward-Z (clear~1).
inline FrameQcResult convert_depth_f32_to_log16_and_qc(
    const float* raw_f32,
    uint32_t width,
    uint32_t height,
    float clear_depth,
    bool mask_post_clear,
    uint16_t* out_u16,
    float* out_disp_opt = nullptr) {
    if (!raw_f32 || width == 0 || height == 0) {
        return {false, 1.0f, 1.0f, 0.0f, 0, "invalid_input"};
    }
    const size_t n = static_cast<size_t>(width) * height;
    const bool is_rev = infer_is_reversed_z(clear_depth, raw_f32, n);
    const float cd = std::isfinite(clear_depth) ? clear_depth : (is_rev ? 0.0f : 1.0f);
    const float log_eps = std::log(kLog16Eps);
    const float scale = static_cast<float>(kLog16MaxValid - kLog16MinValid) / (0.0f - log_eps);

    uint64_t bin_bits[64]{}; // 4096 12-bit bins in 512 bytes of L1 cache
    size_t qc_total = 0;
    size_t qc_sky = 0;
    size_t qc_inv = 0;
    size_t qc_valid = 0;
    double sum_d = 0.0;
    double sum_d2 = 0.0;

    for (uint32_t y = 0; y < height; ++y) {
        const bool sample_row = (y & 3u) == 0;
        const size_t row_off = static_cast<size_t>(y) * width;
        for (uint32_t x = 0; x < width; ++x) {
            const size_t idx = row_off + x;
            const float raw = raw_f32[idx];
            const bool fin = std::isfinite(raw);
            const bool post = fin && std::signbit(raw);
            const float mag = fin ? std::fabs(raw) : 0.0f;

            bool is_sky = false;
            float d_disp = 0.0f;
            if (is_rev) {
                is_sky = fin && (mag <= cd + 1e-7f);
                d_disp = is_sky ? 0.0f : mag;
            } else {
                is_sky = fin && (mag >= cd - 1e-7f);
                d_disp = is_sky ? 0.0f : std::clamp(1.0f - mag, 0.0f, 1.0f);
            }

            const bool is_invalid = (!fin) || (mag > 1.0f + 1e-5f) || (mask_post_clear && post);
            uint16_t q = kLog16Sky;
            if (is_invalid) {
                q = kLog16Invalid;
                d_disp = 0.0f;
            } else if (!is_sky) {
                const float clamped = std::clamp(d_disp, kLog16Eps, 1.0f);
                const float norm = (std::log(clamped) - log_eps) * scale;
                const int qi = static_cast<int>(std::lround(static_cast<float>(kLog16MinValid) + norm));
                q = static_cast<uint16_t>(std::clamp<int>(qi, kLog16MinValid, kLog16MaxValid));
            }
            if (out_u16) out_u16[idx] = q;
            if (out_disp_opt) out_disp_opt[idx] = is_invalid ? 0.0f : d_disp;

            if (sample_row && ((x & 3u) == 0)) {
                ++qc_total;
                if (is_invalid) {
                    ++qc_inv;
                } else if (is_sky) {
                    ++qc_sky;
                } else {
                    ++qc_valid;
                    const uint32_t b12 = static_cast<uint32_t>(q >> 4);
                    bin_bits[b12 >> 6] |= (1ULL << (b12 & 63u));
                    sum_d += static_cast<double>(d_disp);
                    sum_d2 += static_cast<double>(d_disp) * static_cast<double>(d_disp);
                }
            }
        }
    }

    FrameQcResult res{};
    uint32_t unique_bins = 0;
    for (uint64_t word : bin_bits) {
        while (word) {
            word &= (word - 1);
            ++unique_bins;
        }
    }
    res.unique_12bit_bins = unique_bins;
    res.sky_frac = qc_total ? static_cast<float>(qc_sky) / static_cast<float>(qc_total) : 1.0f;
    res.invalid_frac = qc_total ? static_cast<float>(qc_inv) / static_cast<float>(qc_total) : 1.0f;
    if (qc_valid > 1) {
        const double mean = sum_d / static_cast<double>(qc_valid);
        const double var = std::max(0.0, (sum_d2 / static_cast<double>(qc_valid)) - mean * mean);
        res.depth_std = static_cast<float>(std::sqrt(var));
    }

    if (res.sky_frac > 0.98f) {
        res.passed = false;
        res.reason = "sky_frac>0.98";
    } else if (qc_valid < 256) {
        res.passed = false;
        res.reason = "too_few_valid_pixels";
    } else if (res.unique_12bit_bins < 64) {
        res.passed = false;
        res.reason = "unique_bins<64";
    } else if (res.depth_std < 1e-5f) {
        res.passed = false;
        res.reason = "depth_std<1e-5";
    } else {
        res.passed = true;
        res.reason = "ok";
    }
    return res;
}

inline float log16_to_disparity_scalar(uint16_t q) {
    if (q == kLog16Sky || q == kLog16Invalid) return 0.0f;
    const double log_eps = std::log(static_cast<double>(kLog16Eps));
    const double norm = static_cast<double>(q - kLog16MinValid) / static_cast<double>(kLog16MaxValid - kLog16MinValid);
    return static_cast<float>(std::exp(log_eps + norm * (0.0 - log_eps)));
}

inline void byte_shuffle_2(const uint16_t* src, uint8_t* dst, size_t count) {
    uint8_t* p0 = dst;
    uint8_t* p1 = dst + count;
    size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        const uint16_t v0 = src[i + 0];
        const uint16_t v1 = src[i + 1];
        const uint16_t v2 = src[i + 2];
        const uint16_t v3 = src[i + 3];
        p0[i + 0] = static_cast<uint8_t>(v0 & 0xFFu);
        p0[i + 1] = static_cast<uint8_t>(v1 & 0xFFu);
        p0[i + 2] = static_cast<uint8_t>(v2 & 0xFFu);
        p0[i + 3] = static_cast<uint8_t>(v3 & 0xFFu);
        p1[i + 0] = static_cast<uint8_t>(v0 >> 8);
        p1[i + 1] = static_cast<uint8_t>(v1 >> 8);
        p1[i + 2] = static_cast<uint8_t>(v2 >> 8);
        p1[i + 3] = static_cast<uint8_t>(v3 >> 8);
    }
    for (; i < count; ++i) {
        p0[i] = static_cast<uint8_t>(src[i] & 0xFFu);
        p1[i] = static_cast<uint8_t>(src[i] >> 8);
    }
}

inline void byte_unshuffle_2(const uint8_t* src, uint16_t* dst, size_t count) {
    const uint8_t* p0 = src;
    const uint8_t* p1 = src + count;
    for (size_t i = 0; i < count; ++i) {
        dst[i] = static_cast<uint16_t>(p0[i]) | (static_cast<uint16_t>(p1[i]) << 8);
    }
}

struct FrameRowMeta {
    uint64_t seq = 0;
    uint64_t capture_frame_idx = 0;
    int64_t qpc = 0;
    int64_t qpc_freq = 0;
    double delta_ms = 0.0;
    uint32_t dropped_since_prev = 0;
    uint32_t flags = 0;
    float sky_frac = 0.0f;
    float post_clear_frac = 0.0f;
};

inline std::vector<std::vector<size_t>> segment_continuous_runs(
    const std::vector<FrameRowMeta>& rows,
    const std::vector<bool>& valid_mask,
    double target_fps,
    double max_gap_mult = 2.5) {
    const double safe_fps = (std::isfinite(target_fps) && target_fps > 0.0) ? std::max(target_fps, 1.0) : 30.0;
    const double safe_mult = (std::isfinite(max_gap_mult) && max_gap_mult > 0.0) ? max_gap_mult : 2.5;
    const double nominal_dt = 1000.0 / safe_fps;
    const double max_dt = nominal_dt * safe_mult;
    std::vector<std::vector<size_t>> runs;
    std::vector<size_t> cur;
    const size_t n = std::min(rows.size(), valid_mask.size());
    for (size_t i = 0; i < n; ++i) {
        if (!valid_mask[i]) {
            if (!cur.empty()) {
                runs.push_back(std::move(cur));
                cur.clear();
            }
            continue;
        }
        const bool is_break = !cur.empty() &&
            (rows[i].dropped_since_prev > 0 || !std::isfinite(rows[i].delta_ms) ||
             rows[i].delta_ms < 0.0 || rows[i].delta_ms > max_dt);
        if (is_break) {
            runs.push_back(std::move(cur));
            cur.clear();
        }
        cur.push_back(i);
    }
    if (!cur.empty()) runs.push_back(std::move(cur));
    return runs;
}

// Minimal buffered POSIX ustar WebDataset .tar writer (zero external libraries).
class TarWriter {
public:
    ~TarWriter() { close(); }

    bool open(const std::string& path) {
        close();
        buf_.resize(4 * 1024 * 1024);
        out_.rdbuf()->pubsetbuf(buf_.data(), static_cast<std::streamsize>(buf_.size()));
        out_.open(path, std::ios::binary | std::ios::trunc);
        bytes_written_ = 0;
        return out_.is_open();
    }

    bool add_file(std::string_view name, const void* data, size_t size) {
        if (!out_.is_open() || name.empty() || name.size() >= 100 || (size > 0 && !data) || size > 0x1FFFFFFFFULL) return false;
        uint8_t hdr[512]{};
        std::memcpy(hdr + 0, name.data(), name.size());
        std::snprintf(reinterpret_cast<char*>(hdr + 100), 8, "%07o", 0644u);
        std::snprintf(reinterpret_cast<char*>(hdr + 108), 8, "%07o", 0u);
        std::snprintf(reinterpret_cast<char*>(hdr + 116), 8, "%07o", 0u);
        std::snprintf(reinterpret_cast<char*>(hdr + 124), 12, "%011llo", static_cast<unsigned long long>(size));
        std::snprintf(reinterpret_cast<char*>(hdr + 136), 12, "%011llo", 0ULL);
        std::memset(hdr + 148, ' ', 8);
        hdr[156] = '0';
        std::memcpy(hdr + 257, "ustar", 6);
        hdr[263] = '0';
        hdr[264] = '0';

        uint32_t checksum = 0;
        for (uint8_t b : hdr) checksum += b;
        std::snprintf(reinterpret_cast<char*>(hdr + 148), 7, "%06o", checksum);
        hdr[154] = '\0';
        hdr[155] = ' ';

        out_.write(reinterpret_cast<const char*>(hdr), 512);
        if (size > 0) {
            out_.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
            const size_t pad = (512 - (size & 511u)) & 511u;
            if (pad > 0) {
                static constexpr char kZero[512]{};
                out_.write(kZero, static_cast<std::streamsize>(pad));
            }
            bytes_written_ += 512 + size + pad;
        } else {
            bytes_written_ += 512;
        }
        return out_.good();
    }

    bool close() {
        if (!out_.is_open()) return true;
        static constexpr char kEof[1024]{};
        out_.write(kEof, sizeof(kEof));
        out_.flush();
        const bool ok = out_.good();
        out_.close();
        return ok;
    }

    bool is_open() const { return out_.is_open(); }
    uint64_t bytes_written() const { return bytes_written_; }

private:
    std::vector<char> buf_;
    std::ofstream out_;
    uint64_t bytes_written_ = 0;
};

} // namespace dr::packer
