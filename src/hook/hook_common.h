#pragma once
#include "common/config.h"
#include "common/ipc_ring.h"
#include "depth_heuristic.h"
#include "fps_overlay_font.h"
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <emmintrin.h>
#include <mutex>
#include <string>

namespace dr {

inline std::mutex& ipc_mutex() {
    static std::mutex m;
    return m;
}

inline std::mutex& hook_lifecycle_mutex() {
    static std::mutex m;
    return m;
}

struct alignas(64) DetourStripe {
    std::atomic<int32_t> count{0};
};

inline constexpr size_t kDetourStripes = 16;

inline DetourStripe* detour_stripes() {
    static DetourStripe stripes[kDetourStripes]{};
    return stripes;
}

inline size_t current_detour_stripe() {
    thread_local size_t idx = (static_cast<size_t>(GetCurrentThreadId()) * 2654435761u) & (kDetourStripes - 1);
    return idx;
}

inline int32_t active_detour_count() {
    int32_t total = 0;
    DetourStripe* s = detour_stripes();
    for (size_t i = 0; i < kDetourStripes; ++i) {
        total += s[i].count.load(std::memory_order_acquire);
    }
    return total;
}

inline std::atomic<bool>& unload_requested() {
    static std::atomic<bool> flag{false};
    return flag;
}

struct DetourScope {
    DetourStripe& stripe;
    DetourScope() : stripe(detour_stripes()[current_detour_stripe()]) {
        stripe.count.fetch_add(1, std::memory_order_relaxed);
    }
    ~DetourScope() {
        stripe.count.fetch_sub(1, std::memory_order_release);
    }
    DetourScope(const DetourScope&) = delete;
    DetourScope& operator=(const DetourScope&) = delete;
};

inline void ensure_ipc_connected(SharedConfigView& cfg_view, IpcRing& ring) {
    if (cfg_view.get() && ring.event_handle()) return;
    std::lock_guard lock(ipc_mutex());
    if (cfg_view.get() && ring.event_handle()) return;

    static ULONGLONG last_retry_ms = 0;
    static bool logged_ring_err = false;
    const ULONGLONG now_ms = GetTickCount64();
    if (!cfg_view.get()) {
        if (last_retry_ms != 0 && (now_ms - last_retry_ms) < 250) return;
        last_retry_ms = now_ms;
        if (!cfg_view.open_or_create(false)) return;
        logged_ring_err = false;
    }
    if (!ring.event_handle()) {
        if (!ring.open_or_create(false)) {
            if (!logged_ring_err && cfg_view.get()) {
                logged_ring_err = true;
                log_push(cfg_view.get(), "IPC", "Failed to open frame ring (err=%lu)", GetLastError());
            }
        } else {
            logged_ring_err = false;
        }
    }
}

struct DepthSelection {
    uint64_t pinned_key = 0;
    uint32_t selected_index = 0;
    LONG last_cycle_seq = -1;
    LONG pending_cycles = 0;
};

inline double tick_fps_and_telemetry(SharedConfig* cfg, int32_t backend_id, int64_t& last_qpc,
                                     int64_t qpc_freq, double& smoothed_fps,
                                     DepthSelection& depth_sel, int64_t& out_now_qpc) {
    out_now_qpc = qpc_now();

    if (last_qpc != 0 && qpc_freq > 0) {
        const double dt = static_cast<double>(out_now_qpc - last_qpc) / static_cast<double>(qpc_freq);
        if (dt > 1e-5) {
            const double inst_fps = 1.0 / dt;
            smoothed_fps = (smoothed_fps <= 0.0) ? inst_fps : (smoothed_fps * 0.85 + inst_fps * 0.15);
        }
    }
    last_qpc = out_now_qpc;
    const double fps = smoothed_fps > 0.0 ? smoothed_fps : 60.0;

    if (cfg) {
        InterlockedExchange(&cfg->hooked_pid, static_cast<LONG>(GetCurrentProcessId()));
        const LONG prev_backend = InterlockedExchange(&cfg->active_backend, backend_id);
        if (prev_backend != backend_id) {
            const char* name = backend_id == 1 ? "DX11" : backend_id == 2 ? "GL" : backend_id == 3 ? "VK" : "DX12";
            log_push(cfg, name, "Hook active (pid=%lu)", GetCurrentProcessId());
        }
        InterlockedExchange(&cfg->current_fps_x10, static_cast<LONG>(fps * 10.0));
        if (cfg->recording) InterlockedIncrement(&cfg->presented_frames);
        const LONG seq = cfg->cycle_depth_seq;
        if (depth_sel.last_cycle_seq < 0) {
            depth_sel.last_cycle_seq = seq;
        } else if (seq != depth_sel.last_cycle_seq) {
            const LONG delta = seq - depth_sel.last_cycle_seq;
            depth_sel.last_cycle_seq = seq;
            if (delta > 0) depth_sel.pending_cycles += delta;
        }
    }
    return fps;
}

inline bool select_depth_candidate(const std::vector<DepthCandidate>& ranked, SharedConfig* cfg,
                                   DepthSelection& sel, DepthCandidate& out_cand) {
    if (cfg) {
        const LONG prev_cnt = InterlockedExchange(&cfg->candidate_depth_count, static_cast<LONG>(ranked.size()));
        if (prev_cnt != static_cast<LONG>(ranked.size())) {
            log_push(cfg, "DEPTH", "Depth candidates: %zu", ranked.size());
        }
    }
    if (ranked.empty()) {
        sel.pinned_key = 0;
        sel.selected_index = 0;
        sel.pending_cycles = 0;
        return false;
    }

    size_t idx = 0;
    bool found_pinned = false;
    if (sel.pinned_key != 0) {
        for (size_t i = 0; i < ranked.size(); ++i) {
            if (ranked[i].key == sel.pinned_key) {
                idx = i;
                found_pinned = true;
                break;
            }
        }
    }
    if (!found_pinned) {
        idx = 0;
    }
    if (sel.pending_cycles > 0) {
        idx = (idx + static_cast<size_t>(sel.pending_cycles)) % ranked.size();
        sel.pending_cycles = 0;
    }
    const uint64_t prev_pinned = sel.pinned_key;
    sel.pinned_key = ranked[idx].key;
    sel.selected_index = static_cast<uint32_t>(idx);
    if (cfg) {
        InterlockedExchange(&cfg->selected_depth_index, static_cast<LONG>(sel.selected_index));
        if (sel.pinned_key != prev_pinned) {
            const auto& c = ranked[idx];
            log_push(cfg, "DEPTH", "Selected depth [%zu/%zu] %ux%u draws=%u clears=%u key=0x%llX",
                     idx + 1, ranked.size(), c.width, c.height, c.draw_calls, c.clears,
                     static_cast<unsigned long long>(c.key));
        }
    }
    out_cand = ranked[idx];
    return true;
}

inline uint64_t active_depth_key_for_clear(const std::vector<DepthCandidate>& ranked, const DepthSelection& sel) {
    if (sel.pinned_key != 0) {
        for (const auto& c : ranked) {
            if (c.key == sel.pinned_key) return sel.pinned_key;
        }
    }
    return ranked.empty() ? 0 : ranked[0].key;
}

inline bool should_capture_preview_now(int64_t now_qpc, int64_t qpc_freq, int64_t& last_preview_qpc) {
    if (qpc_freq <= 0) return true;
    if (last_preview_qpc == 0 || (now_qpc - last_preview_qpc) >= (qpc_freq / 6)) {
        last_preview_qpc = now_qpc;
        return true;
    }
    return false;
}

inline bool should_capture_recording_now(int64_t now_qpc, int64_t qpc_freq, uint32_t target_fps, int64_t& next_capture_qpc) {
    if (qpc_freq <= 0 || target_fps == 0) return true;
    const int64_t period = qpc_freq / std::clamp<uint32_t>(target_fps, 1, 240);
    if (period == 0) return true;
    if (!next_capture_qpc) next_capture_qpc = now_qpc;
    // Nearest-frame snapping (3/8 period early window) avoids 2x integer-multiple jitter
    // (e.g. 60->30 FPS) while preventing multi-frame lag at non-integer ratios (e.g. 85->55 FPS).
    const int64_t eligible = now_qpc + (period * 3) / 8;
    if (eligible < next_capture_qpc) return false;
    next_capture_qpc += ((eligible - next_capture_qpc) / period + 1) * period;
    return true;
}

struct CaptureCadence {
    LONG last_capture_generation = -1;
    int64_t last_preview_qpc = 0;
    int64_t last_cap_qpc = 0;
};

struct CaptureDecision {
    bool ipc_active = false;
    bool is_recording = false;
    bool is_preview = false;
    bool capture_now() const { return is_recording || is_preview; }
};

inline CaptureDecision decide_capture(SharedConfig* cfg, const IpcRing& ring, bool have_slot,
                                      int64_t now_qpc, int64_t qpc_freq, CaptureCadence& cadence) {
    CaptureDecision d{};
    d.ipc_active = (cfg && (cfg->recording != 0 || cfg->preview_enabled != 0) && ring.event_handle() != nullptr);
    if (cfg && cadence.last_capture_generation != cfg->capture_generation) {
        cadence.last_capture_generation = cfg->capture_generation;
        cadence.last_cap_qpc = 0;
        cadence.last_preview_qpc = 0;
    }
    if (!d.ipc_active) return d;
    if (cfg->recording != 0) {
        const bool due = should_capture_recording_now(now_qpc, qpc_freq,
                                                      static_cast<uint32_t>(cfg->target_rec_fps), cadence.last_cap_qpc);
        if (due && !have_slot) {
            InterlockedIncrement(&cfg->dropped_frames);
            return d;
        }
        d.is_recording = due;
    } else if (have_slot && cfg->preview_enabled != 0) {
        d.is_preview = should_capture_preview_now(now_qpc, qpc_freq, cadence.last_preview_qpc);
    }
    return d;
}

inline void publish_frame(IpcRing& ring, SharedConfig* cfg, const FrameHeader& hdr) {
    ring.commit_push(hdr);
    if (cfg && !hdr.is_preview_only && hdr.color_bytes && (hdr.has_depth || !cfg->depth_enabled) &&
        cfg->capture_generation == hdr.capture_generation && cfg->target_pid == static_cast<LONG>(hdr.producer_pid)) {
        InterlockedIncrement(&cfg->published_pairs);
    }
}

inline RecordingActivity recording_activity(const SharedConfig* cfg) {
    return cfg ? static_cast<RecordingActivity>(cfg->recording_activity) : RecordingActivity::Normal;
}

struct OverlayBitmapCache {
    std::string last_text;
    bool last_recording = false;
    int64_t last_update_qpc = 0;
    std::vector<uint8_t> rgba;
    uint32_t bw = 0;
    uint32_t bh = 0;

