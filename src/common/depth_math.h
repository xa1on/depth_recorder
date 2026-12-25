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

// Solves directly for z_near/z_far so the median scene depth maps to mid-gray (0.5).
// LinearizeDepth(d) = d / (d + R * (1 - d)) where R = z_far / z_near:
//   - larger R -> darker output; smaller R -> brighter output
//   - exact ratio placing median hardware depth d50 at 0.5 is R = d50 / (1 - d50).
inline AutoDepthConfig compute_auto_depth_config(int32_t backend, bool cur_linearize, bool cur_reversed_z,
                                                 float cur_z_near, float cur_z_far,
                                                 const std::vector<uint8_t>& lumas) {
    const bool is_gl = (backend == 2);
    AutoDepthConfig out{};
    out.linearize = true;
    out.reversed_z = !is_gl;
    const float default_near = is_gl ? 0.5f : 0.1f;
    const float default_far = is_gl ? 150.0f : 500.0f;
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

