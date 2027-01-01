#include "common/depth_math.h"
#include "common/win32_utils.h"
#include "common/frame_extent.h"
#include "common/ipc_ring.h"
#include "hook/slot_ring.h"
#include "recorder/depth_zstd_writer.h"
#include "recorder/encoder.h"
#include "recorder/frame_inbox.h"
#include "recorder/logger.h"
#include "recorder/settings_ini.h"
#include "recorder/timeline.h"

#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {

#define CHECK(condition) do { if (!(condition)) throw std::runtime_error(#condition); } while (false)

auto read_frames(const std::wstring& ffmpeg, const std::wstring& video, const std::filesystem::path& raw) {
    std::wstring command = L"\"" + ffmpeg + L"\" -nostdin -y -loglevel error -i \"" + video +
                           L"\" -f rawvideo -pix_fmt rgb24 \"" + raw.wstring() + L"\"";
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION child{};
    CHECK(CreateProcessW(ffmpeg.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                         nullptr, nullptr, &startup, &child));
    CloseHandle(child.hThread);
    DWORD exit_code = 1;
    if (WaitForSingleObject(child.hProcess, 10000) != WAIT_OBJECT_0) {
        TerminateProcess(child.hProcess, 1);
        WaitForSingleObject(child.hProcess, 1000);
    }
    GetExitCodeProcess(child.hProcess, &exit_code);
    CloseHandle(child.hProcess);
    CHECK(exit_code == 0);
    std::ifstream input(raw, std::ios::binary);
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(input), {});
}

void test_timing() {
    constexpr int64_t qpc_frequency = 10000019;
    constexpr int64_t start = 89123;
    for (const uint32_t fps : {24u, 30u, 60u, 120u, 240u}) {
        const dr::RecordingTimeline timeline(start, qpc_frequency, fps);
        CHECK(timeline.sample_time(0) == start);
        CHECK(timeline.sample_time(fps * 10) == start + qpc_frequency * 10);
        CHECK(timeline.frame_count(start + qpc_frequency * 10) == fps * 10);
        CHECK(timeline.frame_count(start + qpc_frequency * 10 + qpc_frequency / (3 * fps)) == fps * 10);
        CHECK(timeline.frame_count(start + qpc_frequency * 10 + qpc_frequency * 2 / (3 * fps)) == fps * 10 + 1);
    }
    for (int i = 0; i <= 1000; ++i) {
        const float depth = i / 1000.0f;
        uint8_t r{}, g{}, b{};
        dr::encode_rgb24(depth, r, g, b);
        CHECK(std::fabs(depth - dr::decode_rgb24(r, g, b)) < 1e-6f);
    }
    // Bit-exact IEEE-754 float32 <-> RGBA8 round-trip & byte shuffle
    const float edge_floats[] = {0.0f, 1e-7f, 1e-5f, 1e-3f, 0.25f, 0.5f, 0.9999999f, 1.0f};
    std::vector<float> shuffled_src(std::begin(edge_floats), std::end(edge_floats));
    for (float f : edge_floats) {
        uint8_t r{}, g{}, b{}, a{};
        dr::encode_raw_float32_rgba8(f, r, g, b, a);
        const float back = dr::decode_raw_float32_rgba8(r, g, b, a);
        CHECK(std::bit_cast<uint32_t>(f) == std::bit_cast<uint32_t>(back));
    }
    std::vector<uint8_t> shuf(shuffled_src.size() * 4), unshuf(shuffled_src.size() * 4);
    dr::byte_shuffle_4(reinterpret_cast<const uint8_t*>(shuffled_src.data()), shuf.data(), shuffled_src.size());
    dr::byte_unshuffle_4(shuf.data(), unshuf.data(), shuffled_src.size());
    CHECK(std::memcmp(shuffled_src.data(), unshuf.data(), unshuf.size()) == 0);

    // Depth stats with 25% sky (clear_depth = 0.0f) + 12.5% sign-bit-tagged post-clear viewmodel
    std::vector<float> stats_buf(1024, 0.25f);
    for (size_t i = 0; i < 256; ++i) stats_buf[i] = 0.0f;
    for (size_t i = 256; i < 384; ++i) stats_buf[i] = -0.8f;
    stats_buf[1023] = 0.9f;
    const auto st = dr::compute_depth_stats(stats_buf.data(), stats_buf.size(), 0.0f);
    CHECK(st.min_val == 0.0f && std::fabs(st.p50_val - 0.25f) < 1e-6f && std::fabs(st.max_val - 0.9f) < 1e-6f);
    CHECK(std::fabs(st.sky_frac - 0.25f) < 0.02f);
    CHECK(std::fabs(st.post_clear_frac - 0.125f) < 0.02f);

    // Multi-clear heuristic: skybox (2 draws) -> world (100 draws) -> viewmodel (5 draws) -> HUD (1 draw)
    // must keep the main 100-draw world snapshot and report draws_after_clear accurately.
    dr::DepthHeuristic dh;
    dh.begin_frame(1);
    for (int i = 0; i < 2; ++i) dh.record_draw(0x111, 1920, 1080, 1920, 1080);
    CHECK(dh.should_snapshot_before_clear(0x111, 1));
    dh.record_clear(0x111, 1920, 1080, 1920, 1080);
    CHECK(dh.draws_after_clear(0x111) == 0);
    for (int i = 0; i < 100; ++i) dh.record_draw(0x111, 1920, 1080, 1920, 1080);
    CHECK(dh.should_snapshot_before_clear(0x111, 1));
    dh.record_clear(0x111, 1920, 1080, 1920, 1080);
    for (int i = 0; i < 5; ++i) dh.record_draw(0x111, 1920, 1080, 1920, 1080);
    CHECK(!dh.should_snapshot_before_clear(0x111, 1)); // Viewmodel must NOT overwrite main world snapshot!
    CHECK(dh.draws_after_clear(0x111) == 5);
}

void test_ipc_ring() {
    const std::wstring map_name = L"Local\\DepthRecorderRingTest-" + std::to_wstring(GetCurrentProcessId());
    const std::wstring evt_name = L"Local\\DepthRecorderEventTest-" + std::to_wstring(GetCurrentProcessId());
    dr::IpcRing ring;
    CHECK(ring.open_or_create(true, map_name.c_str(), evt_name.c_str()));
    ring.reset_indices();

    dr::FrameHeader peeked{};
    CHECK(ring.try_peek(peeked) == nullptr);

    for (uint64_t i = 0; i < dr::kRingSlots; ++i) {
        uint8_t* dst = ring.begin_push(8);
        CHECK(dst != nullptr);
        dst[0] = static_cast<uint8_t>(i + 1);
        dst[7] = static_cast<uint8_t>(i + 10);
        dr::FrameHeader hdr{};
        hdr.frame_index = i;
        hdr.width = 2;
        hdr.height = 1;
        hdr.color_bytes = 8;
        ring.commit_push(hdr);
    }
    CHECK(ring.begin_push(8) == nullptr);

    for (uint64_t i = 0; i < dr::kRingSlots; ++i) {
        const uint8_t* src = ring.try_peek(peeked);
        CHECK(src != nullptr);
        CHECK(peeked.frame_index == i);
        CHECK(src[0] == static_cast<uint8_t>(i + 1));
        CHECK(src[7] == static_cast<uint8_t>(i + 10));
        ring.release_pop();
    }
    CHECK(ring.try_peek(peeked) == nullptr);
    // Guard regression: calling release_pop() when empty (read_idx > write_idx) must self-heal instead of spinning.
    ring.release_pop();
    CHECK(ring.try_peek(peeked) == nullptr);
    CHECK(ring.begin_push(8) != nullptr);
    ring.close();
}

