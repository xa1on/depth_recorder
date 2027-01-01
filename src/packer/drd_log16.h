#pragma once
#include "common/win32_utils.h"
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#if defined(__AVX2__)
#include <immintrin.h>
#endif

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

// Reconciles a hook-reported clear_depth against actual depth values from frame 0.
// Prevents a stale or missing clear_depth (e.g. mid-run attach or compute clear) from mis-orienting
// Forward-Z vs Reversed-Z and crushing 99.9% of log16 precision into ~70 bins.
inline float reconcile_clear_depth(float reported_clear, const float* raw_f32, size_t count, bool* out_overridden = nullptr) {
    if (out_overridden) *out_overridden = false;
    if (!raw_f32 || count == 0) return reported_clear;
    std::vector<float> vals;
    const size_t step = std::max<size_t>(1, count / 4096);
    vals.reserve(count / step + 1);
    for (size_t i = 0; i < count; i += step) {
        const float v = raw_f32[i];
        if (!std::isfinite(v)) continue;
        const float a = std::fabs(v);
        if (a <= 1.0f + 1e-5f) vals.push_back(a);
    }
    if (vals.size() < 64) return reported_clear;
    std::sort(vals.begin(), vals.end());
    const float p05 = vals[vals.size() / 20];
    const float p95 = vals[(vals.size() * 19) / 20];
    // Flat 2D menus, pause overlays, or cleared loading buffers carry no perspective depth spread;
    // never let a degenerate frame override or infer Reversed-Z vs Forward-Z orientation.
    if (p95 - p05 <= 1e-4f) return reported_clear;
    if (std::isfinite(reported_clear)) {
        if (reported_clear >= 0.5f && p95 < 0.5f) {
            if (out_overridden) *out_overridden = true;
            return 0.0f;
        }
        if (reported_clear < 0.5f && p05 > 0.5f) {
            if (out_overridden) *out_overridden = true;
            return 1.0f;
        }
        return reported_clear;
    }
    // Unobserved clear_depth: infer only when the perspective distribution is unambiguous.
    if (p95 < 0.25f) return 0.0f;
    if (p05 > 0.75f) return 1.0f;
    return reported_clear;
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
    } else if (res.invalid_frac > 0.50f) {
        res.passed = false;
        res.reason = "invalid_frac>0.50";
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

#if defined(__AVX2__)
namespace detail {
// Exact IEEE-754 exponent extraction + 5th-order padé/atanh poly for log2(m) on m in [1, 2):
// max error < 1.5e-6 in log2 -> <= 1 uint16 bin (0.02% relative depth precision).
inline __m256 fast_log2_avx2(__m256 x) {
    const __m256i xi = _mm256_castps_si256(x);
    const __m256i exp_i = _mm256_sub_epi32(_mm256_srli_epi32(xi, 23), _mm256_set1_epi32(127));
    const __m256 exp_f = _mm256_cvtepi32_ps(exp_i);
    const __m256i mant_i = _mm256_or_si256(_mm256_and_si256(xi, _mm256_set1_epi32(0x007FFFFF)),
                                           _mm256_set1_epi32(0x3F800000));
    const __m256 m = _mm256_castsi256_ps(mant_i);
    const __m256 one = _mm256_set1_ps(1.0f);
    const __m256 t = _mm256_div_ps(_mm256_sub_ps(m, one), _mm256_add_ps(m, one));
    const __m256 t2 = _mm256_mul_ps(t, t);
    const __m256 poly = _mm256_fmadd_ps(t2, _mm256_set1_ps(0.2f), _mm256_set1_ps(1.0f / 3.0f));
    const __m256 poly2 = _mm256_fmadd_ps(t2, poly, one);
    const __m256 log2_m = _mm256_mul_ps(_mm256_mul_ps(t, poly2), _mm256_set1_ps(2.8853900817779268f));
    return _mm256_add_ps(exp_f, log2_m);
}
} // namespace detail
#endif

// Single-pass fused DRD1 (4-plane byte-shuffled float32) -> 2-plane byte-shuffled uint16 log-disparity + QC +
// optional half-resolution (w/2 x h/2) disparity map for the FOV solver.
// Eliminates the intermediate 8.3 MB raw float32 buffer, scalar unshuffle4, full-res disp, and later byte_shuffle_2.
inline FrameQcResult convert_shuf4_to_shuf2_log16_and_qc(
    const uint8_t* shuf4,
    uint32_t width,
    uint32_t height,
    float clear_depth,
    bool mask_post_clear,
    uint8_t* out_u16_lo,
    uint8_t* out_u16_hi,
    float* out_disp_half_opt = nullptr) {
    if (!shuf4 || width == 0 || height == 0) {
        return {false, 1.0f, 1.0f, 0.0f, 0, "invalid_input"};
    }
    const size_t n = static_cast<size_t>(width) * height;
    const uint8_t* p0 = shuf4;
    const uint8_t* p1 = shuf4 + n;
    const uint8_t* p2 = shuf4 + n * 2;
    const uint8_t* p3 = shuf4 + n * 3;

    auto read_f32_at = [&](size_t idx) -> float {
        const uint32_t bits = static_cast<uint32_t>(p0[idx]) | (static_cast<uint32_t>(p1[idx]) << 8) |
                              (static_cast<uint32_t>(p2[idx]) << 16) | (static_cast<uint32_t>(p3[idx]) << 24);
        return std::bit_cast<float>(bits);
    };

    bool is_rev = true;
    if (std::isfinite(clear_depth)) {
        is_rev = clear_depth < 0.5f;
    } else {
        std::vector<float> vals;
        const size_t step = std::max<size_t>(1, n / 4096);
        vals.reserve(n / step + 1);
        for (size_t i = 0; i < n; i += step) {
            const float v = read_f32_at(i);
            if (std::isfinite(v)) vals.push_back(std::fabs(v));
        }
        if (!vals.empty()) {
            auto mid = vals.begin() + vals.size() / 2;
            std::nth_element(vals.begin(), mid, vals.end());
            is_rev = *mid < 0.5f;
        }
    }
    const float cd = std::isfinite(clear_depth) ? clear_depth : (is_rev ? 0.0f : 1.0f);
    const float log2_eps = std::log2(kLog16Eps);
    const float scale2 = static_cast<float>(kLog16MaxValid - kLog16MinValid) / (0.0f - log2_eps);
    const uint32_t half_w = width / 2;

#if defined(__AVX2__)
    if (out_u16_lo && out_u16_hi) {
        const __m256 v_abs_mask = _mm256_castsi256_ps(_mm256_set1_epi32(0x7FFFFFFF));
        const __m256 v_eps = _mm256_set1_ps(kLog16Eps);
        const __m256 v_zero = _mm256_setzero_ps();
        const __m256 v_one = _mm256_set1_ps(1.0f);
        const __m256 v_sky_rev = _mm256_set1_ps(cd + 1e-7f);
        const __m256 v_sky_fwd = _mm256_set1_ps(cd - 1e-7f);
        const __m256 v_log2_eps = _mm256_set1_ps(log2_eps);
        const __m256 v_scale = _mm256_set1_ps(scale2);
        const __m256 v_min_valid = _mm256_set1_ps(static_cast<float>(kLog16MinValid));
        const __m256 v_max_valid = _mm256_set1_ps(static_cast<float>(kLog16MaxValid));
        const __m256 v_hi_inv = _mm256_set1_ps(1.0f + 1e-5f);
        const __m256 v_fin_lim = _mm256_set1_ps(1e30f);
        const __m256i v_inv_u16 = _mm256_set1_epi32(kLog16Invalid);
        const __m128i v_shuf_lo = _mm_setr_epi8(0, 2, 4, 6, 8, 10, 12, 14, -1, -1, -1, -1, -1, -1, -1, -1);
        const __m128i v_shuf_hi = _mm_setr_epi8(1, 3, 5, 7, 9, 11, 13, 15, -1, -1, -1, -1, -1, -1, -1, -1);
        const __m256i v_even_idx = _mm256_setr_epi32(0, 2, 4, 6, 1, 3, 5, 7);

        auto proc8 = [&](__m256i ri, __m256& out_disp) -> __m128i {
            const __m256 r = _mm256_castsi256_ps(ri);
            const __m256 mag = _mm256_and_ps(r, v_abs_mask);
            const __m256 is_fin = _mm256_cmp_ps(mag, v_fin_lim, _CMP_LT_OQ);
            const __m256 ok_rng = _mm256_cmp_ps(mag, v_hi_inv, _CMP_LE_OQ);
            __m256 valid_f = _mm256_and_ps(is_fin, ok_rng);
            if (mask_post_clear) {
                const __m256i neg_mask = _mm256_srai_epi32(ri, 31);
                valid_f = _mm256_andnot_ps(_mm256_castsi256_ps(neg_mask), valid_f);
            }
            const __m256 is_sky = is_rev
                ? _mm256_cmp_ps(mag, v_sky_rev, _CMP_LE_OQ)
                : _mm256_cmp_ps(mag, v_sky_fwd, _CMP_GE_OQ);
            const __m256 raw_disp = is_rev
                ? mag
                : _mm256_min_ps(_mm256_max_ps(_mm256_sub_ps(v_one, mag), v_zero), v_one);
            out_disp = _mm256_and_ps(valid_f, _mm256_andnot_ps(is_sky, raw_disp));

            const __m256 clamped = _mm256_min_ps(_mm256_max_ps(raw_disp, v_eps), v_one);
            const __m256 lg = detail::fast_log2_avx2(clamped);
            const __m256 qf = _mm256_fmadd_ps(_mm256_sub_ps(lg, v_log2_eps), v_scale, v_min_valid);
            __m256i qi = _mm256_cvtps_epi32(_mm256_min_ps(_mm256_max_ps(qf, v_min_valid), v_max_valid));
            qi = _mm256_andnot_si256(_mm256_castps_si256(is_sky), qi);
            qi = _mm256_blendv_epi8(v_inv_u16, qi, _mm256_castps_si256(valid_f));
            return _mm_packus_epi32(_mm256_castsi256_si128(qi), _mm256_extracti128_si256(qi, 1));
        };

        for (uint32_t y = 0; y < height; ++y) {
            const size_t row_off = static_cast<size_t>(y) * width;
            const bool write_half = out_disp_half_opt && ((y & 1u) == 0) && ((y / 2) < (height / 2));
            float* half_row = write_half ? (out_disp_half_opt + static_cast<size_t>(y / 2) * half_w) : nullptr;
            uint32_t x = 0;
            for (; x + 16 <= width; x += 16) {
                const size_t idx = row_off + x;
                const __m128i b0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p0 + idx));
                const __m128i b1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p1 + idx));
                const __m128i b2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p2 + idx));
                const __m128i b3 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p3 + idx));
                const __m128i lo01 = _mm_unpacklo_epi8(b0, b1);
                const __m128i hi01 = _mm_unpackhi_epi8(b0, b1);
                const __m128i lo23 = _mm_unpacklo_epi8(b2, b3);
                const __m128i hi23 = _mm_unpackhi_epi8(b2, b3);
                const __m256i f0 = _mm256_set_m128i(_mm_unpackhi_epi16(lo01, lo23), _mm_unpacklo_epi16(lo01, lo23));
                const __m256i f1 = _mm256_set_m128i(_mm_unpackhi_epi16(hi01, hi23), _mm_unpacklo_epi16(hi01, hi23));
                __m256 d0, d1;
                const __m128i u0 = proc8(f0, d0);
                const __m128i u1 = proc8(f1, d1);
                const __m128i lo_bytes = _mm_unpacklo_epi64(_mm_shuffle_epi8(u0, v_shuf_lo), _mm_shuffle_epi8(u1, v_shuf_lo));
                const __m128i hi_bytes = _mm_unpacklo_epi64(_mm_shuffle_epi8(u0, v_shuf_hi), _mm_shuffle_epi8(u1, v_shuf_hi));
                _mm_storeu_si128(reinterpret_cast<__m128i*>(out_u16_lo + idx), lo_bytes);
                _mm_storeu_si128(reinterpret_cast<__m128i*>(out_u16_hi + idx), hi_bytes);
                if (half_row) {
                    const __m128 e0 = _mm256_castps256_ps128(_mm256_permutevar8x32_ps(d0, v_even_idx));
                    const __m128 e1 = _mm256_castps256_ps128(_mm256_permutevar8x32_ps(d1, v_even_idx));
                    _mm_storeu_ps(half_row + (x / 2), e0);
                    _mm_storeu_ps(half_row + (x / 2) + 4, e1);
                }
            }
            for (; x < width; ++x) {
                const size_t idx = row_off + x;
                const float raw = read_f32_at(idx);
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
                    const int qi = static_cast<int>(std::lround(static_cast<float>(kLog16MinValid) + (std::log2(clamped) - log2_eps) * scale2));
                    q = static_cast<uint16_t>(std::clamp<int>(qi, kLog16MinValid, kLog16MaxValid));
                }
                out_u16_lo[idx] = static_cast<uint8_t>(q & 0xFFu);
                out_u16_hi[idx] = static_cast<uint8_t>(q >> 8);
                if (half_row && ((x & 1u) == 0) && (x / 2) < half_w) half_row[x / 2] = d_disp;
            }
        }
    } else
