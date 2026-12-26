#pragma once
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

namespace dr {

inline constexpr float kTwoPi = 6.2831853071795864769f;
inline constexpr float kPhaseCycles = 8.0f;

inline float saturate(float v) {
    if (!std::isfinite(v)) return v > 0.0f ? 1.0f : 0.0f;
    return std::clamp(v, 0.0f, 1.0f);
}

inline uint8_t to_u8(float v) {
    return static_cast<uint8_t>(std::lround(saturate(v) * 255.0f));
}

// Converts hardware depth [0, 1] to normalized linear depth [0, 1]
inline float linearize_depth(float d, float z_near, float z_far, bool reversed_z) {
    d = saturate(d);
    if (reversed_z) d = 1.0f - d;
    if (!std::isfinite(z_near) || !std::isfinite(z_far)) return d;
    const float denom = z_far - d * (z_far - z_near);
    if (!std::isfinite(denom) || denom <= 1e-6f) return 1.0f;
    const float z_view = (z_near * z_far) / denom;
    return saturate((z_view - z_near) / std::max(z_far - z_near, 1e-6f));
}

// Mode 2: Continuous phase encoding resilient to lossy YUV 4:2:0 H.264 compression.
// R = coarse depth, G/B = quadrature cosine/sine waves at kPhaseCycles.
inline void encode_color_phase(float d, uint8_t& r, uint8_t& g, uint8_t& b) {
    d = saturate(d);
    const float theta = kTwoPi * kPhaseCycles * d;
    r = to_u8(d);
    g = to_u8(0.5f + 0.5f * std::cos(theta));
    b = to_u8(0.5f + 0.5f * std::sin(theta));
}

inline float decode_color_phase(uint8_t r, uint8_t g, uint8_t b) {
    const float d_coarse = static_cast<float>(r) / 255.0f;
    const float cx = (static_cast<float>(g) / 255.0f) * 2.0f - 1.0f;
    const float sy = (static_cast<float>(b) / 255.0f) * 2.0f - 1.0f;
    float phi = std::atan2(sy, cx); // [-pi, pi]
    if (phi < 0.0f) phi += kTwoPi;
    const float frac = phi / kTwoPi; // [0, 1)
    const float k = std::round(kPhaseCycles * d_coarse - frac);
    return saturate((k + frac) / kPhaseCycles);
}

// Mode 3: Exact 24-bit integer packing (all 16,777,216 depth levels).
inline void encode_rgb24(float d, uint8_t& r, uint8_t& g, uint8_t& b) {
    const uint32_t u24 = static_cast<uint32_t>(std::clamp(std::llround(static_cast<double>(saturate(d)) * 16777215.0), 0LL, 16777215LL));
    r = static_cast<uint8_t>((u24 >> 16) & 0xFF);
    g = static_cast<uint8_t>((u24 >> 8) & 0xFF);
    b = static_cast<uint8_t>(u24 & 0xFF);
}

inline float decode_rgb24(uint8_t r, uint8_t g, uint8_t b) {
    const uint32_t u24 = (static_cast<uint32_t>(r) << 16) | (static_cast<uint32_t>(g) << 8) | static_cast<uint32_t>(b);
    return static_cast<float>(static_cast<double>(u24) / 16777215.0);
}

// Mode 3: Bit-exact IEEE-754 float32 packed little-endian into RGBA8 bytes.
inline void encode_raw_float32_rgba8(float d, uint8_t& r, uint8_t& g, uint8_t& b, uint8_t& a) {
    const uint32_t bits = std::bit_cast<uint32_t>(d);
    r = static_cast<uint8_t>(bits & 0xFFu);
    g = static_cast<uint8_t>((bits >> 8) & 0xFFu);
    b = static_cast<uint8_t>((bits >> 16) & 0xFFu);
    a = static_cast<uint8_t>((bits >> 24) & 0xFFu);
}

inline float decode_raw_float32_rgba8(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    const uint32_t bits = static_cast<uint32_t>(r) | (static_cast<uint32_t>(g) << 8) |
                          (static_cast<uint32_t>(b) << 16) | (static_cast<uint32_t>(a) << 24);
    return std::bit_cast<float>(bits);
}

struct DepthFrameStats {
    float min_val = 0.0f;
    float p50_val = 0.0f;
    float max_val = 0.0f;
    float sky_frac = 0.0f;
    float post_clear_frac = 0.0f; // Fraction of pixels tagged with sign bit (composited post-clear pass)
};

// Fast strided depth statistics for ML per-frame sidecar telemetry (~32K samples at 1080p).
inline DepthFrameStats compute_depth_stats(const float* data, size_t count, float clear_depth) {
    DepthFrameStats out{};
    if (!data || count == 0) return out;
    const size_t stride = std::max<size_t>(1, count / 32768);
    const bool have_clear = std::isfinite(clear_depth);
    std::vector<float> samples;
    samples.reserve(count / stride + 1);
    size_t total = 0;
    size_t sky = 0;
    size_t post_clear = 0;
    float lo = std::numeric_limits<float>::infinity();
    float hi = -std::numeric_limits<float>::infinity();
    for (size_t i = 0; i < count; i += stride) {
        const float raw = data[i];
        if (!std::isfinite(raw)) continue;
        ++total;
        if (std::signbit(raw)) ++post_clear;
        const float v = std::fabs(raw);
        if (have_clear && std::fabs(v - clear_depth) <= 1e-7f) ++sky;
        if (v < lo) lo = v;
        if (v > hi) hi = v;
        samples.push_back(v);
    }
    if (samples.empty()) return out;
    std::nth_element(samples.begin(), samples.begin() + samples.size() / 2, samples.end());
    out.min_val = lo;
    out.p50_val = samples[samples.size() / 2];
    out.max_val = hi;
    out.sky_frac = total ? static_cast<float>(sky) / static_cast<float>(total) : 0.0f;
    out.post_clear_frac = total ? static_cast<float>(post_clear) / static_cast<float>(total) : 0.0f;
    return out;
}

struct AutoDepthConfig {
    bool linearize = true;
    bool reversed_z = true;
    float z_near = 0.1f;
    float z_far = 500.0f;
};

struct AutoDepthSearchResult : AutoDepthConfig {
    float score = 0.0f;
    float spread = 0.0f;
    float active_frac = 0.0f;
};

inline void ratio_to_z_range(double ratio, bool reversed_z, float& out_near, float& out_far) {
    ratio = std::clamp(ratio, 1.2, 500000.0);
    double zn = reversed_z ? 0.1 : 0.5;
    double zf = zn * ratio;
    if (zf < 10.0) {
        zf = 10.0;
        zn = std::clamp(zf / ratio, 0.01, 9.9);
    } else if (zf > 10000.0) {
        zf = 10000.0;
        zn = std::clamp(zf / ratio, 0.01, 9.9);
    }
    out_near = static_cast<float>(zn);
    out_far = static_cast<float>(zf);
}

// Scores how well a mapped [0, 255] depth preview grid exhibits real 3D depth structure:
// wide non-clipped dynamic range, high 32-bin histogram entropy, many distinct depth levels,
// and locally smooth 2D geometry (penalizes blank, flat/binary HUD, clipped, and pure-noise buffers).
inline float score_depth_preview_grid(const uint8_t* grid, uint32_t w, uint32_t h,
                                      float* out_spread = nullptr, float* out_active_frac = nullptr) {
    if (out_spread) *out_spread = 0.0f;
    if (out_active_frac) *out_active_frac = 0.0f;
    const size_t n = static_cast<size_t>(w) * h;
    if (!grid || n < 16) return 0.0f;

    uint32_t hist[256]{};
    uint32_t hist32[32]{};
    uint32_t n_interior = 0;
    for (size_t i = 0; i < n; ++i) {
        const uint8_t v = grid[i];
        ++hist[v];
        if (v > 0 && v < 255) {
            ++hist32[v >> 3];
            ++n_interior;
        }
    }
    const float active_frac = static_cast<float>(n_interior) / static_cast<float>(n);
    if (out_active_frac) *out_active_frac = active_frac;
    if (n_interior < 16) return 0.0f;

    uint32_t unique_levels = 0;
    for (int v = 1; v < 255; ++v) {
        if (hist[v] > 0) ++unique_levels;
    }

    // 10th and 90th percentile over non-clipped interior pixels.
    const uint32_t t10 = n_interior / 10;
    const uint32_t t90 = (n_interior * 9) / 10;
    uint32_t cum = 0;
    int p10 = 1, p90 = 254;
    bool got10 = false;
    for (int v = 1; v < 255; ++v) {
        cum += hist[v];
        if (!got10 && cum > t10) { p10 = v; got10 = true; }
        if (cum >= t90) { p90 = v; break; }
    }
    const float span_u8 = static_cast<float>(std::max(0, p90 - p10));
    const float spread = span_u8 / 255.0f;
    if (out_spread) *out_spread = spread;
    if (span_u8 < 2.0f) return 0.0f;

    // 32-bin Shannon entropy [0..5 bits] rewards smooth spread across the full tonal range,
    // not values clustered inside a narrow band.
    double h32 = 0.0;
    const double inv_int = 1.0 / static_cast<double>(n_interior);
    for (int b = 0; b < 32; ++b) {
        if (hist32[b] == 0) continue;
        const double p = static_cast<double>(hist32[b]) * inv_int;
        h32 -= p * std::log2(p);
    }

    // 2D spatial coherence: real 3D surfaces have small neighbor-to-neighbor steps relative to global spread.
    float coherence = 1.0f;
    if (w >= 4 && h >= 4) {
        uint32_t diff_hist[256]{};
        uint32_t diff_count = 0;
        for (uint32_t y = 0; y + 1 < h; ++y) {
            const uint8_t* row = grid + static_cast<size_t>(y) * w;
            const uint8_t* next = row + w;
            for (uint32_t x = 0; x + 1 < w; ++x) {
                const uint8_t c = row[x];
                if (c == 0 || c == 255) continue;
                const uint8_t r = row[x + 1];
                if (r > 0 && r < 255) {
                    ++diff_hist[std::abs(static_cast<int>(c) - static_cast<int>(r))];
                    ++diff_count;
                }
                const uint8_t b = next[x];
                if (b > 0 && b < 255) {
                    ++diff_hist[std::abs(static_cast<int>(c) - static_cast<int>(b))];
                    ++diff_count;
                }
            }
        }
        if (diff_count >= 16) {
            uint32_t dcum = 0;
            const uint32_t mid = diff_count / 2;
            int med_diff = 0;
            for (int d = 0; d < 256; ++d) {
                dcum += diff_hist[d];
                if (dcum > mid) { med_diff = d; break; }
            }
            // For uniform white noise, med_diff / (p90 - p10) ≈ (1 - 1/sqrt(2)) / 0.80 ≈ 0.366;
            // real piecewise-smooth 3D surfaces sit around 0.01..0.08.
            const float rel_roughness = static_cast<float>(med_diff) / std::max(span_u8, 1.0f);
            coherence = std::clamp(1.0f - 3.0f * rel_roughness, 0.0f, 1.0f);
        }
    }

    const float active_weight = std::sqrt(std::clamp(active_frac / 0.20f, 0.0f, 1.0f));
    const float level_weight = std::clamp(static_cast<float>(unique_levels) / 8.0f, 0.0f, 1.0f);
    return static_cast<float>(h32) * (0.35f + 0.65f * spread) * active_weight *
           (0.10f + 0.90f * coherence) * level_weight;
}

// Exhaustively searches (linearize, reversed_z, z_far/z_near) permutations on raw [0, 1] depth
// samples without relying on graphics-API assumptions. Flip-Y is intentionally untouched.
inline AutoDepthSearchResult search_best_depth_config(
    const float* raw_depth, uint32_t w, uint32_t h,
    float observed_clear_depth = std::numeric_limits<float>::quiet_NaN()) {
    AutoDepthSearchResult best{};
    const size_t n = static_cast<size_t>(w) * h;
    if (!raw_depth || n < 16) return best;

    // Pre-clamp raw depth and collect interior samples (away from 0.0/1.0 clear planes) for analytical R50.
    std::vector<float> clamped(n);
    std::vector<float> interior;
    interior.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        const float d = saturate(std::fabs(raw_depth[i]));
        clamped[i] = d;
        if (d > 1e-6f && d < 1.0f - 1e-6f) interior.push_back(d);
    }