void test_slot_tracker() {
    dr::CaptureSlotTracker<3> tracker;
    CHECK(tracker.acquire_free_slot() == 0);
    tracker.mark_queued(0, 300, 1, false, 0, true, false, 0, false);
    CHECK(tracker.acquire_free_slot() == 1);
    tracker.mark_queued(1, 100, 1, false, 0, true, false, 0, false);
    CHECK(tracker.acquire_free_slot() == 2);
    tracker.mark_queued(2, 200, 0, false, 0, true, false, 0, false); // stale gen
    CHECK(tracker.acquire_free_slot() == 3);

    // pick_oldest_pending cancels stale gen 2 and returns slot 1 (qpc=100) before slot 0 (qpc=300)
    CHECK(tracker.pick_oldest_pending(1) == 1);
    CHECK(!tracker.slots[2].pending);
    tracker.slots[1].pending = false;
    CHECK(tracker.pick_oldest_pending(1) == 0);
    tracker.reset_all();
    CHECK(tracker.acquire_free_slot() == 0);
}

void test_frame_inbox_and_fitter() {
    dr::FrameInbox inbox;
    dr::FrameHeader h1{};
    h1.width = 4;
    h1.height = 4;
    h1.color_bytes = 64;
    h1.depth_bytes = 16;
    h1.has_depth = 1;
    h1.capture_generation = 2;
    h1.qpc_timestamp = 200;

    auto p1 = inbox.acquire(h1);
    CHECK(p1 != nullptr);
    p1->header = h1;
    p1->color.assign(64, 0xAA);
    p1->depth.assign(16, 0x11);
    inbox.push(p1);

    auto p2 = inbox.acquire(h1);
    CHECK(p2 != nullptr);
    p2->header = h1;
    p2->header.qpc_timestamp = 100;
    p2->color.assign(64, 0xBB);
    p2->depth.assign(16, 0x22);
    inbox.push(p2);

    // Ordered by QPC even though pushed out of order
    auto out1 = inbox.take(2, 50, 150);
    CHECK(out1 && out1->header.qpc_timestamp == 100);
    auto out2 = inbox.take(2, 150, 250);
    CHECK(out2 && out2->header.qpc_timestamp == 200);

    // FrameFitter RGBA -> BGRA swizzle + extent resize
    dr::FrameFitter fitter(h1);
    dr::FramePacket src{};
    src.header = h1;
    src.header.width = 2;
    src.header.height = 2;
    src.header.color_bytes = 16;
    src.header.depth_bytes = 4;
    src.header.color_is_rgba = 1;
    src.color = {10, 20, 30, 40,  10, 20, 30, 40,  10, 20, 30, 40,  10, 20, 30, 40};
    src.depth = {7, 7, 7, 7};
    fitter.fit(src);
    const auto& fitted = fitter.for_frame(src);
    CHECK(fitted.header.width == 4 && fitted.header.height == 4);
    CHECK(fitted.color[0] == 30 && fitted.color[1] == 20 && fitted.color[2] == 10 && fitted.color[3] == 40);
    CHECK(fitted.depth[0] == 7);
}

void test_shared_log_ring() {
    dr::SharedConfig cfg{};
    dr::log_push(&cfg, "VK", "hello %d", 42);
    std::string entry;
    CHECK(dr::read_log_entry(&cfg, 1, entry));
    CHECK(entry == "[VK] hello 42");
    CHECK(!dr::read_log_entry(&cfg, 2, entry));

    dr::RecorderLog log;
    log.drain_shared(&cfg);
    uint64_t ver = 0;
    std::wstring snap;
    CHECK(log.snapshot(ver, snap));
    CHECK(snap.find(L"[VK] hello 42") != std::wstring::npos);
    CHECK(!log.snapshot(ver, snap));

    // Concurrent drain_shared safety smoke test
    for (int i = 0; i < 16; ++i) dr::log_push(&cfg, "T", "msg %d", i);
    std::thread t1([&] { for (int i = 0; i < 32; ++i) log.drain_shared(&cfg); });
    std::thread t2([&] { for (int i = 0; i < 32; ++i) log.drain_shared(&cfg); });
    t1.join();
    t2.join();
}

