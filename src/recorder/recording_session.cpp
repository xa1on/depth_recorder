#include "recording_session.h"
#include "common/depth_math.h"
#include "common/win32_utils.h"
#include "timeline.h"

#include <algorithm>
#include <cstring>
#include <filesystem>

namespace dr {

namespace {

class RecordingTimer {
public:
    RecordingTimer() : timer_(CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS)) {}
    ~RecordingTimer() { if (timer_) CloseHandle(timer_); }

    void wait_until(int64_t deadline, int64_t now, int64_t frequency) const {
        // Recheck Stop promptly at low target frame rates.
        const int64_t remaining = std::min(deadline - now, frequency / 100);
        if (timer_ && remaining > 0) {
            LARGE_INTEGER due{};
            due.QuadPart = -std::max<int64_t>(1, remaining * 10000000 / frequency);
            if (SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE)) {
                WaitForSingleObject(timer_, 15);
                return;
            }
        }
        Sleep(1);
    }

private:
    HANDLE timer_;
};

void update_preview(RecorderAppState& app, const FrameHeader& hdr, const uint8_t* depth) {
    const uint32_t step = std::max(1u, (std::max(hdr.width, hdr.height) + 319) / 320);
    const uint32_t width = (hdr.width + step - 1) / step;
    const uint32_t height = (hdr.height + step - 1) / step;
    const auto mode = static_cast<DepthMode>(hdr.depth_mode);
    const bool gray = mode == DepthMode::Gray8;
    const bool raw_f32 = mode == DepthMode::RawFloat32;
    const bool rgb24 = mode == DepthMode::Rgb24Lossless;
    const bool phase = mode == DepthMode::ColorPhase;
    const SharedConfig* cfg = app.config_view.get();
    const bool do_lin = cfg ? (cfg->linearize != 0) : true;
    const bool rev_z = cfg ? (cfg->reversed_z != 0) : true;
    const float z_near = read_z_near(cfg);
    const float z_far = read_z_far(cfg);
    std::vector<uint8_t> pixels(static_cast<size_t>(width) * height * 4);
    constexpr uint32_t raw_sub = 4;
    const uint32_t raw_w = (width + raw_sub - 1) / raw_sub;
    const uint32_t raw_h = (height + raw_sub - 1) / raw_sub;
    std::vector<float> raw_grid(static_cast<size_t>(raw_w) * raw_h, 0.0f);
    for (uint32_t y = 0; y < height; ++y) {
        const bool take_row = (y % raw_sub) == 0;
        const uint32_t ry = y / raw_sub;
        for (uint32_t x = 0; x < width; ++x) {
            const size_t source = static_cast<size_t>(y * step) * hdr.width + x * step;
            const auto* d = depth + source * (gray ? 1 : 4);
            auto* p = pixels.data() + (static_cast<size_t>(y) * width + x) * 4;
            float sample = 0.0f;
            if (raw_f32) {
                float val = 0.0f;
                std::memcpy(&val, d, sizeof(float));
                const bool post_clear = std::isfinite(val) && std::signbit(val);
                const float mag = std::fabs(val);
                sample = mag;
                const float shown = do_lin ? linearize_depth(mag, z_near, z_far, rev_z) : saturate(mag);
                const uint8_t u = to_u8(shown);
                if (post_clear) {
                    // Tint sign-bit masked (post-clear) pixels red in BGRA so viewmodel masking is visible
                    // and any accidental full-screen clear_snap misfire is immediately obvious.
                    p[0] = static_cast<uint8_t>(u / 3);
                    p[1] = static_cast<uint8_t>(u / 3);
                    p[2] = static_cast<uint8_t>(std::min(255, u / 2 + 128));
                } else {
                    p[0] = p[1] = p[2] = u;
                }
                p[3] = 255;
            } else {
                p[0] = gray ? d[0] : d[2];
                p[1] = gray ? d[0] : d[1];
                p[2] = d[0];
                p[3] = 255;
                if (take_row && (x % raw_sub) == 0) {
                    if (rgb24) sample = decode_rgb24(d[0], d[1], d[2]);
                    else if (phase) sample = decode_color_phase(d[0], d[1], d[2]);
                    else sample = static_cast<float>(d[0]) / 255.0f;
                }
            }
            if (take_row && (x % raw_sub) == 0) {
                raw_grid[static_cast<size_t>(ry) * raw_w + (x / raw_sub)] = sample;
            }
        }
    }
    const bool raw_is_lin = (gray || phase) && do_lin;
    std::lock_guard lock(app.preview_mutex);
    if (!app.show_preview || app.config_view.get()->capture_generation != hdr.capture_generation) return;
    app.preview_w = width;
    app.preview_h = height;
    app.preview_source_w = hdr.width;
    app.preview_source_h = hdr.height;
    app.preview_bgra.swap(pixels);
    app.preview_raw_depth.swap(raw_grid);
    app.preview_raw_w = raw_w;
    app.preview_raw_h = raw_h;
    app.preview_raw_is_linearized = raw_is_lin;
    app.preview_has_clear_depth = std::isfinite(hdr.clear_depth_value);
    app.preview_clear_depth = hdr.clear_depth_value;
    app.preview_generation = hdr.capture_generation;
    app.preview_seq++;
}

bool accept_preview(RecorderAppState& app, SharedConfig& cfg, const FrameHeader& hdr) {
    std::lock_guard lock(app.recording.mutex);
    auto& profile = app.recording.preview_profile;
    const bool same = profile.color_bytes && same_capture_format(profile, hdr);
    if (hdr.color_bytes) {
        if (!same) {
            app.encoder_ready_generation.store(-1);
            app.encoder_failed_generation.store(-1);
        }
        profile = hdr;
        InterlockedExchange(&cfg.preview_pair_generation, hdr.capture_generation);
        app.log.write("REC", "Preview ready: %ux%u color=%s depth=%u mode=%u depth_src=%ux%u fmt=%u clear=%.4g flags=0x%X gen=%ld",
                      hdr.width, hdr.height, hdr.color_is_rgba ? "RGBA" : "BGRA",
                      hdr.has_depth, hdr.depth_mode, hdr.depth_src_width, hdr.depth_src_height,
                      hdr.depth_src_format, hdr.clear_depth_value, hdr.capture_flags, hdr.capture_generation);
        return true;
    }
    if (same) return true;
    // A depth-only preview from a new format needs one fresh full pair.
    app.ready_generation.store(-1);
    app.encoder_ready_generation.store(-1);
    app.encoder_failed_generation.store(-1);
    profile = {};
    InterlockedExchange(&cfg.preview_pair_generation, -1);
    return false;
}