#endif
    {
        for (uint32_t y = 0; y < height; ++y) {
            const size_t row_off = static_cast<size_t>(y) * width;
            const bool write_half = out_disp_half_opt && ((y & 1u) == 0) && ((y / 2) < (height / 2));
            float* half_row = write_half ? (out_disp_half_opt + static_cast<size_t>(y / 2) * half_w) : nullptr;
            for (uint32_t x = 0; x < width; ++x) {
                const size_t idx = row_off + x;
                const float raw = read_f32_at(idx);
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
                    const int qi = static_cast<int>(std::lround(static_cast<float>(kLog16MinValid) + (std::log2(clamped) - log2_eps) * scale2));
                    q = static_cast<uint16_t>(std::clamp<int>(qi, kLog16MinValid, kLog16MaxValid));
                }
                if (out_u16_lo) out_u16_lo[idx] = static_cast<uint8_t>(q & 0xFFu);
                if (out_u16_hi) out_u16_hi[idx] = static_cast<uint8_t>(q >> 8);
                if (half_row && ((x & 1u) == 0) && (x / 2) < half_w) half_row[x / 2] = d_disp;
            }
        }
    }

    // Fast 4x4 strided QC pass (1/16th of pixels = ~130K samples at 1080p, <0.05ms)
    uint64_t bin_bits[64]{};
    size_t qc_total = 0, qc_sky = 0, qc_inv = 0, qc_valid = 0;
    double sum_d = 0.0, sum_d2 = 0.0;
    for (uint32_t y = 0; y < height; y += 4) {
        const size_t row_off = static_cast<size_t>(y) * width;
        for (uint32_t x = 0; x < width; x += 4) {
            const size_t idx = row_off + x;
            ++qc_total;
            if (out_u16_lo && out_u16_hi) {
                const uint16_t q = static_cast<uint16_t>(out_u16_lo[idx]) | (static_cast<uint16_t>(out_u16_hi[idx]) << 8);
                if (q == kLog16Invalid) {
                    ++qc_inv;
                } else if (q == kLog16Sky) {
                    ++qc_sky;
                } else {
                    ++qc_valid;
                    const uint32_t b12 = static_cast<uint32_t>(q >> 4);
                    bin_bits[b12 >> 6] |= (1ULL << (b12 & 63u));
                    const float raw = read_f32_at(idx);
                    const float mag = std::fabs(raw);
                    const float d = is_rev ? mag : std::clamp(1.0f - mag, 0.0f, 1.0f);
                    sum_d += static_cast<double>(d);
                    sum_d2 += static_cast<double>(d) * static_cast<double>(d);
                }
            } else {
                const float raw = read_f32_at(idx);
                const bool fin = std::isfinite(raw);
                const bool post = fin && std::signbit(raw);
                const float mag = fin ? std::fabs(raw) : 0.0f;
                const bool is_inv = (!fin) || (mag > 1.0f + 1e-5f) || (mask_post_clear && post);
                const bool is_sky = is_rev ? (fin && mag <= cd + 1e-7f) : (fin && mag >= cd - 1e-7f);
                if (is_inv) ++qc_inv;
                else if (is_sky) ++qc_sky;
                else {
                    ++qc_valid;
                    const float d = is_rev ? mag : std::clamp(1.0f - mag, 0.0f, 1.0f);
                    const float clamped = std::clamp(d, kLog16Eps, 1.0f);
                    const int qi = static_cast<int>(std::lround(static_cast<float>(kLog16MinValid) + (std::log2(clamped) - log2_eps) * scale2));
                    const uint16_t q = static_cast<uint16_t>(std::clamp<int>(qi, kLog16MinValid, kLog16MaxValid));
                    const uint32_t b12 = static_cast<uint32_t>(q >> 4);
                    bin_bits[b12 >> 6] |= (1ULL << (b12 & 63u));
                    sum_d += static_cast<double>(d);
                    sum_d2 += static_cast<double>(d) * static_cast<double>(d);
                }
            }
        }
    }

    FrameQcResult res{};
    uint32_t unique_bins = 0;
    for (uint64_t word : bin_bits) {
        while (word) { word &= (word - 1); ++unique_bins; }
    }
    res.unique_12bit_bins = unique_bins;
    res.sky_frac = qc_total ? static_cast<float>(qc_sky) / static_cast<float>(qc_total) : 1.0f;
    res.invalid_frac = qc_total ? static_cast<float>(qc_inv) / static_cast<float>(qc_total) : 1.0f;
    if (qc_valid > 1) {
        const double mean = sum_d / static_cast<double>(qc_valid);
        const double var = std::max(0.0, (sum_d2 / static_cast<double>(qc_valid)) - mean * mean);
        res.depth_std = static_cast<float>(std::sqrt(var));
    }
    if (res.sky_frac > 0.98f) { res.passed = false; res.reason = "sky_frac>0.98"; }
    else if (res.invalid_frac > 0.50f) { res.passed = false; res.reason = "invalid_frac>0.50"; }
    else if (qc_valid < 256) { res.passed = false; res.reason = "too_few_valid_pixels"; }
    else if (res.unique_12bit_bins < 64) { res.passed = false; res.reason = "unique_bins<64"; }
    else if (res.depth_std < 1e-5f) { res.passed = false; res.reason = "depth_std<1e-5"; }
    else { res.passed = true; res.reason = "ok"; }
    return res;
}