void test_depth_selection_and_config_atomics() {
    dr::SharedConfig cfg{};
    CHECK(std::fabs(dr::read_z_near(&cfg) - 0.1f) < 1e-6f);
    CHECK(std::fabs(dr::read_z_far(&cfg) - 500.0f) < 1e-4f);
    dr::write_z_near(&cfg, 0.25f);
    dr::write_z_far(&cfg, 1234.5f);
    CHECK(std::fabs(dr::read_z_near(&cfg) - 0.25f) < 1e-6f);
    CHECK(std::fabs(dr::read_z_far(&cfg) - 1234.5f) < 1e-3f);

    // Key-pinned depth selection survives rank swaps and advances cleanly on cycle.
    dr::DepthSelection sel{};
    dr::DepthCandidate out{};
    std::vector<dr::DepthCandidate> frame1 = {
        {0xAAA, 1920, 1080, 100, 0, 0, 1, {}},
        {0xBBB, 1920, 1080, 50, 0, 0, 1, {}},
    };
    CHECK(dr::select_depth_candidate(frame1, &cfg, sel, out));
    CHECK(out.key == 0xAAA && sel.pinned_key == 0xAAA && cfg.selected_depth_index == 0);

    // Swap draw-call ranking: pinned key 0xAAA must stay selected (index updates to 1).
    std::vector<dr::DepthCandidate> frame2 = {
        {0xBBB, 1920, 1080, 120, 0, 0, 2, {}},
        {0xAAA, 1920, 1080, 80, 0, 0, 2, {}},
    };
    CHECK(dr::select_depth_candidate(frame2, &cfg, sel, out));
    CHECK(out.key == 0xAAA && sel.pinned_key == 0xAAA && cfg.selected_depth_index == 1);
    CHECK(dr::active_depth_key_for_clear(frame2, sel) == 0xAAA);

    // User cycles once -> moves from index 1 (0xAAA) to index 0 (0xBBB).
    sel.pending_cycles = 1;
    CHECK(dr::select_depth_candidate(frame2, &cfg, sel, out));
    CHECK(out.key == 0xBBB && sel.pinned_key == 0xBBB && cfg.selected_depth_index == 0);

    // If pinned key disappears, falls back to top-ranked candidate.
    std::vector<dr::DepthCandidate> frame3 = {
        {0xCCC, 1920, 1080, 90, 0, 0, 3, {}},
    };
    CHECK(dr::select_depth_candidate(frame3, &cfg, sel, out));
    CHECK(out.key == 0xCCC && sel.pinned_key == 0xCCC);

    // DetourScope active-call counter round-trip
    CHECK(dr::active_detour_count() == 0);
    {
        dr::DetourScope d1;
        CHECK(dr::active_detour_count() == 1);
        {
            dr::DetourScope d2;
            CHECK(dr::active_detour_count() == 2);
        }
        CHECK(dr::active_detour_count() == 1);
    }
    CHECK(dr::active_detour_count() == 0);

    // Auto depth config: no-preview defaults respect observed clear_depth, and permutation search
    // distinguishes Forward-Z, Reversed-Z, already-linear, and ranks 3D scenes above blank/HUD/noise.
    {
        const auto gl_init = dr::default_auto_depth_config(2);
        CHECK(gl_init.linearize && !gl_init.reversed_z);
        const auto dx11_fwd = dr::default_auto_depth_config(1, 1.0f);
        CHECK(!dx11_fwd.reversed_z);
        const auto gl_rev = dr::default_auto_depth_config(2, 0.0f);
        CHECK(gl_rev.reversed_z);

        // Permutation search (backend-agnostic) must distinguish Forward-Z, Reversed-Z, already-linear,
        // and rank a real 3D scene decisively above blank, 2D binary HUD, and random noise passes.
        const uint32_t gw = 64, gh = 36;
        auto make_3d_scene = [&](bool reversed_z, float zn, float zf) {
            std::vector<float> buf(gw * gh);
            for (uint32_t y = 0; y < gh; ++y) {
                for (uint32_t x = 0; x < gw; ++x) {
                    if (y < gh / 3) {
                        buf[y * gw + x] = reversed_z ? 0.0f : 1.0f; // sky
                    } else {
                        const float t = static_cast<float>(y - gh / 3) / static_cast<float>(gh - gh / 3);
                        const float wall = 0.85f + 0.15f * std::sin(static_cast<float>(x) * 0.25f);
                        const float z = zn + (zf - zn) * std::clamp((1.0f - t) * wall, 0.02f, 0.98f);
                        const float d_fwd = (zf * (z - zn)) / (z * (zf - zn));
                        buf[y * gw + x] = reversed_z ? (1.0f - d_fwd) : d_fwd;
                    }
                }
            }
            return buf;
        };
        const auto fwd_scene = make_3d_scene(false, 0.05f, 200.0f);
        // Even with a misleading observed_clear_depth=0.0, real Forward-Z spread must win!
        const auto fwd_res = dr::search_best_depth_config(fwd_scene.data(), gw, gh, 0.0f);
        CHECK(fwd_res.linearize && !fwd_res.reversed_z && fwd_res.score > 2.0f);

        const auto rev_scene = make_3d_scene(true, 0.1f, 500.0f);
        // Even with a misleading observed_clear_depth=1.0, real Reversed-Z spread must win!
        const auto rev_res = dr::search_best_depth_config(rev_scene.data(), gw, gh, 1.0f);
        CHECK(rev_res.linearize && rev_res.reversed_z && rev_res.score > 2.0f);

        std::vector<float> lin_scene(gw * gh);
        for (uint32_t y = 0; y < gh; ++y)
            for (uint32_t x = 0; x < gw; ++x)
                lin_scene[y * gw + x] = 0.08f + 0.84f * (static_cast<float>(y) / static_cast<float>(gh - 1));
        const auto lin_res = dr::search_best_depth_config(lin_scene.data(), gw, gh);
        CHECK(!lin_res.linearize && lin_res.score > 2.0f);

        std::vector<float> blank_pass(gw * gh, 1.0f);
        std::vector<float> hud_pass(gw * gh, 1.0f);
        for (uint32_t y = 30; y < 34; ++y)
            for (uint32_t x = 10; x < 54; ++x)
                hud_pass[y * gw + x] = 0.25f;
        std::vector<float> noise_pass(gw * gh);
        uint32_t rng = 0x12345678u;
        for (float& v : noise_pass) {
            rng = rng * 1664525u + 1013904223u;
            v = static_cast<float>(rng & 0xFFFFu) / 65535.0f;
        }
        const auto blank_res = dr::search_best_depth_config(blank_pass.data(), gw, gh);
        const auto hud_res = dr::search_best_depth_config(hud_pass.data(), gw, gh);
        const auto noise_res = dr::search_best_depth_config(noise_pass.data(), gw, gh);
        CHECK(blank_res.score == 0.0f);
        CHECK(fwd_res.score > hud_res.score * 3.0f);
        CHECK(fwd_res.score > noise_res.score * 2.0f);
    }

    // Initial cycle_depth_seq sync on newly attached hook must NOT advance depth candidate.
    {
        dr::SharedConfig cfg_cycle{};
        cfg_cycle.cycle_depth_seq = 5;
        dr::DepthSelection sel_new{};
        int64_t last_qpc = 0;
        double smoothed_fps = 0.0;
        int64_t now_qpc = 0;
        dr::tick_fps_and_telemetry(&cfg_cycle, 1, last_qpc, dr::qpc_frequency(), smoothed_fps, sel_new, now_qpc);
        CHECK(sel_new.last_cycle_seq == 5 && sel_new.pending_cycles == 0);
        cfg_cycle.cycle_depth_seq = 6;
        dr::tick_fps_and_telemetry(&cfg_cycle, 1, last_qpc, dr::qpc_frequency(), smoothed_fps, sel_new, now_qpc);
        CHECK(sel_new.last_cycle_seq == 6 && sel_new.pending_cycles == 1);
    }

    // Changing capture_generation resets preview cadence so the new preview arrives immediately.
    {
        dr::SharedConfig cfg_cad{};
        cfg_cad.preview_enabled = 1;
        cfg_cad.capture_generation = 1;
        const std::wstring map_name = L"Local\\DepthRecorderRingTestCad-" + std::to_wstring(GetCurrentProcessId());
        const std::wstring evt_name = L"Local\\DepthRecorderEventTestCad-" + std::to_wstring(GetCurrentProcessId());
        dr::IpcRing ring;
        CHECK(ring.open_or_create(true, map_name.c_str(), evt_name.c_str()));
        ring.reset_indices();
        dr::CaptureCadence cadence{};
        const int64_t freq = dr::qpc_frequency();
        const int64_t t0 = 1000000;
        const auto d1 = dr::decide_capture(&cfg_cad, ring, true, t0, freq, cadence);
        CHECK(d1.capture_now() && d1.is_preview);
        // 1ms later on same generation: throttled
        const auto d2 = dr::decide_capture(&cfg_cad, ring, true, t0 + freq / 1000, freq, cadence);
        CHECK(!d2.capture_now());
        // 1ms later on new generation: fires immediately
        cfg_cad.capture_generation = 2;
        const auto d3 = dr::decide_capture(&cfg_cad, ring, true, t0 + freq / 1000, freq, cadence);
        CHECK(d3.capture_now() && d3.is_preview);
        ring.close();
    }

    // Recording capture pacing: 85 FPS -> 55 FPS averages ~55 FPS without multi-frame lag;
    // 60 FPS -> 30 FPS stays locked to exact every-2nd-frame cadence.
    {
        const int64_t freq = 1'000'000;
        int64_t next_qpc = 0;
        int captured = 0;
        for (int f = 0; f < 85; ++f) {
            const int64_t now = (static_cast<int64_t>(f) * freq) / 85;
            if (dr::should_capture_recording_now(now, freq, 55, next_qpc)) ++captured;
        }
        CHECK(captured >= 54 && captured <= 56);

        next_qpc = 0;
        captured = 0;
        for (int f = 0; f < 60; ++f) {
            const int64_t now = (static_cast<int64_t>(f) * freq) / 60;
            if (dr::should_capture_recording_now(now, freq, 30, next_qpc)) ++captured;
        }
        CHECK(captured == 30);
    }

    // Multi-clear & frame-start clear DepthHeuristic invariants
    {
        dr::DepthHeuristic h;
        // Case A: Frame-start bind -> clear -> main world draws (e.g. Source 2 / Deadlock):
        // bind alone must NOT trigger clear_snap, and prefer_clear_snap must stay false.
        h.begin_frame(1);
        h.record_bind(0xD1, 1920, 1080, 1920, 1080);
        CHECK(!h.should_snapshot_before_clear(0xD1, 1));
        h.record_clear(0xD1, 1920, 1080, 1920, 1080);
        h.record_draws(0xD1, 120, 1920, 1080, 1920, 1080);
        CHECK(!h.prefer_clear_snap(0xD1));
        CHECK(h.draws_after_clear(0xD1) == 120);

        // Case B: Tiny pre-pass (5 draws) -> clear -> main world (100 draws):
        // snapshot happens at clear, but Present must prefer live main world over pre-pass snap.
        h.begin_frame(2);
        h.record_draws(0xD1, 5, 1920, 1080, 1920, 1080);
        CHECK(h.should_snapshot_before_clear(0xD1, 1));
        h.record_clear(0xD1, 1920, 1080, 1920, 1080);
        h.record_draws(0xD1, 100, 1920, 1080, 1920, 1080);
        CHECK(!h.prefer_clear_snap(0xD1));

        // Case C: Main world (100 draws) -> clear -> viewmodel (12 draws) -> clear -> UI (3 draws):
        // first clear snaps world, second clear must NOT overwrite with smaller viewmodel pass,
        // and Present must prefer the world clear_snap.
        h.begin_frame(3);
        CHECK(!h.has_multi_clear_history(0xD1)); // previous frame had only 1 clear
        h.record_clear(0xD1, 1920, 1080, 1920, 1080); // start-of-frame clear
        h.record_draws(0xD1, 100, 1920, 1080, 1920, 1080);
        CHECK(h.should_snapshot_before_clear(0xD1, 1));
        h.record_clear(0xD1, 1920, 1080, 1920, 1080); // mid-frame viewmodel clear
        h.record_draws(0xD1, 12, 1920, 1080, 1920, 1080);
        CHECK(!h.should_snapshot_before_clear(0xD1, 1));
        CHECK(h.prefer_clear_snap(0xD1));
        CHECK(h.draws_after_clear(0xD1) == 12);

        // Next frame remembers multi-clear history (prev_clears == 2), then clears history if back to 1 clear.
        h.begin_frame(4);
        CHECK(h.has_multi_clear_history(0xD1));
        h.record_clear(0xD1, 1920, 1080, 1920, 1080, 0.0f);
        h.record_draws(0xD1, 100, 1920, 1080, 1920, 1080);
        // Unrelated buffer clearing to 1.0 must NOT pollute 0xD1's per-candidate last_clear_depth.
        h.record_clear(0xD2, 1920, 1080, 1920, 1080, 1.0f);
        h.record_draws(0xD2, 5, 1920, 1080, 1920, 1080);
        const auto ranked4 = h.ranked_candidates();
        CHECK(ranked4.size() == 2 && ranked4[0].key == 0xD1 && ranked4[0].last_clear_depth == 0.0f);
        CHECK(ranked4[1].key == 0xD2 && ranked4[1].last_clear_depth == 1.0f);
        h.begin_frame(5);
        CHECK(!h.has_multi_clear_history(0xD1));
    }
}