std::string query_process_exe_name(LONG pid) {
    if (pid <= 0) return {};
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
    if (!proc) return {};
    wchar_t buf[MAX_PATH]{};
    DWORD len = MAX_PATH;
    std::string out;
    if (QueryFullProcessImageNameW(proc, 0, buf, &len) && len > 0) {
        out = wide_to_utf8(std::filesystem::path(buf).filename().wstring());
    }
    CloseHandle(proc);
    return out;
}

const char* backend_id_name(LONG backend) {
    switch (backend) {
        case 1: return "DX11";
        case 2: return "OpenGL";
        case 3: return "Vulkan";
        case 4: return "DX12";
        default: return "Unknown";
    }
}

struct RecordingRequest {
    EncoderSettings settings;
    LONG generation;
    HWND window;
    int64_t start;
    bool drop_dead_frames;
};

void write_recording(RecorderAppState& app, FrameInbox& inbox, const RecordingRequest& request, uint64_t max_frames) {
    auto* cfg = app.config_view.get();
    const int64_t frequency = qpc_frequency();
    const int64_t readback_delay = std::clamp<int64_t>(2 * frequency / request.settings.fps, frequency / 80, frequency / 20);
    RecordingTimer timer;
    auto stop_time = [&] {
        std::lock_guard lock(app.recording.mutex);
        return app.recording.stop_requested;
    };
    auto enter_saving = [&] {
        std::lock_guard lock(app.recording.mutex);
        app.recording.status = RecordingStatus::Saving;
        InterlockedExchange(&cfg->recording, 0);
    };

    auto take_first = [&](int64_t since) -> std::shared_ptr<const FramePacket> {
        while (true) {
            const int64_t now = qpc_now();
            const int64_t stop = stop_time();
            if (auto pair = inbox.take(request.generation, since, stop ? stop : now)) return pair;
            if ((stop && now >= stop + readback_delay) || !app.running ||
                now - since >= 5 * frequency || (request.window && !IsWindow(request.window))) return {};
            Sleep(2);
        }
    };

    auto frame = take_first(request.start);
    if (!frame) {
        finish_recording(app, inbox, false, L"No valid frame pairs were captured.");
        return;
    }

    const auto format = frame->header;
    auto settings = request.settings;
    settings.depth_mode = static_cast<DepthMode>(format.depth_mode);
    settings.color_is_rgba = format.color_is_rgba != 0;
    if (settings.backend_name.empty() || settings.backend_name == "Unknown") {
        settings.backend_name = backend_id_name(cfg->active_backend);
    }
    if (settings.game_exe.empty()) {
        settings.game_exe = query_process_exe_name(static_cast<LONG>(format.producer_pid));
    }
    const bool ml_mode = settings.ml_capture || settings.depth_mode == DepthMode::RawFloat32;
    const bool no_dups = request.drop_dead_frames || ml_mode;
    float resolved_clear = format.clear_depth_value;
    if (ml_mode && settings.depth_enabled && format.depth_mode == static_cast<uint32_t>(DepthMode::RawFloat32) &&
        frame->depth.size() >= static_cast<size_t>(format.width) * format.height * sizeof(float)) {
        bool overridden = false;
        resolved_clear = dr::packer::reconcile_clear_depth(
            format.clear_depth_value,
            reinterpret_cast<const float*>(frame->depth.data()),
            static_cast<size_t>(format.width) * format.height,
            &overridden);
        if (overridden) {
            app.log.write("WARN", "Reported clear_depth=%.4g contradicted frame 0 depth distribution — falling back to lossless f32 DRD",
                          format.clear_depth_value);
            // Fall back to lossless float32 DRD instead of irreversibly committing log16 orientation on frame 0.
            resolved_clear = std::numeric_limits<float>::quiet_NaN();
        }
    }
    settings.initial_clear_depth = resolved_clear;
    if (!app.discard_output) {
        if (!app.encoder.start(format.width, format.height, settings)) {
            app.log.write_w("ENC", L"Encoder start failed: " + app.encoder.error());
            finish_recording(app, inbox, false, app.encoder.error());
            return;
        }
        app.log.write("ENC", "Started %s %ux%u @ %u fps (codec=%s depth=%d drd=%s depth_src=%ux%u fmt=%u clear=%.4g flags=0x%X)",
                      ml_mode ? "ML" : "video", format.width, format.height, settings.fps,
                      app.encoder.prepared_codec().c_str(), settings.depth_enabled ? 1 : 0,
                      ml_mode ? (app.encoder.last_drd_is_log16() ? "log16" : "f32") : "video",
                      format.depth_src_width, format.depth_src_height, format.depth_src_format,
                      resolved_clear, format.capture_flags);
    }
    const auto first = frame->header;
    RecordingTimeline timeline(first.qpc_timestamp, frequency, request.settings.fps);
    {
        std::lock_guard lock(app.recording.mutex);
        if (app.recording.status == RecordingStatus::Starting) app.recording.status = RecordingStatus::Recording;
    }

    uint64_t slot = 0;
    uint64_t written = 0;
    uint32_t dropped_since_prev = 0;
    LONG prev_cfg_drops = cfg ? cfg->dropped_frames : 0;
    bool warned_res_mismatch = false;
    bool warned_hdr = false;
    bool warned_high_post_clear = false;
    uint32_t high_post_clear_streak = 0;
    FrameFitter fitter(first);
    int64_t last_written = 0;
    app.clip_started_qpc.store(first.qpc_timestamp);
    std::wstring reason;
    bool ok = true;

    if (ml_mode) {
        // ML mode uses the hook's single authoritative capture clock directly and never duplicates frames,
        // avoiding RecordingTimeline phase-beat drops while reporting honest ring/inbox drop counts.
        while (true) {
            const auto& output = fitter.for_frame(*frame);
            if (!warned_res_mismatch && (output.header.capture_flags & kCaptureFlagResMismatch)) {
                warned_res_mismatch = true;
                app.log.write("WARN", "Depth resolution (%ux%u) != swapchain (%ux%u) — disable DLSS/FSR/DRS for sharp edges!",
                              output.header.depth_src_width, output.header.depth_src_height,
                              output.header.width, output.header.height);
            }
            if (!warned_hdr && (output.header.capture_flags & kCaptureFlagHdrSwapchain)) {
                warned_hdr = true;
                app.log.write("WARN", "HDR swapchain detected — disable HDR (use SDR sRGB) for accurate RGB capture!");
            }
            const LONG cur_cfg_drops = cfg ? cfg->dropped_frames : prev_cfg_drops;
            const uint32_t real_drops = (cur_cfg_drops > prev_cfg_drops)
                ? static_cast<uint32_t>(cur_cfg_drops - prev_cfg_drops)
                : 0u;
            prev_cfg_drops = cur_cfg_drops;

            if (!app.discard_output) {
                app.encoder_write_qpc.store(qpc_now());
                const std::shared_ptr<const void> depth_owner = (&output == frame.get()) ? frame : std::shared_ptr<const void>{};
                ok = app.encoder.write_frame_with_meta(output.header, output.color.data(), output.depth.data(), real_drops, depth_owner);
                app.encoder_write_qpc.store(0);
                if (!ok) break;
                const float pcf = app.encoder.last_post_clear_frac();
                if (pcf > 0.50f) {
                    if (++high_post_clear_streak >= 5 && !warned_high_post_clear) {
                        warned_high_post_clear = true;
                        app.log.write("WARN", "High post-clear depth mask (%.0f%% invalid pixels) — check depth buffer / clear_snap!",
                                      pcf * 100.0f);
                    }
                } else {
                    high_post_clear_streak = 0;
                }
            }
            app.written_pairs.store(++written);
            last_written = frame->header.qpc_timestamp;
            app.unique_written_pairs.fetch_add(1, std::memory_order_relaxed);
            if (max_frames && written >= max_frames) break;

            // Wait for the next unique captured frame in ascending QPC order.
            std::shared_ptr<const FramePacket> next_frame;
            bool res_changed = false;
            while (true) {
                const int64_t now = qpc_now();
                int64_t stop = stop_time();
                if (!stop && !app.running) stop = now;
                if (stop) enter_saving();
                const int64_t through = stop ? stop : std::numeric_limits<int64_t>::max();
                auto cand = inbox.take(request.generation, last_written + 1, through, false);
                if (cand) {
                    const auto& hdr = cand->header;
                    if (hdr.depth_mode == first.depth_mode && hdr.has_depth == first.has_depth) {
                        if (hdr.width != first.width || hdr.height != first.height) {
                            app.log.write("REC", "ML capture stopped cleanly on resolution change (%ux%u -> %ux%u)",
                                          first.width, first.height, hdr.width, hdr.height);
                            res_changed = true;
                            break;
                        }
                        if (!app.discard_output && hdr.color_is_rgba != first.color_is_rgba) {
                            fitter.fit(*cand);
                        }
                        next_frame = std::move(cand);
                        break;
                    }
                    continue;
                }
                if ((stop && now >= stop + readback_delay) || !app.running ||
                    (request.window && !IsWindow(request.window))) {
                    break;
                }
                Sleep(1);
            }
            if (res_changed || !next_frame) break;
            frame = std::move(next_frame);
        }
    } else while (true) {
        const int64_t now = qpc_now();
        int64_t stop = stop_time();
        if (!stop && !app.running) stop = now;
        // Allow FrameInbox (32 frames) to absorb short game/shader hiccups without jumping chunks;
        // only catch up if lag exceeds 1s (ML/no-dup mode) instead of 250ms.
        const int64_t catchup_lag = ml_mode ? frequency : (frequency / 4);
        if (no_dups && slot &&
            now - timeline.sample_time(slot + 1) > readback_delay + catchup_lag) {
            // Real-time mode writes every slot. Drop/ML mode can catch up by
            // jumping to the most recent slot whose readback window has ended.
            const int64_t through = now - readback_delay;
            uint64_t boundary = timeline.frame_count(through);
            if (timeline.sample_time(boundary) > through) --boundary;
            if (stop) boundary = std::min(boundary, timeline.frame_count(stop));
            if (max_frames) boundary = std::min(boundary, max_frames);
            if (boundary > slot + 1) {
                const uint64_t skipped = (boundary - 1) - slot;
                dropped_since_prev += static_cast<uint32_t>(std::min<uint64_t>(skipped, 1000000));
                if (cfg) InterlockedAdd(&cfg->dropped_frames, static_cast<LONG>(std::min<uint64_t>(skipped, 1000000)));
                slot = boundary - 1;
            }
        }
        // Short backpressure can catch up through the timeline. Past this bound,
        // the encoder cannot keep up with real-time recording.
        if (!no_dups && slot > 0 && now - timeline.sample_time(slot) > frequency * 5 / 2 + readback_delay) {
            ok = false;
            reason = L"The encoder could not keep up with real-time recording.";
            break;
        }
        if (stop) {
            enter_saving();
            if (slot >= timeline.frame_count(stop)) break;
        }
        if (max_frames && slot >= max_frames) break;

        const int64_t sample = timeline.sample_time(slot);
        const int64_t next = timeline.sample_time(slot + 1);
        const int64_t due = next + readback_delay;
        if (now < due) {
            timer.wait_until(due, now, frequency);
            continue;
        }

        if (slot > 0) {
            // Keep a nearby second arrival for the next tick. Readbacks sometimes
            // arrive in bursts, even when the hook is sampling at the output rate.
            // During a slowdown, use the freshest late pair if nothing newer is ready.
            const int64_t cutoff = sample + (next - sample) / 2;
            const int64_t since = timeline.sample_time(slot - 1);
            auto newer = inbox.take(request.generation, since, stop ? std::min(cutoff, stop) : cutoff, true);
            if (newer && newer->header.qpc_timestamp > frame->header.qpc_timestamp) {
                const auto& hdr = newer->header;
                if (hdr.depth_mode == first.depth_mode && hdr.has_depth == first.has_depth) {
                    if (ml_mode && (hdr.width != first.width || hdr.height != first.height)) {
                        // Never silently letterbox in ML mode; finalize this clean clip instead.
                        app.log.write("REC", "ML capture stopped cleanly on resolution change (%ux%u -> %ux%u)",
                                      first.width, first.height, hdr.width, hdr.height);
                        break;
                    }
                    if (!app.discard_output && (hdr.width != first.width || hdr.height != first.height ||
                                                hdr.color_is_rgba != first.color_is_rgba)) {
                        fitter.fit(*newer);
                    }
                    frame = std::move(newer);
                }
            }
        }
        ++slot;
        const bool fresh = last_written != frame->header.qpc_timestamp;
        if (no_dups && !fresh) {
            ++dropped_since_prev;
            if (cfg) InterlockedIncrement(&cfg->dropped_frames);
            continue;
        }
        const auto& output = fitter.for_frame(*frame);
        if (ml_mode) {
            if (!warned_res_mismatch && (output.header.capture_flags & kCaptureFlagResMismatch)) {
                warned_res_mismatch = true;
                app.log.write("WARN", "Depth resolution (%ux%u) != swapchain (%ux%u) — disable DLSS/FSR/DRS for sharp edges!",
                              output.header.depth_src_width, output.header.depth_src_height,
                              output.header.width, output.header.height);
            }
            if (!warned_hdr && (output.header.capture_flags & kCaptureFlagHdrSwapchain)) {
                warned_hdr = true;
                app.log.write("WARN", "HDR swapchain detected — disable HDR (use SDR sRGB) for accurate RGB capture!");
            }
        }
        if (!app.discard_output) {
            app.encoder_write_qpc.store(qpc_now());
            ok = ml_mode
                ? app.encoder.write_frame_with_meta(output.header, output.color.data(), output.depth.data(), dropped_since_prev)
                : app.encoder.write_frame(output.color.data(), output.header.color_bytes,
                                          output.depth.data(), output.header.depth_bytes);
            app.encoder_write_qpc.store(0);
            if (!ok) break;
        }
        dropped_since_prev = 0;
        app.written_pairs.store(++written);
        if (fresh) {
            last_written = frame->header.qpc_timestamp;
            app.unique_written_pairs.fetch_add(1, std::memory_order_relaxed);
        }
    }
    app.clip_started_qpc.store(0);
    InterlockedExchange(&cfg->recording_activity, static_cast<LONG>(RecordingActivity::Normal));
    enter_saving();
    if (!app.discard_output) ok = app.encoder.stop(ok, reason) && ok;
    const double dur_s = (last_written > first.qpc_timestamp && frequency > 0)
        ? static_cast<double>(last_written - first.qpc_timestamp) / static_cast<double>(frequency)
        : 0.0;
    const uint64_t uniq = app.unique_written_pairs.load();
    const double eff_fps = (dur_s > 0.0 && uniq > 1) ? static_cast<double>(uniq - 1) / dur_s : 0.0;
    const double game_fps = (dur_s > 0.0 && cfg) ? static_cast<double>(cfg->presented_frames) / dur_s : 0.0;
    app.log.write("REC", "Clip summary: %.2fs | written=%llu unique=%llu | rec=%.2f fps | game=%.1f fps | drops=%ld inbox_full=%llu | codec=%s | drd=%.2f MB/f (%s) | pipe=%.2fms zstd=%.2fms",
                  dur_s, static_cast<unsigned long long>(written), static_cast<unsigned long long>(uniq),
                  eff_fps, game_fps, cfg ? cfg->dropped_frames : 0L,
                  static_cast<unsigned long long>(app.inbox_full_pairs.load()),
                  app.encoder.prepared_codec().c_str(),
                  app.encoder.last_drd_mb_per_frame(),
                  app.encoder.last_drd_is_log16() ? "log16" : "f32",
                  app.encoder.avg_pipe_wait_ms(),
                  app.encoder.avg_zstd_wait_ms());
    InterlockedExchange(&cfg->actual_rec_fps_x10, 0);
    finish_recording(app, inbox, ok, app.discard_output ? reason : app.encoder.error(),
                     app.discard_output ? L"" : app.encoder.last_folder());
}

