#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

namespace dr {

struct DepthRegion {
    float left = 0, top = 0, width = 0, height = 0;
};

struct DepthCandidate {
    uint64_t key = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t draw_calls = 0;
    uint32_t prev_draw_calls = 0;
    uint32_t clears = 0;
    uint32_t prev_clears = 0;
    uint32_t draws_since_clear = 0;
    uint32_t best_clear_snap_draws = 0;
    uint64_t last_frame = 0;
    DepthRegion region;
    float last_clear_depth = std::numeric_limits<float>::quiet_NaN();
};

class DepthHeuristic {
public:
    void begin_frame(uint64_t frame_idx) {
        current_frame_ = frame_idx;
        for (auto& c : candidates_) {
            if (c.draw_calls > 0) c.prev_draw_calls = c.draw_calls;
            if (c.draw_calls > 0 || c.clears > 0) c.prev_clears = c.clears;
            c.draw_calls = 0;
            c.clears = 0;
            c.draws_since_clear = 0;
            c.best_clear_snap_draws = 0;
        }
    }

    void record_bind(uint64_t key, uint32_t w, uint32_t h, uint32_t swap_w, uint32_t swap_h) {
        if (!key || !is_plausible_size(w, h, swap_w, swap_h)) return;
        auto& c = get_or_add(key, w, h);
        if (c.draw_calls == 0) c.draw_calls = 1;
        c.last_frame = current_frame_;
    }

    void record_draws(uint64_t key, uint32_t count, uint32_t w, uint32_t h, uint32_t swap_w, uint32_t swap_h) {
        if (!key || count == 0 || !is_plausible_size(w, h, swap_w, swap_h)) return;
        auto& c = get_or_add(key, w, h);
        c.draw_calls += count;
        c.draws_since_clear += count;
        c.last_frame = current_frame_;
    }

    void record_draw(uint64_t key, uint32_t w, uint32_t h, uint32_t swap_w, uint32_t swap_h) {
        record_draws(key, 1, w, h, swap_w, swap_h);
    }

    // Returns true if the pass ending at this clear is the richest 3D pass seen so far this frame.
    // Protects the main world snapshot from being overwritten by smaller skybox/viewmodel/UI passes.
    bool should_snapshot_before_clear(uint64_t key, uint32_t min_draws = 1) {
        for (auto& c : candidates_) {
            if (c.key != key) continue;
            if (c.draws_since_clear >= min_draws && c.draws_since_clear > c.best_clear_snap_draws) {
                c.best_clear_snap_draws = c.draws_since_clear;
                return true;
            }
            return false;
        }
        return false;
    }

    // True only when the snapshotted pre-clear pass was at least as rich as what followed it.
    // If a strictly richer main-world pass ran after the clear, read the live depth buffer directly.
    bool prefer_clear_snap(uint64_t key) const {
        for (const auto& c : candidates_) {
            if (c.key == key) {
                return c.best_clear_snap_draws > 0 && c.best_clear_snap_draws >= c.draws_since_clear;
            }
        }
        return false;
    }

    uint32_t draws_after_clear(uint64_t key) const {
        for (const auto& c : candidates_) {
            if (c.key == key) return c.draws_since_clear;
        }
        return 0;
    }

    // True only when the previous completed frame cleared this depth buffer >=2 times
    // (distinguishes genuine mid-frame viewmodel/overlay clears from a single start-of-frame clear
    // in multithreaded/pipelined DX12/Vulkan engines).
    bool has_multi_clear_history(uint64_t key) const {
        for (const auto& c : candidates_) {
            if (c.key == key) return c.prev_clears >= 2;
        }
        return false;
    }

    void record_clear(uint64_t key, uint32_t w, uint32_t h, uint32_t swap_w, uint32_t swap_h,
                      float clear_depth = std::numeric_limits<float>::quiet_NaN()) {
        if (!key || !is_plausible_size(w, h, swap_w, swap_h)) return;
        auto& c = get_or_add(key, w, h);
        c.clears++;
        c.draws_since_clear = 0;
        if (std::isfinite(clear_depth)) c.last_clear_depth = clear_depth;
        c.last_frame = current_frame_;
    }

    void set_region(uint64_t key, DepthRegion region) {
        for (auto& c : candidates_) {
            if (c.key != key) continue;
            c.region = region;
            break;
        }
    }

    // Prune stale candidates not seen for > 120 frames
    void end_frame_prune() {
        candidates_.erase(
            std::remove_if(candidates_.begin(), candidates_.end(), [&](const DepthCandidate& c) {
                return (current_frame_ > c.last_frame + 120);
            }),
            candidates_.end());
    }

    std::vector<DepthCandidate> ranked_candidates() const {
        std::vector<DepthCandidate> out;
        for (const auto& c : candidates_) {
            if (c.last_frame == current_frame_ && c.draw_calls > 0) {
                out.push_back(c);
            }
        }
        if (out.empty()) {
            for (const auto& c : candidates_) {
                if (current_frame_ <= c.last_frame + 3 && c.prev_draw_calls > 0) {
                    DepthCandidate copy = c;
                    copy.draw_calls = c.prev_draw_calls;
                    out.push_back(copy);
                }
            }
        }
        std::sort(out.begin(), out.end(), [](const DepthCandidate& a, const DepthCandidate& b) {
            if (a.draw_calls != b.draw_calls) return a.draw_calls > b.draw_calls;
            return (a.width * a.height) > (b.width * b.height);
        });
        return out;
    }

    static bool is_plausible_size(uint32_t w, uint32_t h, uint32_t swap_w, uint32_t swap_h) {
        if (w < 64 || h < 64 || swap_w == 0 || swap_h == 0) return false;
        if (w < swap_w / 2 || h < swap_h / 2) return false;
        const float aspect_d = static_cast<float>(w) / static_cast<float>(h);
        const float aspect_s = static_cast<float>(swap_w) / static_cast<float>(swap_h);
        return std::fabs(aspect_d - aspect_s) <= aspect_s * 0.15f;
    }

private:
    DepthCandidate& get_or_add(uint64_t key, uint32_t w, uint32_t h) {
        for (auto& c : candidates_) {
            if (c.key == key) {
                c.width = w;
                c.height = h;
                return c;
            }
        }
        candidates_.push_back({key, w, h, 0, 0, 0, 0, 0, 0, current_frame_});
        return candidates_.back();
    }

    uint64_t current_frame_ = 0;
    std::vector<DepthCandidate> candidates_;
};

} // namespace dr