void test_target_selection() {
    const auto make_window = [] {
        return CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
    };
    const HWND primary = make_window();
    const HWND panel = make_window();
    const HWND replacement = make_window();
    CHECK(primary && panel && replacement);
    dr::SharedConfig config;
    CHECK(dr::register_and_is_selected_swapchain(&config, 0x1000, 1920, 1080, primary));
    const auto selected = dr::swapchain_target(config.swapchains[0]);
    CHECK(dr::largest_swapchain_index(config) == 0);

    // An allocator can reuse a swapchain pointer for a different window.
    CHECK(!dr::register_and_is_selected_swapchain(&config, 0x1000, 384, 256, panel));
    CHECK(config.swapchain_count == 2);
    CHECK(dr::largest_swapchain_index(config) == 0);
    CHECK(!dr::register_and_is_selected_swapchain(&config, 0x1000, 2048, 1080, panel));
    CHECK(dr::largest_swapchain_index(config) == 1);
    CHECK(!dr::register_and_is_selected_swapchain(&config, 0x1000, 384, 256, panel));

    config.swapchains[0].last_present_ms = GetTickCount64() - 501;
    CHECK(dr::register_and_is_selected_swapchain(&config, 0x2000, 1600, 900, primary));
    CHECK(dr::swapchain_target(config.swapchains[0]) == selected);

    CHECK(DestroyWindow(primary));
    CHECK(!dr::register_and_is_selected_swapchain(&config, 0x2000, 512, 256, replacement));
    CHECK(config.swapchain_count == 3);
    CHECK(dr::swapchain_target(config.swapchains[0]) == selected);
    CHECK(dr::largest_swapchain_index(config) == 2);
    CHECK(DestroyWindow(panel));
    CHECK(DestroyWindow(replacement));
}