void prepare_selected_window(RecorderAppState& app) {
    auto* cfg = app.config_view.get();
    const LONG generation = cfg->capture_generation;
    if (app.ready_generation != generation || app.encoder_ready_generation == generation ||
        app.encoder_failed_generation == generation || app.discard_output) return;

    FrameHeader profile{};
    std::wstring extra_flags;
    bool prefer_ml_nvenc = false;
    {
        std::lock_guard lock(app.recording.mutex);
        profile = app.recording.preview_profile;
        extra_flags = app.extra_ffmpeg_flags;
        prefer_ml_nvenc = app.prefer_ml_nvenc;
    }
    if (!profile.color_bytes || profile.capture_generation != generation) return;
    EncoderSettings settings;
    settings.fps = std::clamp<uint32_t>(static_cast<uint32_t>(cfg->target_rec_fps), 1, 240);
    settings.h264_quality = app.h264_quality;
    settings.depth_enabled = cfg->depth_enabled != 0;
    settings.depth_mode = static_cast<DepthMode>(profile.depth_mode);
    settings.color_is_rgba = profile.color_is_rgba != 0;
    settings.software_only = app.software_encoder;
    settings.prefer_ml_nvenc = prefer_ml_nvenc;
    settings.extra_ffmpeg_flags = std::move(extra_flags);
    settings.ml_capture = app.ml_capture || settings.depth_mode == DepthMode::RawFloat32;
    const bool ready = app.encoder.prepare(profile.width, profile.height, settings);
    if (ready) {
        app.log.write("ENC", "Encoder prepared: %ux%u @ %u fps (codec=%s depth=%u mode=%u ml=%d)",
                      profile.width, profile.height, settings.fps,
                      app.encoder.prepared_codec().c_str(),
                      settings.depth_enabled ? 1u : 0u,
                      static_cast<uint32_t>(settings.depth_mode),
                      settings.ml_capture ? 1 : 0);
    } else {
        app.log.write_w("ENC", L"Encoder prepare failed: " + app.encoder.error());
    }
    {
        std::lock_guard lock(app.recording.mutex);
        if (cfg->capture_generation == generation && app.recording.preview_profile.color_bytes &&
            same_capture_format(app.recording.preview_profile, profile)) {
            (ready ? app.encoder_ready_generation : app.encoder_failed_generation).store(generation);
        }
    }
}

} // namespace