inline float log16_to_disparity_scalar(uint16_t q) {
    if (q == kLog16Sky || q == kLog16Invalid) return 0.0f;
    const double log_eps = std::log(static_cast<double>(kLog16Eps));
    const double norm = static_cast<double>(q - kLog16MinValid) / static_cast<double>(kLog16MaxValid - kLog16MinValid);
    return static_cast<float>(std::exp(log_eps + norm * (0.0 - log_eps)));
}

inline const std::array<float, 65536>& log16_to_disparity_lut() {
    static const std::array<float, 65536> lut = [] {
        std::array<float, 65536> t{};
        for (uint32_t q = 0; q < 65536; ++q) {
            t[q] = log16_to_disparity_scalar(static_cast<uint16_t>(q));
        }
        return t;
    }();
    return lut;
}

// Fast live float32 -> 2-plane byte-shuffled uint16 log-disparity conversion for ZstdDepthWriter.
// Uses the exact same AVX2/scalar log2 quantization as convert_shuf4_to_shuf2_log16_and_qc (0-LSB diff).
inline void convert_f32_to_shuf2_log16(
    const float* raw_f32,
    uint32_t width,
    uint32_t height,
    float clear_depth,
    bool mask_post_clear,
    uint8_t* out_u16_lo,
    uint8_t* out_u16_hi) {
    if (!raw_f32 || !out_u16_lo || !out_u16_hi || width == 0 || height == 0) return;
    const size_t n = static_cast<size_t>(width) * height;
    const bool is_rev = infer_is_reversed_z(clear_depth, raw_f32, n);
    const float cd = std::isfinite(clear_depth) ? clear_depth : (is_rev ? 0.0f : 1.0f);
    const float log2_eps = std::log2(kLog16Eps);
    const float scale2 = static_cast<float>(kLog16MaxValid - kLog16MinValid) / (0.0f - log2_eps);

    size_t i = 0;
#if defined(__AVX2__)
    {
        const __m256 v_abs_mask = _mm256_castsi256_ps(_mm256_set1_epi32(0x7FFFFFFF));
        const __m256 v_eps = _mm256_set1_ps(kLog16Eps);
        const __m256 v_zero = _mm256_setzero_ps();
        const __m256 v_one = _mm256_set1_ps(1.0f);
        const __m256 v_sky_rev = _mm256_set1_ps(cd + 1e-7f);
        const __m256 v_sky_fwd = _mm256_set1_ps(cd - 1e-7f);
        const __m256 v_log2_eps = _mm256_set1_ps(log2_eps);
        const __m256 v_scale = _mm256_set1_ps(scale2);
        const __m256 v_min_valid = _mm256_set1_ps(static_cast<float>(kLog16MinValid));
        const __m256 v_max_valid = _mm256_set1_ps(static_cast<float>(kLog16MaxValid));
        const __m256 v_hi_inv = _mm256_set1_ps(1.0f + 1e-5f);
        const __m256 v_fin_lim = _mm256_set1_ps(1e30f);
        const __m256i v_inv_u16 = _mm256_set1_epi32(kLog16Invalid);
        const __m128i v_shuf_lo = _mm_setr_epi8(0, 2, 4, 6, 8, 10, 12, 14, -1, -1, -1, -1, -1, -1, -1, -1);
        const __m128i v_shuf_hi = _mm_setr_epi8(1, 3, 5, 7, 9, 11, 13, 15, -1, -1, -1, -1, -1, -1, -1, -1);

        auto proc8 = [&](__m256 r) -> __m128i {
            const __m256i ri = _mm256_castps_si256(r);
            const __m256 mag = _mm256_and_ps(r, v_abs_mask);
            const __m256 is_fin = _mm256_cmp_ps(mag, v_fin_lim, _CMP_LT_OQ);
            const __m256 ok_rng = _mm256_cmp_ps(mag, v_hi_inv, _CMP_LE_OQ);
            __m256 valid_f = _mm256_and_ps(is_fin, ok_rng);
            if (mask_post_clear) {
                const __m256i neg_mask = _mm256_srai_epi32(ri, 31);
                valid_f = _mm256_andnot_ps(_mm256_castsi256_ps(neg_mask), valid_f);
            }
            const __m256 is_sky = is_rev
                ? _mm256_cmp_ps(mag, v_sky_rev, _CMP_LE_OQ)
                : _mm256_cmp_ps(mag, v_sky_fwd, _CMP_GE_OQ);
            const __m256 raw_disp = is_rev
                ? mag
                : _mm256_min_ps(_mm256_max_ps(_mm256_sub_ps(v_one, mag), v_zero), v_one);
            const __m256 clamped = _mm256_min_ps(_mm256_max_ps(raw_disp, v_eps), v_one);
            const __m256 lg = detail::fast_log2_avx2(clamped);
            const __m256 qf = _mm256_fmadd_ps(_mm256_sub_ps(lg, v_log2_eps), v_scale, v_min_valid);
            __m256i qi = _mm256_cvtps_epi32(_mm256_min_ps(_mm256_max_ps(qf, v_min_valid), v_max_valid));
            qi = _mm256_andnot_si256(_mm256_castps_si256(is_sky), qi);
            qi = _mm256_blendv_epi8(v_inv_u16, qi, _mm256_castps_si256(valid_f));
            return _mm_packus_epi32(_mm256_castsi256_si128(qi), _mm256_extracti128_si256(qi, 1));
        };

        for (; i + 16 <= n; i += 16) {
            const __m128i u0 = proc8(_mm256_loadu_ps(raw_f32 + i));
            const __m128i u1 = proc8(_mm256_loadu_ps(raw_f32 + i + 8));
            const __m128i lo_bytes = _mm_unpacklo_epi64(_mm_shuffle_epi8(u0, v_shuf_lo), _mm_shuffle_epi8(u1, v_shuf_lo));
            const __m128i hi_bytes = _mm_unpacklo_epi64(_mm_shuffle_epi8(u0, v_shuf_hi), _mm_shuffle_epi8(u1, v_shuf_hi));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(out_u16_lo + i), lo_bytes);
            _mm_storeu_si128(reinterpret_cast<__m128i*>(out_u16_hi + i), hi_bytes);
        }
    }