void test_preview_extent() {
    const auto landscape = dr::fit_frame(2200, 1238, 240, 240);
    CHECK(landscape.width == 240 && landscape.height == 135 && landscape.left == 0 && landscape.top == 52);
    const auto portrait = dr::fit_frame(1080, 1920, 240, 240);
    CHECK(portrait.width == 135 && portrait.height == 240 && portrait.left == 52 && portrait.top == 0);
    // Regression: RecordingTimeline(0, 0, 0) must not divide by zero.
    {
        dr::RecordingTimeline zero_tl(100, 0, 0);
        CHECK(zero_tl.sample_time(5) >= 100);
        CHECK(zero_tl.frame_count(200) >= 1);
    }

    // Regression: fit_frame(0, ...) and FrameFitter on 0-dim / truncated source must not crash or OOB.
    {
        const auto z1 = dr::fit_frame(0, 0, 1920, 1080);
        const auto z2 = dr::fit_frame(1920, 1080, 0, 0);
        CHECK(z1.width == 0 && z1.height == 0 && z2.width == 0 && z2.height == 0);
        dr::FrameHeader canvas{};
        canvas.width = 64; canvas.height = 64;
        canvas.color_bytes = 64 * 64 * 4; canvas.depth_bytes = 64 * 64 * 4;
        dr::FrameFitter fitter(canvas);
        dr::FramePacket bad{};
        bad.header.width = 0; bad.header.height = 64; bad.header.qpc_timestamp = 77;
        fitter.fit(bad);
        CHECK(fitter.for_frame(bad).color.size() == canvas.color_bytes);
    }

    // Regression: IpcRing::try_peek drops corrupted oversized payload headers safely.
    {
        dr::IpcRing r;
        const std::wstring mn = L"Local\\DepthRecorderRingCorrupt-" + std::to_wstring(GetCurrentProcessId());
        const std::wstring en = L"Local\\DepthRecorderEvtCorrupt-" + std::to_wstring(GetCurrentProcessId());
        CHECK(r.open_or_create(true, mn.c_str(), en.c_str()));
        r.reset_indices();
        CHECK(r.begin_push(64) != nullptr);
        dr::FrameHeader bad_h{};
        bad_h.color_bytes = 0xFFFFFFFFu;
        bad_h.depth_bytes = 0xFFFFFFFFu;
        r.commit_push(bad_h);
        dr::FrameHeader out_h{};
        CHECK(r.try_peek(out_h) == nullptr);
        r.close();
    }

    // Regression: depth_math.h must remain finite and valid on NaN / +/-Inf / non-positive inputs.
    {
        const float edge[] = {0.0f, -1.0f, 0.5f, 1e9f,
                              std::numeric_limits<float>::quiet_NaN(),
                              std::numeric_limits<float>::infinity(),
                              -std::numeric_limits<float>::infinity()};
        const std::vector<float> bad_grid(64, std::numeric_limits<float>::quiet_NaN());
        for (float zn : edge) {
            const auto d = dr::default_auto_depth_config(1, zn);
            CHECK(std::isfinite(d.z_near) && std::isfinite(d.z_far) && d.z_near > 0.0f && d.z_far > d.z_near);
            const auto s = dr::search_best_depth_config(bad_grid.data(), 8, 8, zn);
            CHECK(std::isfinite(s.score) && std::isfinite(s.z_near) && std::isfinite(s.z_far));
            for (float zf : edge) {
                const float l = dr::linearize_depth(0.5f, zn, zf, true);
                CHECK(std::isfinite(l) && l >= 0.0f && l <= 1.0f);
            }
        }
        CHECK(std::isfinite(dr::saturate(std::numeric_limits<float>::quiet_NaN())));
    }

    // Regression: VideoEncoder::start rejects 0 / oversized dims and 0 fps upfront.
    {
        dr::VideoEncoder bad_enc;
        dr::EncoderSettings s{};
        s.output_dir = std::filesystem::temp_directory_path().wstring();
        s.fps = 30;
        CHECK(!bad_enc.start(0, 64, s));
        CHECK(!bad_enc.start(20000, 64, s));
        s.fps = 0;
        CHECK(!bad_enc.start(64, 64, s));
    }

    // Regression: read_drd_file rejects zero dims, uint32 overflow, OOM bomb, and truncated headers.
    {
        const auto bad_drd = std::filesystem::temp_directory_path() /
            (L"dr_fuzz_reg_" + std::to_wstring(GetCurrentProcessId()) + L".drd");
        auto check_reject = [&](const std::vector<uint8_t>& bytes) {
            {
                std::ofstream o(bad_drd, std::ios::binary | std::ios::trunc);
                o.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
            }
            dr::DrdFileHeader h{};
            std::vector<dr::DrdFrameHeader> fhs;
            std::vector<std::vector<float>> frs;
            CHECK(!dr::read_drd_file(bad_drd, h, fhs, frs));
        };
        // Zero width
        { dr::DrdFileHeader h{}; h.width = 0; h.height = 64; std::vector<uint8_t> b(sizeof(h)); std::memcpy(b.data(), &h, sizeof(h)); check_reject(b); }
        // Truncated frame header (12 bytes)
        { dr::DrdFileHeader h{}; h.width = 64; h.height = 64; std::vector<uint8_t> b(sizeof(h) + 12, 0); std::memcpy(b.data(), &h, sizeof(h)); check_reject(b); }
        // 65536x65536 uint32 overflow
        {
            dr::DrdFileHeader h{}; h.width = 65536; h.height = 65536;
            dr::DrdFrameHeader fh{}; fh.compressed_bytes = 16; fh.uncompressed_bytes = 0;
            std::vector<uint8_t> b(sizeof(h) + sizeof(fh) + 16, 0);
            std::memcpy(b.data(), &h, sizeof(h)); std::memcpy(b.data() + sizeof(h), &fh, sizeof(fh));
            check_reject(b);
        }
        // 2 GB compressed_bytes OOM bomb in 72-byte file
        {
            dr::DrdFileHeader h{}; h.width = 64; h.height = 64;
            dr::DrdFrameHeader fh{}; fh.compressed_bytes = 0x7FFFFFFFu; fh.uncompressed_bytes = 64 * 64 * 4;
            std::vector<uint8_t> b(sizeof(h) + sizeof(fh) + 16, 0xAB);
            std::memcpy(b.data(), &h, sizeof(h)); std::memcpy(b.data() + sizeof(h), &fh, sizeof(fh));
            check_reject(b);
        }
        std::error_code ec;
        std::filesystem::remove(bad_drd, ec);
    }

    // Regression: Dev mode settings persist via INI and Dev-off clamps hidden RawFloat32 ML mode to Gray8.
    {
        const auto ini_path = (std::filesystem::temp_directory_path() /
            (L"dr_dev_ini_" + std::to_wstring(GetCurrentProcessId()) + L".ini")).wstring();
        dr::RecorderAppState s1;
        dr::SharedConfig c1{};
        s1.dev_mode = true;
        s1.auto_pack_ml = true;
        s1.auto_delete_raw_clip = true;
        s1.shards_dir = L"C:\\custom_shards";
        c1.depth_mode = static_cast<LONG>(dr::DepthMode::RawFloat32);
        dr::save_settings_ini(s1, &c1, ini_path);

        dr::RecorderAppState s2;
        dr::SharedConfig c2{};
        dr::load_settings_ini(s2, &c2, ini_path);
        CHECK(s2.dev_mode && s2.auto_pack_ml && s2.auto_delete_raw_clip);
        CHECK(s2.shards_dir == L"C:\\custom_shards");
        CHECK(c2.depth_mode == static_cast<LONG>(dr::DepthMode::RawFloat32) && c2.ml_capture_mode == 1);

        // Turning Dev Mode off while INI still had DepthMode=3 must clamp back to Gray8 (0) and ml_capture_mode=0.
        s1.dev_mode = false;
        dr::save_settings_ini(s1, &c1, ini_path);
        dr::RecorderAppState s3;
        dr::SharedConfig c3{};
        dr::load_settings_ini(s3, &c3, ini_path);
        CHECK(!s3.dev_mode && c3.depth_mode == 0 && c3.ml_capture_mode == 0);
        std::error_code ec;
        std::filesystem::remove(ini_path, ec);
    }

    // Regression: flip_depth_y inverts source_scale_y and shifts source_top cleanly for ANGLE/WebGL depth.
    {
        dr::SharedConfig c_flip{};
        c_flip.flip_depth_y = 1;
        const auto p = dr::make_depth_convert_params(1920, 1080, 1920, 1080, 3, &c_flip);
        CHECK(std::fabs(p.source_scale_y + 1.0f) < 1e-6f);
        CHECK(std::fabs(p.source_top - 1080.0f) < 1e-5f);
        CHECK(static_cast<int>((0.0f + 0.5f) * p.source_scale_y + p.source_top) == 1079);
        CHECK(static_cast<int>((1079.0f + 0.5f) * p.source_scale_y + p.source_top) == 0);
    }
}