void ring_consumer_loop(RecorderAppState& app, FrameInbox& inbox) {
    // Keep at NORMAL (never ABOVE_NORMAL) so copying 16+ MB/f never preempts the foreground game's threads.
    auto* cfg = app.config_view.get();
    const auto frequency = qpc_frequency();
    int64_t last_sample = qpc_now();
    int64_t last_rec_preview_qpc = 0;
    LONG previous_presents = 0;
    uint64_t previous_unique = 0;
    LONG previous_generation = -1;
    std::vector<uint8_t> preview_copy;
    while (app.running.load(std::memory_order_relaxed)) {
        WaitForSingleObject(app.ring.event_handle(), 30);
        FrameHeader hdr{};
        const uint8_t* payload = nullptr;
        while (app.running.load(std::memory_order_relaxed) && (payload = app.ring.try_peek(hdr)) != nullptr) {
            const uint64_t pixels = static_cast<uint64_t>(hdr.width) * hdr.height;
            const uint64_t total = static_cast<uint64_t>(hdr.color_bytes) + hdr.depth_bytes + sizeof(hdr);
            const bool gray = hdr.depth_mode == static_cast<uint32_t>(DepthMode::Gray8);
            std::shared_ptr<FramePacket> preview_pkt;
            bool run_preview = false;
            if (cfg->target_pid > 0 && hdr.producer_pid == static_cast<uint32_t>(cfg->target_pid) &&
                hdr.capture_generation == cfg->capture_generation && hdr.qpc_timestamp > 0 &&
                pixels && pixels <= kMaxSlotPayloadBytes / 4 &&
                total <= kMaxSlotPayloadBytes &&
                (hdr.color_bytes == 4 * pixels || (hdr.is_preview_only && hdr.color_bytes == 0)) &&
                hdr.depth_mode <= static_cast<uint32_t>(DepthMode::RawFloat32) &&
                (hdr.has_depth ? hdr.depth_bytes == pixels * (gray ? 1 : 4) : hdr.depth_bytes == 0)) {
                if ((hdr.has_depth || !cfg->depth_enabled) &&
                    (!hdr.is_preview_only || accept_preview(app, *cfg, hdr))) {
                    app.ready_qpc.store(app.ready_generation == hdr.capture_generation ?
                                        std::max(app.ready_qpc.load(), hdr.qpc_timestamp) : hdr.qpc_timestamp);
                    app.ready_generation.store(hdr.capture_generation);
                    if (!hdr.is_preview_only) {
                        app.received_pairs.fetch_add(1, std::memory_order_relaxed);
                        if (auto packet = inbox.acquire(hdr)) {
                            packet->header = hdr;
                            packet->color.resize(hdr.color_bytes);
                            if (hdr.color_bytes) memcpy_streaming(packet->color.data(), payload, hdr.color_bytes);
                            packet->depth.resize(hdr.depth_bytes);
                            if (hdr.depth_bytes) memcpy_streaming(packet->depth.data(), payload + hdr.color_bytes, hdr.depth_bytes);
                            if (app.show_preview && hdr.has_depth &&
                                (last_rec_preview_qpc == 0 || (hdr.qpc_timestamp - last_rec_preview_qpc) >= (frequency / 5))) {
                                last_rec_preview_qpc = hdr.qpc_timestamp;
                                preview_pkt = packet;
                                run_preview = true;
                            }
                            inbox.push(std::move(packet));
                        } else {
                            const uint64_t full_cnt = app.inbox_full_pairs.fetch_add(1, std::memory_order_relaxed) + 1;
                            InterlockedIncrement(&cfg->dropped_frames);
                            if (full_cnt == 1 || (full_cnt % 30) == 0) {
                                app.log.write("WARN", "FrameInbox full (total_inbox_drops=%llu gen=%ld)",
                                              static_cast<unsigned long long>(full_cnt), hdr.capture_generation);
                            }
                        }
                    }
                }
                if (!run_preview && app.show_preview && hdr.has_depth && hdr.is_preview_only) {
                    preview_copy.assign(payload + hdr.color_bytes, payload + hdr.color_bytes + hdr.depth_bytes);
                    run_preview = true;
                }
            }
            // Release IpcRing slot BEFORE running update_preview so the producer never stalls on UI locks.
            app.ring.release_pop();
            if (run_preview) {
                const uint8_t* psrc = preview_pkt ? preview_pkt->depth.data() : preview_copy.data();
                if (psrc) update_preview(app, hdr, psrc);
            }
        }
        app.log.drain_shared(cfg);
        const auto now = qpc_now();
        const int64_t began = app.clip_started_qpc.load();
        const int64_t writing = app.encoder_write_qpc.load();
        const LONG generation = cfg->capture_generation;
        if (began && cfg->recording) {
            auto activity = RecordingActivity::Normal;
            if (writing && now - writing >= frequency / 2) {
                activity = RecordingActivity::EncoderStalled;
            } else if (now - std::max(began, app.ready_qpc.load()) >= frequency / 2) {
                activity = RecordingActivity::WaitingForCapture;
            }
            InterlockedExchange(&cfg->recording_activity, static_cast<LONG>(activity));
        }
        if (generation != previous_generation || now - last_sample >= frequency / 2) {
            const LONG presents = cfg->presented_frames;
            const uint64_t unique = app.unique_written_pairs.load();
            if (began && cfg->recording && generation == previous_generation && now > last_sample &&
                presents >= previous_presents && unique >= previous_unique) {
                const double to_fps = 10.0 * frequency / (now - last_sample);
                app.present_fps_x10.store(static_cast<LONG>((presents - previous_presents) * to_fps));
                InterlockedExchange(&cfg->actual_rec_fps_x10, static_cast<LONG>((unique - previous_unique) * to_fps));
            }
            previous_presents = presents;
            previous_unique = unique;
            previous_generation = generation;
            last_sample = now;
        }
    }
}