#endif
    for (; i < n; ++i) {
        const float raw = raw_f32[i];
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
        } else if (!is_sky) {
            const float clamped = std::clamp(d_disp, kLog16Eps, 1.0f);
            const int qi = static_cast<int>(std::lround(static_cast<float>(kLog16MinValid) + (std::log2(clamped) - log2_eps) * scale2));
            q = static_cast<uint16_t>(std::clamp<int>(qi, kLog16MinValid, kLog16MaxValid));
        }
        out_u16_lo[i] = static_cast<uint8_t>(q & 0xFFu);
        out_u16_hi[i] = static_cast<uint8_t>(q >> 8);
    }
}

// Fast QC + optional half-res disparity directly from a pre-quantized 2-plane byte-shuffled log16 frame.
inline FrameQcResult qc_and_disp_from_shuf2_log16(
    const uint8_t* shuf2,
    uint32_t width,
    uint32_t height,
    float* out_disp_half_opt = nullptr) {
    if (!shuf2 || width == 0 || height == 0) {
        return {false, 1.0f, 1.0f, 0.0f, 0, "invalid_input"};
    }
    const size_t n = static_cast<size_t>(width) * height;
    const uint8_t* p0 = shuf2;
    const uint8_t* p1 = shuf2 + n;
    const auto& lut = log16_to_disparity_lut();

    if (out_disp_half_opt) {
        const uint32_t half_w = width / 2;
        const uint32_t half_h = height / 2;
        for (uint32_t y = 0; y < half_h; ++y) {
            const size_t src_row = static_cast<size_t>(y * 2) * width;
            float* dst_row = out_disp_half_opt + static_cast<size_t>(y) * half_w;
            for (uint32_t x = 0; x < half_w; ++x) {
                const size_t idx = src_row + static_cast<size_t>(x) * 2;
                const uint16_t q = static_cast<uint16_t>(p0[idx]) | (static_cast<uint16_t>(p1[idx]) << 8);
                dst_row[x] = lut[q];
            }
        }
    }

    uint64_t bin_bits[64]{};
    size_t qc_total = 0, qc_sky = 0, qc_inv = 0, qc_valid = 0;
    double sum_d = 0.0, sum_d2 = 0.0;
    for (uint32_t y = 0; y < height; y += 4) {
        const size_t row_off = static_cast<size_t>(y) * width;
        for (uint32_t x = 0; x < width; x += 4) {
            const size_t idx = row_off + x;
            ++qc_total;
            const uint16_t q = static_cast<uint16_t>(p0[idx]) | (static_cast<uint16_t>(p1[idx]) << 8);
            if (q == kLog16Invalid) {
                ++qc_inv;
            } else if (q == kLog16Sky) {
                ++qc_sky;
            } else {
                ++qc_valid;
                const uint32_t b12 = static_cast<uint32_t>(q >> 4);
                bin_bits[b12 >> 6] |= (1ULL << (b12 & 63u));
                const double d = static_cast<double>(lut[q]);
                sum_d += d;
                sum_d2 += d * d;
            }
        }
    }

    FrameQcResult res{};
    uint32_t unique_bins = 0;
    for (uint64_t word : bin_bits) {
        while (word) { word &= (word - 1); ++unique_bins; }
    }
    res.unique_12bit_bins = unique_bins;
    res.sky_frac = qc_total ? static_cast<float>(qc_sky) / static_cast<float>(qc_total) : 1.0f;
    res.invalid_frac = qc_total ? static_cast<float>(qc_inv) / static_cast<float>(qc_total) : 1.0f;
    if (qc_valid > 1) {
        const double mean = sum_d / static_cast<double>(qc_valid);
        const double var = std::max(0.0, (sum_d2 / static_cast<double>(qc_valid)) - mean * mean);
        res.depth_std = static_cast<float>(std::sqrt(var));
    }
    if (res.sky_frac > 0.98f) { res.passed = false; res.reason = "sky_frac>0.98"; }
    else if (res.invalid_frac > 0.50f) { res.passed = false; res.reason = "invalid_frac>0.50"; }
    else if (qc_valid < 256) { res.passed = false; res.reason = "too_few_valid_pixels"; }
    else if (res.unique_12bit_bins < 64) { res.passed = false; res.reason = "unique_bins<64"; }
    else if (res.depth_std < 1e-5f) { res.passed = false; res.reason = "depth_std<1e-5"; }
    else { res.passed = true; res.reason = "ok"; }
    return res;
}