void test_encoder(const std::wstring& ffmpeg, const std::filesystem::path& directory) {
    constexpr uint32_t width = 128, height = 72, pixels = width * height;
    dr::EncoderSettings settings{directory.wstring(), dr::DepthMode::Rgb24Lossless, true, 60};
    settings.software_only = true;
    dr::VideoEncoder encoder;
    CHECK(encoder.prepare(width, height, settings));
    CHECK(std::filesystem::is_empty(directory));
    CHECK(encoder.start(width, height, settings));
    std::vector<uint8_t> color(pixels * 4), depth(pixels * 4);
    // Frame 2 is repeated to model a missing capture. Distinct levels survive H.264.
    const uint8_t ids[] = {1, 2, 2, 3, 4, 5, 6};
    for (const uint8_t id : ids) {
        for (uint32_t i = 0; i < pixels; ++i) {
            color[i * 4] = color[i * 4 + 1] = color[i * 4 + 2] = id * 32;
            depth[i * 4] = id;
            depth[i * 4 + 1] = static_cast<uint8_t>(i >> 8);
            depth[i * 4 + 2] = static_cast<uint8_t>(i);
        }
        CHECK(encoder.write_frame(color.data(), static_cast<uint32_t>(color.size()),
                                  depth.data(), static_cast<uint32_t>(depth.size())));
    }
    CHECK(encoder.stop());
    CHECK(std::distance(std::filesystem::directory_iterator(encoder.last_folder()),
                        std::filesystem::directory_iterator()) == 2);
    const auto color_frames = read_frames(ffmpeg, encoder.last_color_path(), directory / L"color.raw");
    const auto depth_frames = read_frames(ffmpeg, encoder.last_depth_path(), directory / L"depth.raw");
    CHECK(color_frames.size() == std::size(ids) * pixels * 3);
    CHECK(depth_frames.size() == color_frames.size());
    for (size_t frame = 0; frame < std::size(ids); ++frame) {
        const size_t base = frame * pixels * 3;
        const int level = ids[frame] * 32;
        CHECK(std::abs(color_frames[base] - level) < 8);
        for (uint32_t pixel = 0; pixel < pixels; ++pixel) {
            CHECK(depth_frames[base + pixel * 3] == ids[frame]);
            CHECK(depth_frames[base + pixel * 3 + 1] == static_cast<uint8_t>(pixel >> 8));
            CHECK(depth_frames[base + pixel * 3 + 2] == static_cast<uint8_t>(pixel));
        }
    }

    const auto first_output = encoder.last_folder();
    CHECK(encoder.start(width, height, settings));
    CHECK(encoder.write_frame(color.data(), static_cast<uint32_t>(color.size()),
                              depth.data(), static_cast<uint32_t>(depth.size())));
    CHECK(!encoder.write_frame(color.data(), static_cast<uint32_t>(color.size()), nullptr, 0));
    CHECK(!encoder.stop(false, L"Recording fell behind the output clock."));
    CHECK(encoder.last_folder() != first_output);
    CHECK(encoder.last_folder().ends_with(L"_partial"));
    CHECK(std::filesystem::exists(first_output));
    CHECK(encoder.error().find(L"fell behind") != std::wstring::npos);
    // Occupy the output path so FFmpeg itself exits when it tries to open depth.
    CHECK(encoder.start(width, height, settings));
    std::ofstream(std::filesystem::path(encoder.last_depth_path())) << "existing file";
    CHECK(std::filesystem::is_regular_file(encoder.last_depth_path()));
    bool failed = false;
    for (int i = 0; i < 32; ++i) {
        if (!encoder.write_frame(color.data(), static_cast<uint32_t>(color.size()),
                                 depth.data(), static_cast<uint32_t>(depth.size()))) {
            failed = true;
            break;
        }
    }
    CHECK(failed);
    CHECK(!encoder.stop(false));
    CHECK(encoder.last_folder().ends_with(L"_partial"));
    CHECK(encoder.error().find(L"depth") != std::wstring::npos);
    CHECK(encoder.error().find(L"already exists") != std::wstring::npos);

    CHECK(encoder.start(width, height, settings));
    CHECK(encoder.write_frame(color.data(), static_cast<uint32_t>(color.size()),
                              depth.data(), static_cast<uint32_t>(depth.size())));
    const auto staging = std::filesystem::path(encoder.last_color_path()).parent_path().wstring();
    const std::wstring partial_suffix = L"_partial";
    CHECK(staging.ends_with(partial_suffix));
    const auto final_folder = std::filesystem::path(staging.substr(0, staging.size() - partial_suffix.size()));
    CHECK(std::filesystem::create_directory(final_folder));
    const auto sentinel = final_folder / L"keep.txt";
    std::ofstream(sentinel) << "existing folder";
    CHECK(!encoder.stop());
    CHECK(encoder.last_folder() == staging);
    CHECK(encoder.error().find(L"output folder") != std::wstring::npos);
    CHECK(std::filesystem::exists(sentinel));
    CHECK(std::filesystem::is_regular_file(encoder.last_color_path()));
    CHECK(std::filesystem::is_regular_file(encoder.last_depth_path()));

    CHECK(encoder.start(width, height, settings));
    CHECK(encoder.write_frame(color.data(), static_cast<uint32_t>(color.size()),
                              depth.data(), static_cast<uint32_t>(depth.size())));
    CHECK(encoder.stop());
    CHECK(!encoder.last_folder().ends_with(L"_partial"));
    CHECK(std::distance(std::filesystem::directory_iterator(encoder.last_folder()),
                        std::filesystem::directory_iterator()) == 2);

    // ML capture mode: visually-lossless 4:4:4 MKV + bit-exact Zstd byte-shuffled R32_FLOAT DRD + sidecars
    dr::EncoderSettings ml_settings{};
    ml_settings.output_dir = directory.wstring();
    ml_settings.depth_mode = dr::DepthMode::RawFloat32;
    ml_settings.depth_enabled = true;
    ml_settings.fps = 30;
    ml_settings.software_only = true;
    ml_settings.ml_capture = true;
    ml_settings.backend_name = "DX11";
    ml_settings.game_exe = "sample_game.exe";

    CHECK(encoder.prepare(width, height, ml_settings));
    CHECK(encoder.start(width, height, ml_settings));
    std::vector<std::vector<float>> expected_depths;
    for (uint32_t f = 0; f < 5; ++f) {
        std::vector<float> dframe(pixels);
        for (uint32_t i = 0; i < pixels; ++i) {
            color[i * 4 + 0] = static_cast<uint8_t>(20 + f * 40);
            color[i * 4 + 1] = static_cast<uint8_t>(40 + f * 35);
            color[i * 4 + 2] = static_cast<uint8_t>(60 + f * 30);
            color[i * 4 + 3] = 255;
            dframe[i] = (i < pixels / 4) ? 0.0f : (1e-5f * static_cast<float>(f + 1) + static_cast<float>(i) / 1e6f);
        }
        dr::FrameHeader hdr{};
        hdr.width = width;
        hdr.height = height;
        hdr.color_bytes = static_cast<uint32_t>(color.size());
        hdr.depth_bytes = static_cast<uint32_t>(dframe.size() * sizeof(float));
        hdr.depth_mode = static_cast<uint32_t>(dr::DepthMode::RawFloat32);
        hdr.has_depth = 1;
        hdr.capture_frame_index = 100 + f * 2;
        hdr.qpc_timestamp = 1000000 + static_cast<int64_t>(f) * 333333;
        hdr.qpc_freq = 10000000;
        hdr.depth_src_width = width;
        hdr.depth_src_height = height;
        hdr.depth_src_format = 40; // DXGI_FORMAT_D32_FLOAT
        hdr.clear_depth_value = 0.0f;
        hdr.capture_flags = dr::kCaptureFlagClearSnapUsed;
        CHECK(encoder.write_frame_with_meta(hdr, color.data(),
                                            reinterpret_cast<const uint8_t*>(dframe.data()), f == 2 ? 1u : 0u));
        expected_depths.push_back(std::move(dframe));
    }
    CHECK(encoder.stop());
    CHECK(!encoder.last_folder().ends_with(L"_partial"));
    CHECK(std::distance(std::filesystem::directory_iterator(encoder.last_folder()),
                        std::filesystem::directory_iterator()) == 4);

    // Verify bit-exact Zstd DRD depth round-trip
    dr::DrdFileHeader drd_hdr{};
    std::vector<dr::DrdFrameHeader> drd_fhdrs;
    std::vector<std::vector<float>> drd_frames;
    CHECK(dr::read_drd_file(encoder.last_depth_path(), drd_hdr, drd_fhdrs, drd_frames));
    CHECK(drd_hdr.width == width && drd_hdr.height == height && drd_hdr.frame_count == 5);
    CHECK(drd_frames.size() == 5 && drd_fhdrs.size() == 5);
    for (size_t f = 0; f < 5; ++f) {
        CHECK(drd_fhdrs[f].capture_frame_index == 100 + f * 2);
        CHECK(std::memcmp(drd_frames[f].data(), expected_depths[f].data(), pixels * sizeof(float)) == 0);
    }

    // Verify clip_meta.json and frames.jsonl
    {
        std::ifstream meta_in(encoder.last_meta_path());
        std::ostringstream ss;
        ss << meta_in.rdbuf();
        const std::string meta_txt = ss.str();
        CHECK(meta_txt.find("\"game_exe\": \"sample_game.exe\"") != std::string::npos);
        CHECK(meta_txt.find("\"observed_clear_depth\": 0") != std::string::npos);
        CHECK(meta_txt.find("\"frames_written\": 5") != std::string::npos);
        CHECK(meta_txt.find("\"frames_dropped\": 1") != std::string::npos);
        CHECK(meta_txt.find("\"depth_encoding\": \"drd1_f32_byteshuffle_zstd\"") != std::string::npos);
    }
    {
        std::ifstream jsonl_in(encoder.last_frames_jsonl_path());
        size_t lines = 0;
        std::string line;
        while (std::getline(jsonl_in, line)) {
            if (!line.empty()) ++lines;
        }
        CHECK(lines == 5);
    }
    // Verify 4:4:4 CRF 8 color MKV decodes cleanly with visually lossless accuracy
    const auto ml_color = read_frames(ffmpeg, encoder.last_color_path(), directory / L"ml_color.raw");
    CHECK(ml_color.size() == 5 * pixels * 3);
    for (uint32_t f = 0; f < 5; ++f) {
        const size_t base = static_cast<size_t>(f) * pixels * 3;
        // Input was BGRA (B=20+40f, G=40+35f, R=60+30f) -> decoded RGB24 is (R, G, B)
        CHECK(std::abs(static_cast<int>(ml_color[base + 0]) - static_cast<int>(60 + f * 30)) <= 3);
        CHECK(std::abs(static_cast<int>(ml_color[base + 1]) - static_cast<int>(40 + f * 35)) <= 3);
        CHECK(std::abs(static_cast<int>(ml_color[base + 2]) - static_cast<int>(20 + f * 40)) <= 3);
    }

    // Verify prefer_ml_nvenc switches ML codec preference cleanly (and invalidates EncoderKey)
    {
        dr::EncoderSettings ml_pref = settings;
        ml_pref.depth_mode = dr::DepthMode::RawFloat32;
        ml_pref.ml_capture = true;
        ml_pref.software_only = false;
        ml_pref.prefer_ml_nvenc = false;
        CHECK(encoder.prepare(160, 120, ml_pref));
        CHECK(encoder.prepared_codec() == "libx264");
        ml_pref.prefer_ml_nvenc = true;
        CHECK(encoder.prepare(160, 120, ml_pref));
        CHECK(encoder.prepared_codec() == "h264_nvenc" || encoder.prepared_codec() == "libx264");
        ml_pref.prefer_ml_nvenc = false;
        CHECK(encoder.prepare(160, 120, ml_pref));
        CHECK(encoder.prepared_codec() == "libx264");
    }

    // Verify AVX2 RGBA/BGRA -> full-range BT.709 YUV444P parity (including non-multiple-of-16 tail & neutral grays)
    {
        constexpr uint32_t tw = 37, th = 19; // non-multiple of 16 to exercise both AVX2 and scalar tail
        constexpr size_t tn = tw * th;
        std::vector<uint8_t> src(tn * 4), yuv(tn * 3);
        for (bool is_rgba : {false, true}) {
            for (size_t i = 0; i < tn; ++i) {
                const uint8_t r = (i < 256) ? static_cast<uint8_t>(i) : static_cast<uint8_t>((i * 37) & 255);
                const uint8_t g = (i < 256) ? static_cast<uint8_t>(i) : static_cast<uint8_t>((i * 73 + 17) & 255);
                const uint8_t b = (i < 256) ? static_cast<uint8_t>(i) : static_cast<uint8_t>((i * 131 + 53) & 255);
                src[i * 4 + (is_rgba ? 0 : 2)] = r;
                src[i * 4 + 1] = g;
                src[i * 4 + (is_rgba ? 2 : 0)] = b;
                src[i * 4 + 3] = 255;
            }
            dr::convert_rgbx_to_yuv444p_bt709_full(src.data(), yuv.data(), tw, th, is_rgba);
            for (size_t i = 0; i < tn; ++i) {
                const double r = src[i * 4 + (is_rgba ? 0 : 2)];
                const double g = src[i * 4 + 1];
                const double b = src[i * 4 + (is_rgba ? 2 : 0)];
                const double y_ref = 0.2126 * r + 0.7152 * g + 0.0722 * b;
                const double u_ref = 128.0 - 0.1145721 * r - 0.3854279 * g + 0.5 * b;
                const double v_ref = 128.0 + 0.5 * r - 0.4541529 * g - 0.0458471 * b;
                CHECK(std::abs(static_cast<double>(yuv[i]) - y_ref) <= 1.0);
                CHECK(std::abs(static_cast<double>(yuv[tn + i]) - u_ref) <= 1.0);
                CHECK(std::abs(static_cast<double>(yuv[tn * 2 + i]) - v_ref) <= 1.0);
                if (i < 256) {
                    // Neutral grays must be bit-exact (Y=i, U=128, V=128).
                    CHECK(yuv[i] == static_cast<uint8_t>(i) && yuv[tn + i] == 128 && yuv[tn * 2 + i] == 128);
                }
            }
        }
    }

    // Verify memcpy_streaming handles arbitrary unaligned dst/src offsets and sizes cleanly
    {
        std::vector<uint8_t> src(4096 + 64), dst(4096 + 64, 0);
        for (size_t i = 0; i < src.size(); ++i) src[i] = static_cast<uint8_t>((i * 29 + 7) & 255);
        for (size_t off : {0u, 1u, 3u, 7u, 15u}) {
            for (size_t len : {0u, 17u, 255u, 256u, 513u, 4096u}) {
                std::fill(dst.begin(), dst.end(), 0xCC);
                dr::memcpy_streaming(dst.data() + off, src.data() + (off ^ 5u), len);
                CHECK(std::memcmp(dst.data() + off, src.data() + (off ^ 5u), len) == 0);
                if (off > 0) CHECK(dst[off - 1] == 0xCC);
                CHECK(dst[off + len] == 0xCC);
            }
        }
    }
}