HANDLE ensure_autopack_resume_event_locked(AutoPackState& ap) {
    if (!ap.resume_event) {
        ap.resume_event_name = L"Local\\DepthRecorderPackResume_" + std::to_wstring(GetCurrentProcessId());
        ap.resume_event = CreateEventW(nullptr, TRUE, ap.paused_for_recording ? FALSE : TRUE, ap.resume_event_name.c_str());
    }
    return ap.resume_event;
}

void set_autopack_paused(RecorderAppState& app, bool paused) {
    bool notify_log = false;
    {
        std::lock_guard lock(app.autopack.mutex);
        if (app.autopack.paused_for_recording == paused) return;
        app.autopack.paused_for_recording = paused;
        if (HANDLE ev = ensure_autopack_resume_event_locked(app.autopack)) {
            if (paused) ResetEvent(ev);
            else SetEvent(ev);
        }
        notify_log = app.autopack.packing || !app.autopack.queue.empty();
    }
    if (notify_log) {
        app.log.write("PACK", paused ? "Auto-pack paused while recording" : "Auto-pack resumed after recording");
    }
    if (!paused) app.autopack.cv.notify_all();
}

void finish_recording(RecorderAppState& app, FrameInbox& inbox, bool success,
                      std::wstring message, std::wstring folder) {
    InterlockedExchange(&app.config_view.get()->recording, 0);
    // Keep the current clip active until its queued frames have been released.
    inbox.clear();
    std::wstring pack_folder;
    {
        std::lock_guard lock(app.recording.mutex);
        app.recording.status = success ? RecordingStatus::Saved : RecordingStatus::Failed;
        app.recording.message = std::move(message);
        app.recording.folder = std::move(folder);
        app.log.write_w("REC", std::wstring(success ? L"Recording saved: " : L"Recording failed: ") +
                        (app.recording.folder.empty() ? app.recording.message : app.recording.folder));
        if (success && app.dev_mode && app.auto_pack_ml && !app.recording.folder.empty()) {
            pack_folder = app.recording.folder;
        }
    }
    // Only resume/launch auto-pack AFTER encoder.stop() has closed all files and finalized the clip folder.
    set_autopack_paused(app, false);
    if (!pack_folder.empty()) {
        std::error_code ec;
        if (std::filesystem::is_regular_file(std::filesystem::path(pack_folder) / L"clip_meta.json", ec)) {
            enqueue_autopack(app, pack_folder);
        }
    }
}