    bool update(double fps, double rec_fps, bool recording, RecordingActivity activity, int64_t now_qpc, int64_t qpc_freq) {
        // Throttle text re-rasterization to 4 Hz while always keeping a valid initial bitmap.
        if (bw > 0 && bh > 0 && last_recording == recording && qpc_freq > 0 &&
            last_update_qpc != 0 && (now_qpc - last_update_qpc) < (qpc_freq / 4)) {
            return false;
        }
        last_update_qpc = now_qpc;
        char text[48]{};
        if (recording && activity == RecordingActivity::WaitingForCapture) {
            std::snprintf(text, sizeof(text), "%.0f - rec: WAIT", fps);
        } else if (recording && activity == RecordingActivity::EncoderStalled) {
            std::snprintf(text, sizeof(text), "%.0f - rec: STALL", fps);
        } else if (recording) {
            std::snprintf(text, sizeof(text), "%.0f - rec: %.0f", fps, rec_fps);
        } else {
            std::snprintf(text, sizeof(text), "%.0f", fps);
        }
        if (bw > 0 && bh > 0 && last_recording == recording && last_text == text) {
            return false;
        }
        last_text = text;
        last_recording = recording;
        render_fps_bitmap(text, recording, rgba, bw, bh);
        return true;
    }
};

inline void compute_overlay_pixel_rect(uint32_t bw, uint32_t bh, uint32_t view_w, uint32_t view_h,
                                       OverlayCorner corner, int32_t& out_x, int32_t& out_y) {
    constexpr int32_t pad = 12;
    out_x = pad;
    out_y = pad;
    if (corner == OverlayCorner::TopRight || corner == OverlayCorner::BottomRight) {
        out_x = static_cast<int32_t>(view_w) - pad - static_cast<int32_t>(bw);
    }
    if (corner == OverlayCorner::BottomLeft || corner == OverlayCorner::BottomRight) {
        out_y = static_cast<int32_t>(view_h) - pad - static_cast<int32_t>(bh);
    }
}

inline void compute_overlay_ndc_rect(uint32_t bw, uint32_t bh, uint32_t view_w, uint32_t view_h,
                                     OverlayCorner corner, float out_ndc[4]) {
    int32_t px = 0, py = 0;
    compute_overlay_pixel_rect(bw, bh, view_w, view_h, corner, px, py);
    const float fw = static_cast<float>(view_w);
    const float fh = static_cast<float>(view_h);
    const float x0 = -1.0f + (2.0f * static_cast<float>(px)) / fw;
    const float y1 = 1.0f - (2.0f * static_cast<float>(py)) / fh;
    const float w_ndc = (2.0f * static_cast<float>(bw)) / fw;
    const float h_ndc = (2.0f * static_cast<float>(bh)) / fh;
    out_ndc[0] = x0;
    out_ndc[1] = y1 - h_ndc;
    out_ndc[2] = x0 + w_ndc;
    out_ndc[3] = y1;
}

inline void unpack_r10g10b10a2_to_bgra(const uint8_t* src, uint8_t* dst_bgra, size_t pixel_count, bool bgr_order) {
    const auto* p32 = reinterpret_cast<const uint32_t*>(src);
    for (size_t i = 0; i < pixel_count; ++i) {
        const uint32_t v = p32[i];
        const uint8_t c0 = static_cast<uint8_t>((v & 0x3FFu) >> 2);
        const uint8_t c1 = static_cast<uint8_t>(((v >> 10) & 0x3FFu) >> 2);
        const uint8_t c2 = static_cast<uint8_t>(((v >> 20) & 0x3FFu) >> 2);
        dst_bgra[i * 4 + 0] = bgr_order ? c0 : c2;
        dst_bgra[i * 4 + 1] = c1;
        dst_bgra[i * 4 + 2] = bgr_order ? c2 : c0;
        dst_bgra[i * 4 + 3] = 255;
    }
}

struct DepthConvertParams {
    uint32_t width;
    uint32_t height;
    uint32_t mode;
    uint32_t linearize;
    uint32_t reversed_z;
    float z_near;
    float z_far;
    float clear_depth;
    float source_scale_x;
    float source_scale_y;
    float source_left;
    float source_top;
    uint32_t composite_post_clear;
    uint32_t src_width;
    uint32_t src_height;
    uint32_t pad2;
};

static_assert(sizeof(DepthConvertParams) == 64);

inline DepthConvertParams make_depth_convert_params(uint32_t w, uint32_t h, uint32_t source_w, uint32_t source_h,
                                                     uint32_t mode, const SharedConfig* cfg,
                                                     const DepthRegion* region = nullptr,
                                                     bool composite_post_clear = false,
                                                     float clear_depth = 1.0f) {
    DepthConvertParams p{};
    p.width = w;
    p.height = h;
    p.mode = mode;
    p.linearize = cfg ? static_cast<uint32_t>(cfg->linearize) : 1;
    p.reversed_z = cfg ? static_cast<uint32_t>(cfg->reversed_z) : 1;
    p.z_near = read_z_near(cfg);
    p.z_far = read_z_far(cfg);
    p.clear_depth = clear_depth;
    p.source_scale_x = static_cast<float>(source_w) / static_cast<float>(w);
    p.source_scale_y = static_cast<float>(source_h) / static_cast<float>(h);
    p.composite_post_clear = composite_post_clear ? 1u : 0u;
    p.src_width = source_w;
    p.src_height = source_h;
    if (region && region->left >= 0 && region->top >= 0 && region->width >= 64 && region->height >= 64 &&
        region->left + region->width <= source_w && region->top + region->height <= source_h &&
        DepthHeuristic::is_plausible_size(static_cast<uint32_t>(region->width), static_cast<uint32_t>(region->height), w, h)) {
        p.source_left = region->left;
        p.source_top = region->top;
        p.source_scale_x = region->width / static_cast<float>(w);
        p.source_scale_y = region->height / static_cast<float>(h);
    }
    if (cfg && cfg->flip_depth_y != 0) {
        p.source_top += static_cast<float>(h) * p.source_scale_y;
        p.source_scale_y = -p.source_scale_y;
    }
    return p;
}

} // namespace dr