    float d50 = 0.5f;
    const bool have_interior = interior.size() >= 16;
    if (have_interior) {
        std::nth_element(interior.begin(), interior.begin() + interior.size() / 2, interior.end());
        d50 = interior[interior.size() / 2];
    }

    std::vector<uint8_t> mapped(n);
    const bool clear_hints_rev = std::isfinite(observed_clear_depth) && observed_clear_depth < 0.05f;
    const bool clear_hints_fwd = std::isfinite(observed_clear_depth) && observed_clear_depth > 0.95f;

    auto evaluate = [&](bool linearize, bool reversed_z, float zn, float zf) {
        for (size_t i = 0; i < n; ++i) {
            const float y = linearize ? linearize_depth(clamped[i], zn, zf, reversed_z) : clamped[i];
            mapped[i] = to_u8(y);
        }
        float spread = 0.0f, active = 0.0f;
        float score = score_depth_preview_grid(mapped.data(), w, h, &spread, &active);
        if (score > 0.0f) {
            // Mild tie-breakers only; never override a real spread/entropy winner.
            if (!linearize && score > 1.5f) score += 0.08f;
            if (linearize && score > 0.5f) {
                if ((reversed_z && clear_hints_rev) || (!reversed_z && clear_hints_fwd)) {
                    score += 0.12f;
                }
            }
        }
        if (score > best.score) {
            best.linearize = linearize;
            best.reversed_z = reversed_z;
            best.z_near = zn;
            best.z_far = zf;
            best.score = score;
            best.spread = spread;
            best.active_frac = active;
        }
    };