void enqueue_autopack(RecorderAppState& app, const std::wstring& clip_folder) {
    bool delete_raw = false;
    {
        std::lock_guard rlock(app.recording.mutex);
        delete_raw = app.dev_mode && app.auto_pack_ml && app.auto_delete_raw_clip;
    }
    {
        std::lock_guard lock(app.autopack.mutex);
        if (app.autopack.stop) return;
        app.autopack.queue.emplace_back(clip_folder, delete_raw);
        if (!app.autopack.packing) {
            app.autopack.progress_pct = 0;
            app.autopack.status_text = L"Queued: " + std::filesystem::path(clip_folder).filename().wstring();
        }
    }
    app.autopack.cv.notify_one();
}

void cancel_autopack(RecorderAppState& app) {
    {
        std::lock_guard lock(app.autopack.mutex);
        const bool had_work = app.autopack.packing || !app.autopack.queue.empty();
        if (!had_work) return;
        app.autopack.queue.clear();
        if (!app.autopack.packing) {
            // Queue-only cancel: nothing running to wake or reap; do not alter resume_event while recording.
            app.autopack.cancel_requested = false;
            app.autopack.progress_pct = 0;
            app.autopack.status_text = L"Cancelled queued auto-pack";
            return;
        }
        app.autopack.cancel_requested = true;
        app.autopack.status_text = L"Cancelling auto-pack\u2026";
        if (app.autopack.resume_event) SetEvent(app.autopack.resume_event);
        if (app.autopack.active_job) TerminateJobObject(app.autopack.active_job, 1);
        else if (app.autopack.active_process) TerminateProcess(app.autopack.active_process, 1);
    }
    app.autopack.cv.notify_all();
}

void stop_autopack(RecorderAppState& app) {
    {
        std::lock_guard lock(app.autopack.mutex);
        app.autopack.stop = true;
        app.autopack.cancel_requested = true;
        app.autopack.queue.clear();
        if (app.autopack.resume_event) SetEvent(app.autopack.resume_event);
        if (app.autopack.active_job) TerminateJobObject(app.autopack.active_job, 1);
        else if (app.autopack.active_process) TerminateProcess(app.autopack.active_process, 1);
    }
    app.autopack.cv.notify_all();
}