void test_spawn_handle_isolation_and_rename_retry() {
    const auto base = std::filesystem::temp_directory_path() /
        (L"dr-handle-iso-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
    const auto staging = base / L"clip_partial";
    const auto final_dir = base / L"clip_final";
    std::filesystem::create_directories(staging);

    // 1. Open an inheritable MSVC CRT file handle inside staging_partial (mirrors frames.jsonl / _depth.drd).
    std::ofstream live_file(staging / L"frames.jsonl", std::ios::binary | std::ios::trunc);
    CHECK(live_file.is_open());
    live_file << "{\"seq\":0}\n";
    live_file.flush();

    // 2. Spawn a live child process via spawn_process_with_handles with duplicate stdout==stderr pipe handles.
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE read_h = nullptr, write_h = nullptr;
    CHECK(CreatePipe(&read_h, &write_h, &sa, 4096));
    SetHandleInformation(read_h, HANDLE_FLAG_INHERIT, 0);

    std::wstring cmd = L"cmd.exe /c \"echo child_ok & ping -n 2 127.0.0.1 >nul\"";
    PROCESS_INFORMATION pi{};
    CHECK(dr::spawn_process_with_handles(cmd, CREATE_NO_WINDOW, nullptr, write_h, write_h, pi));
    CloseHandle(write_h);
    CloseHandle(pi.hThread);

    // Wait until the child is definitely running (stdout received) before closing & renaming in parent.
    char buf[64]{};
    DWORD got = 0;
    CHECK(ReadFile(read_h, buf, sizeof(buf) - 1, &got, nullptr) && got > 0);
    CHECK(std::string_view(buf, got).find("child_ok") != std::string_view::npos);

    // 3. Close parent handle and IMMEDIATELY rename staging -> final while child is STILL alive.
    // Without PROC_THREAD_ATTRIBUTE_HANDLE_LIST, the child holds an inherited handle to frames.jsonl and rename fails!
    live_file.close();
    std::error_code ec;
    std::filesystem::rename(staging, final_dir, ec);
    CHECK(!ec);
    CHECK(std::filesystem::is_regular_file(final_dir / L"frames.jsonl"));

    // 4. Verify rename_with_retry succeeds when a transient sharing lock is held briefly and released.
    const auto renamed2 = base / L"clip_final_2";
    HANDLE lock_h = CreateFileW((final_dir / L"frames.jsonl").c_str(), GENERIC_READ, 0, nullptr,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(lock_h != INVALID_HANDLE_VALUE);
    std::thread releaser([lock_h] {
        Sleep(120);
        CloseHandle(lock_h);
    });
    ec.clear();
    CHECK(dr::rename_with_retry(final_dir, renamed2, ec));
    CHECK(!ec && std::filesystem::is_regular_file(renamed2 / L"frames.jsonl"));
    releaser.join();

    CloseHandle(read_h);
    WaitForSingleObject(pi.hProcess, 5000);
    CloseHandle(pi.hProcess);
    std::filesystem::remove_all(base, ec);
}

} // namespace

int main(int argc, char**) {
    try {
        test_timing();
        test_target_selection();
        test_preview_extent();
        test_ipc_ring();
        test_slot_tracker();
        test_frame_inbox_and_fitter();
        test_shared_log_ring();
        test_depth_selection_and_config_atomics();
        test_spawn_handle_isolation_and_rename_retry();
        if (argc > 1) return 0;
        const auto ffmpeg = dr::VideoEncoder::find_ffmpeg();
        if (ffmpeg.empty()) {
            std::puts("FFmpeg is missing beside the test executable.");
            return 77;
        }
        const auto directory = std::filesystem::temp_directory_path() /
            (L"depth-recorder-test-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
        std::filesystem::create_directory(directory);
        test_encoder(ffmpeg, directory);
        std::filesystem::remove_all(directory);
        std::puts("Timing and two-stream FFmpeg tests passed.");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Test failed: %s\n", error.what());
        return 1;
    }
}