    // 1) Raw (already-linear) depth permutation
    evaluate(false, false, 0.1f, 500.0f);

    // 2) Linearized permutations across both Forward-Z and Reversed-Z over the full R = z_far/z_near space
    static constexpr double kRatioGrid[] = {
        1.5, 2.5, 4.0, 6.5, 10.0, 16.0, 25.0, 40.0, 65.0, 100.0,
        160.0, 250.0, 400.0, 650.0, 1000.0, 1600.0, 2500.0, 4000.0, 6500.0, 10000.0,
        16000.0, 25000.0, 40000.0, 65000.0, 100000.0, 200000.0, 400000.0
    };
    for (bool rev : {false, true}) {
        // Exact analytical median-centered ratio for this Z direction
        if (have_interior) {
            const double dp = rev ? (1.0 - static_cast<double>(d50)) : static_cast<double>(d50);
            if (dp > 1e-6 && dp < 1.0 - 1e-6) {
                float zn = 0.1f, zf = 500.0f;
                ratio_to_z_range(dp / (1.0 - dp), rev, zn, zf);
                evaluate(true, rev, zn, zf);
            }
        }
        for (double r : kRatioGrid) {
            float zn = 0.1f, zf = 500.0f;
            ratio_to_z_range(r, rev, zn, zf);
            evaluate(true, rev, zn, zf);
        }
    }