void autopack_loop(RecorderAppState& app) {
    wchar_t exe_path[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
    const auto packer_exe = std::filesystem::path(exe_path).parent_path() / L"drd_packer.exe";

    while (true) {
        std::wstring clip_folder;
        std::wstring resume_event_name;
        bool delete_raw = false;
        size_t remaining_queued = 0;
        {
            std::unique_lock lock(app.autopack.mutex);
            app.autopack.cv.wait(lock, [&] {
                return app.autopack.stop || (!app.autopack.queue.empty() && !app.autopack.paused_for_recording);
            });
            if (app.autopack.stop) break;
            if (ensure_autopack_resume_event_locked(app.autopack)) {
                resume_event_name = app.autopack.resume_event_name;
            }
            clip_folder = std::move(app.autopack.queue.front().first);
            delete_raw = app.autopack.queue.front().second;
            app.autopack.queue.pop_front();
            remaining_queued = app.autopack.queue.size();
            app.autopack.cancel_requested = false;
            app.autopack.packing = true;
            app.autopack.progress_pct = 0;
            app.autopack.status_text = L"Starting packer for " + std::filesystem::path(clip_folder).filename().wstring() + L"\u2026";
        }

        const std::wstring clip_name = std::filesystem::path(clip_folder).filename().wstring();
        std::error_code ec;
        if (!std::filesystem::is_regular_file(packer_exe, ec)) {
            app.log.write_w("PACK", L"Auto-pack skipped: drd_packer.exe not found at " + packer_exe.wstring());
            std::lock_guard lock(app.autopack.mutex);
            app.autopack.packing = false;
            app.autopack.progress_pct = 0;
            app.autopack.status_text = L"Error: drd_packer.exe missing beside depth_recorder.exe";
            continue;
        }

        std::wstring shards_dir;
        {
            std::lock_guard rlock(app.recording.mutex);
            shards_dir = app.shards_dir;
        }
        if (shards_dir.empty()) shards_dir = (std::filesystem::path(exe_path).parent_path() / L"shards").wstring();
        std::filesystem::create_directories(std::filesystem::path(shards_dir), ec);

        bool cancel_before_launch = false;
        bool stop_before_launch = false;
        {
            std::lock_guard lock(app.autopack.mutex);
            stop_before_launch = app.autopack.stop;
            cancel_before_launch = stop_before_launch || app.autopack.cancel_requested;
            if (cancel_before_launch) {
                app.autopack.packing = false;
                app.autopack.cancel_requested = false;
                app.autopack.progress_pct = 0;
                if (!stop_before_launch) app.autopack.status_text = L"Cancelled " + clip_name + L" (raw kept)";
                if (app.autopack.paused_for_recording && app.autopack.resume_event) {
                    ResetEvent(app.autopack.resume_event);
                }
            }
        }
        if (cancel_before_launch) {
            if (stop_before_launch) break;
            app.log.write_w("PACK", L"Auto-pack cancelled by user before launch for " + clip_name + L" (raw clip kept)");
            continue;
        }

        SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
        HANDLE read_h = nullptr, write_h = nullptr;
        if (!CreatePipe(&read_h, &write_h, &sa, 64 * 1024)) {
            std::lock_guard lock(app.autopack.mutex);
            app.autopack.packing = false;
            app.autopack.status_text = L"Error: failed to create packer pipe";
            continue;
        }
        SetHandleInformation(read_h, HANDLE_FLAG_INHERIT, 0);

        std::wstring cmd = L"\"" + packer_exe.wstring() + L"\" pack \"" + clip_folder + L"\" --out \"" + shards_dir + L"\"";
        if (!resume_event_name.empty()) {
            cmd += L" --resume-event \"" + resume_event_name + L"\"";
        }

        HANDLE job = CreateJobObjectW(nullptr, nullptr);
        if (job) {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
            jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            SetInformationJobObject(job, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
        }
        PROCESS_INFORMATION pi{};
        const DWORD create_flags = CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS | (job ? CREATE_SUSPENDED : 0);
        const bool launched = spawn_process_with_handles(cmd, create_flags, nullptr, write_h, write_h, pi);
        CloseHandle(write_h);
        if (!launched) {
            if (job) CloseHandle(job);
            CloseHandle(read_h);
            app.log.write_w("PACK", L"Auto-pack failed to launch drd_packer.exe for " + clip_name);
            std::lock_guard lock(app.autopack.mutex);
            app.autopack.packing = false;
            app.autopack.status_text = L"Error: failed to launch drd_packer.exe";
            continue;
        }
        if (job) {
            if (!AssignProcessToJobObject(job, pi.hProcess)) {
                CloseHandle(job);
                job = nullptr;
            }
            ResumeThread(pi.hThread);
        }
        CloseHandle(pi.hThread);
        bool cancel_immediately = false;
        {
            std::lock_guard lock(app.autopack.mutex);
            app.autopack.active_process = pi.hProcess;
            app.autopack.active_job = job;
            cancel_immediately = app.autopack.stop || app.autopack.cancel_requested;
        }
        if (cancel_immediately) {
            if (job) TerminateJobObject(job, 1);
            else TerminateProcess(pi.hProcess, 1);
        }
        app.log.write_w("PACK", L"Auto-packing " + clip_name + L" -> " + shards_dir);

        std::string line_buf;
        char chunk[1024];
        DWORD got = 0;
        size_t last_enc_done = 0;
        while (ReadFile(read_h, chunk, sizeof(chunk), &got, nullptr) && got > 0) {
            line_buf.append(chunk, got);
            size_t nl = 0;
            while ((nl = line_buf.find('\n')) != std::string::npos) {
                std::string line = line_buf.substr(0, nl);
                line_buf.erase(0, nl + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (line.empty()) continue;

                int pct = 0;
                unsigned long long e_wins = 0, q_wins = 0, done_f = 0, tot_f = 0;
                if (std::sscanf(line.c_str(), "PROGRESS %d %llu %llu %llu %llu",
                                &pct, &e_wins, &q_wins, &done_f, &tot_f) == 5) {
                    last_enc_done = static_cast<size_t>(e_wins);
                    std::wstring st = L"Packing " + clip_name + L" (" + std::to_wstring(std::clamp(pct, 0, 100)) + L"%)";
                    if (q_wins > 0) {
                        st += L" \u2014 " + std::to_wstring(e_wins) + L"/" + std::to_wstring(q_wins) + L" clips";
                    } else if (tot_f > 0) {
                        st += L" \u2014 " + std::to_wstring(done_f) + L"/" + std::to_wstring(tot_f) + L" frames";
                    }
                    if (remaining_queued > 0) st += L" (+" + std::to_wstring(remaining_queued) + L" queued)";
                    std::lock_guard lock(app.autopack.mutex);
                    app.autopack.progress_pct = std::clamp(pct, 0, 100);
                    app.autopack.status_text = std::move(st);
                } else {
                    app.log.write("PACK", "%s", line.c_str());
                }
            }
        }
        CloseHandle(read_h);

        WaitForSingleObject(pi.hProcess, INFINITE);
        DWORD exit_code = 1;
        GetExitCodeProcess(pi.hProcess, &exit_code);

        bool stopping = false;
        bool user_cancelled = false;
        {
            std::lock_guard lock(app.autopack.mutex);
            app.autopack.active_process = nullptr;
            app.autopack.active_job = nullptr;
            stopping = app.autopack.stop;
            user_cancelled = app.autopack.cancel_requested;
            app.autopack.cancel_requested = false;
            if (!stopping && app.autopack.paused_for_recording && app.autopack.resume_event) {
                ResetEvent(app.autopack.resume_event);
            }
        }
        CloseHandle(pi.hProcess);
        if (job) CloseHandle(job);
        if (stopping || user_cancelled) {
            // Remove only partial shard_*.tar.tmp files left behind by the cancelled packer run (never throws).
            std::error_code sweep_ec;
            std::filesystem::recursive_directory_iterator it(
                std::filesystem::path(shards_dir),
                std::filesystem::directory_options::skip_permission_denied, sweep_ec);
            const std::filesystem::recursive_directory_iterator end;
            while (!sweep_ec && it != end) {
                std::error_code entry_ec;
                const auto p = it->path();
                const std::wstring name = p.filename().wstring();
                if (it->is_regular_file(entry_ec) && !entry_ec &&
                    name.starts_with(L"shard_") && name.ends_with(L".tar.tmp")) {
                    std::filesystem::remove(p, entry_ec);
                }
                it.increment(sweep_ec);
            }
            if (stopping) break;
            app.log.write_w("PACK", L"Auto-pack cancelled by user for " + clip_name + L" (raw clip kept)");
            std::lock_guard lock(app.autopack.mutex);
            app.autopack.packing = false;
            app.autopack.progress_pct = 0;
            app.autopack.status_text = L"Cancelled " + clip_name + L" (raw kept)";
            continue;
        }

        if (exit_code == 0) {
            std::wstring final_status;
            if (delete_raw && last_enc_done > 0) {
                std::error_code del_ec;
                std::filesystem::remove_all(std::filesystem::path(clip_folder), del_ec);
                if (!del_ec) {
                    app.log.write_w("PACK", L"Auto-deleted raw clip folder: " + clip_folder);
                    final_status = L"Packed " + clip_name + L" (" + std::to_wstring(last_enc_done) + L" clips) \u2014 raw deleted";
                } else {
                    app.log.write_w("PACK", L"Packed OK, but could not delete raw folder: " + clip_folder);
                    final_status = L"Packed " + clip_name + L" (" + std::to_wstring(last_enc_done) + L" clips) \u2014 delete failed";
                }
            } else if (delete_raw && last_enc_done == 0) {
                app.log.write_w("PACK", L"Packed 0 valid clips for " + clip_name + L" -- keeping raw folder to prevent data loss");
                final_status = L"Packed " + clip_name + L" (0 valid clips) \u2014 kept raw folder";
            } else {
                final_status = L"Packed " + clip_name + L" (" + std::to_wstring(last_enc_done) + L" clips)";
            }
            std::lock_guard lock(app.autopack.mutex);
            app.autopack.packing = false;
            app.autopack.progress_pct = 100;
            app.autopack.status_text = std::move(final_status);
        } else {
            app.log.write_w("PACK", L"Auto-pack FAILED (rc=" + std::to_wstring(exit_code) + L") for " + clip_name);
            std::lock_guard lock(app.autopack.mutex);
            app.autopack.packing = false;
            app.autopack.progress_pct = 0;
            app.autopack.status_text = L"Pack failed for " + clip_name + L" (see Log)";
        }
    }
}

void writer_loop(RecorderAppState& app, FrameInbox& inbox, uint64_t max_frames) {
    while (true) {
        RecordingRequest request{};
        {
            std::lock_guard lock(app.recording.mutex);
            if (app.recording.status == RecordingStatus::Starting ||
                app.recording.status == RecordingStatus::Saving) {
                request = {app.recording.settings, app.recording.generation, app.recording.window,
                           app.recording.start_requested, app.recording.drop_dead_frames};
            }
        }
        if (request.start) {
            write_recording(app, inbox, request, max_frames);
            if (max_frames) {
                app.running.store(false);
                break;
            }
        }
        if (!app.running) break;
        if (!request.start) prepare_selected_window(app);
        Sleep(5);
    }
}

bool start_recording(RecorderAppState& app, bool require_ready) {
    auto* cfg = app.config_view.get();
    const auto now = qpc_now();
    std::lock_guard lock(app.recording.mutex);
    auto& state = app.recording;
    if (state.status == RecordingStatus::Starting || state.status == RecordingStatus::Recording ||
        state.status == RecordingStatus::Saving) return false;
    if (require_ready && (app.ready_generation != cfg->capture_generation ||
                          app.encoder_ready_generation != cfg->capture_generation ||
                          now - app.ready_qpc >= qpc_frequency())) return false;

    state.settings = {app.output_dir, static_cast<DepthMode>(cfg->depth_mode), cfg->depth_enabled != 0,
                      app.recording_fps, app.h264_quality, false, app.software_encoder, app.prefer_ml_nvenc,
                      app.extra_ffmpeg_flags,
                      app.ml_capture || static_cast<DepthMode>(cfg->depth_mode) == DepthMode::RawFloat32,
                      backend_id_name(cfg->active_backend),
                      app.game_name_override.empty() ? query_process_exe_name(cfg->target_pid) : app.game_name_override};
    state.drop_dead_frames = app.drop_dead_frames;
    InterlockedExchange(&cfg->ml_capture_mode, state.settings.ml_capture ? 1 : 0);
    InterlockedExchange(&cfg->dropped_frames, 0);
    state.window = nullptr;
    const LONG index = cfg->selected_swapchain_index;
    SwapchainInfo sc_entry{};
    if (read_swapchain_info(cfg, index, sc_entry)) {
        state.window = reinterpret_cast<HWND>(static_cast<uintptr_t>(sc_entry.window));
    }
    state.start_requested = now;
    state.stop_requested = 0;
    state.message.clear();
    state.folder.clear();
    state.generation = InterlockedIncrement(&cfg->capture_generation);
    state.status = RecordingStatus::Starting;
    app.received_pairs.store(0);
    app.inbox_full_pairs.store(0);
    app.written_pairs.store(0);
    app.unique_written_pairs.store(0);
    app.present_fps_x10.store(0);
    InterlockedExchange(&cfg->recording_activity, 0);
    InterlockedExchange(&cfg->published_pairs, 0);
    InterlockedExchange(&cfg->presented_frames, 0);
    InterlockedExchange(&cfg->recording, 1);
    app.log.write("REC", "Recording started: fps=%u mode=%u depth=%d ml=%d drop_dead=%d game=%s backend=%s gen=%ld",
                  state.settings.fps, static_cast<uint32_t>(state.settings.depth_mode),
                  state.settings.depth_enabled ? 1 : 0, state.settings.ml_capture ? 1 : 0,
                  state.drop_dead_frames ? 1 : 0,
                  state.settings.game_exe.empty() ? "(unknown)" : state.settings.game_exe.c_str(),
                  state.settings.backend_name.c_str(), state.generation);
    // Pause any running/queued auto-pack so drd_packer never competes for CPU/SSD while recording.
    set_autopack_paused(app, true);
    return true;
}

void stop_recording(RecorderAppState& app) {
    std::lock_guard lock(app.recording.mutex);
    if (app.recording.status == RecordingStatus::Starting || app.recording.status == RecordingStatus::Recording) {
        app.recording.stop_requested = qpc_now();
        app.recording.status = RecordingStatus::Saving;
        InterlockedExchange(&app.config_view.get()->recording, 0);
        app.log.write("REC", "Stop requested (written=%llu unique=%llu)",
                      static_cast<unsigned long long>(app.written_pairs.load()),
                      static_cast<unsigned long long>(app.unique_written_pairs.load()));
    }
}

} // namespace dr