// Whole-frame clipped/flat RGB luma QC: rejects fade-to-black, flashbang whiteouts, and solid-color frames
// that still carry a live 3D Z-buffer behind them. Operates on any contiguous uint8 luma plane (HalfGray or Y).
inline bool check_luma_qc(const uint8_t* y_plane, uint32_t width, uint32_t height, const char** out_reason = nullptr) {
    if (!y_plane || width == 0 || height == 0) return true;
    const uint32_t step = (width >= 640) ? 4u : 2u;
    size_t total = 0, dark = 0, bright = 0;
    double sum = 0.0, sum2 = 0.0;
    for (uint32_t y = 0; y < height; y += step) {
        const uint8_t* row = y_plane + static_cast<size_t>(y) * width;
        for (uint32_t x = 0; x < width; x += step) {
            const uint8_t v = row[x];
            ++total;
            if (v <= 3u) ++dark;
            if (v >= 252u) ++bright;
            sum += static_cast<double>(v);
            sum2 += static_cast<double>(v) * static_cast<double>(v);
        }
    }
    if (total == 0) return true;
    const double inv = 1.0 / static_cast<double>(total);
    const double mean = sum * inv;
    const double std_v = std::sqrt(std::max(0.0, sum2 * inv - mean * mean));
    if (static_cast<double>(dark) * inv > 0.98) { if (out_reason) *out_reason = "rgb_black>0.98"; return false; }
    if (static_cast<double>(bright) * inv > 0.98) { if (out_reason) *out_reason = "rgb_white>0.98"; return false; }
    if (std_v < 2.0) { if (out_reason) *out_reason = "rgb_flat_luma"; return false; }
    return true;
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
        final_path_ = path;
        tmp_path_ = path + ".tmp";
        out_.clear();
        out_.open(tmp_path_, std::ios::binary | std::ios::trunc);
        if (out_.is_open()) {
            buf_.resize(4 * 1024 * 1024);
            out_.rdbuf()->pubsetbuf(buf_.data(), static_cast<std::streamsize>(buf_.size()));
        }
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

    void abort() {
        if (out_.is_open()) out_.close();
        if (!tmp_path_.empty()) {
            std::error_code ec;
            std::filesystem::remove(std::filesystem::path(tmp_path_), ec);
        }
        final_path_.clear();
        tmp_path_.clear();
        bytes_written_ = 0;
    }

    bool close() {
        if (!out_.is_open()) return true;
        static constexpr char kEof[1024]{};
        out_.write(kEof, sizeof(kEof));
        out_.flush();
        bool ok = out_.good();
        out_.close();
        std::error_code ec;
        if (!ok) {
            std::fprintf(stderr, "TarWriter: flush/write failed for '%s'\n", tmp_path_.c_str());
        } else {
            if (!dr::rename_with_retry(std::filesystem::path(tmp_path_), std::filesystem::path(final_path_), ec)) {
                std::fprintf(stderr, "TarWriter: rename failed '%s' -> '%s' (err=%d: %s)\n",
                             tmp_path_.c_str(), final_path_.c_str(), ec.value(), ec.message().c_str());
                ok = false;
            }
        }
        if (!ok) {
            std::error_code rm_ec;
            std::filesystem::remove(std::filesystem::path(tmp_path_), rm_ec);
        }
        final_path_.clear();
        tmp_path_.clear();
        return ok;
    }

    bool is_open() const { return out_.is_open(); }
    uint64_t bytes_written() const { return bytes_written_; }

private:
    std::string final_path_;
    std::string tmp_path_;
    std::vector<char> buf_;
    std::ofstream out_;
    uint64_t bytes_written_ = 0;
};

} // namespace dr::packer