    return best;
}

// Solves directly for z_near/z_far so the median scene depth maps to mid-gray (0.5).
// LinearizeDepth(d) = d / (d + R * (1 - d)) where R = z_far / z_near:
//   - larger R -> darker output; smaller R -> brighter output
//   - exact ratio placing median hardware depth d50 at 0.5 is R = d50 / (1 - d50).
inline AutoDepthConfig compute_auto_depth_config(int32_t backend, bool cur_linearize, bool cur_reversed_z,
                                                 float cur_z_near, float cur_z_far,
                                                 const std::vector<uint8_t>& lumas,
                                                 float observed_clear_depth = std::numeric_limits<float>::quiet_NaN()) {
    const bool is_gl = (backend == 2);
    const bool rev_z = std::isfinite(observed_clear_depth) ? (observed_clear_depth < 0.5f) : !is_gl;
    AutoDepthConfig out{};
    out.linearize = true;
    out.reversed_z = rev_z;
    const float default_near = rev_z ? 0.1f : 0.5f;
    const float default_far = rev_z ? 500.0f : 150.0f;
    out.z_near = default_near;
    out.z_far = default_far;

    if (lumas.size() < 16) return out;

    const double safe_near = (std::isfinite(cur_z_near) && cur_z_near > 1e-4f)
        ? static_cast<double>(cur_z_near)
        : static_cast<double>(default_near);
    const double safe_far = (std::isfinite(cur_z_far) && cur_z_far > safe_near)
        ? static_cast<double>(cur_z_far)
        : static_cast<double>(default_far);
    const double cur_ratio = std::clamp(safe_far / safe_near, 1.01, 1e6);

    std::vector<double> depths;
    depths.reserve(lumas.size());
    for (uint8_t v : lumas) {
        if (v == 0 || v == 255) continue; // Ignore clipped black/white pixels (e.g. skybox/near-clip)
        const double y = static_cast<double>(v) / 255.0;
        double d = cur_linearize
            ? (y * cur_ratio) / (1.0 + y * (cur_ratio - 1.0))
            : y;
        if (cur_linearize) {
            if (out.reversed_z != cur_reversed_z) d = 1.0 - d;
        } else if (out.reversed_z) {
            d = 1.0 - d;
        }
        depths.push_back(std::clamp(d, 1e-6, 1.0 - 1e-6));
    }

    double target_ratio = static_cast<double>(default_far / default_near);
    const bool flipped_z = cur_linearize && (out.reversed_z != cur_reversed_z);
    if (depths.size() >= 16 && (!flipped_z || depths.size() * 10 >= lumas.size())) {
        std::nth_element(depths.begin(), depths.begin() + depths.size() / 2, depths.end());
        const double d50 = depths[depths.size() / 2];
        target_ratio = std::clamp(d50 / (1.0 - d50), 1.2, 500000.0);
    } else if (!flipped_z) {
        // Almost all pixels were clipped to 0 or 255: step ratio in the direction that unclips them.
        std::vector<uint8_t> sorted = lumas;
        std::nth_element(sorted.begin(), sorted.begin() + sorted.size() / 2, sorted.end());
        const uint8_t p50 = sorted[sorted.size() / 2];
        if (p50 < 128) {
            target_ratio = std::max(1.2, cur_ratio / 8.0);
        } else {
            target_ratio = std::min(500000.0, cur_ratio * 8.0);
        }
    }

    double zn = default_near;
    double zf = zn * target_ratio;
    if (zf < 10.0) {
        zf = 10.0;
        zn = std::clamp(zf / target_ratio, 0.01, 9.9);
    } else if (zf > 10000.0) {
        zf = 10000.0;
        zn = std::clamp(zf / target_ratio, 0.01, 9.9);
    }
    out.z_near = static_cast<float>(zn);
    out.z_far = static_cast<float>(zf);
    return out;
}

} // namespace dr

