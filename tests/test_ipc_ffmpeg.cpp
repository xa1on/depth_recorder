#include "common/depth_math.h"
#include "common/frame_extent.h"
#include "common/ipc_ring.h"
#include "hook/slot_ring.h"
#include "recorder/encoder.h"
#include "recorder/frame_inbox.h"
#include "recorder/logger.h"
#include "recorder/timeline.h"

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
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
}

void test_ipc_ring() {
    dr::IpcRing ring;
    CHECK(ring.open_or_create(true));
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
    CHECK(dr::active_detours().load() == 0);
    {
        dr::DetourScope d1;
        CHECK(dr::active_detours().load() == 1);
        {
            dr::DetourScope d2;
            CHECK(dr::active_detours().load() == 2);
        }
        CHECK(dr::active_detours().load() == 1);
    }
    CHECK(dr::active_detours().load() == 0);

    // Auto depth config: OpenGL sets standard-Z (reversed_z=false) & linearize=true,
    // and dark/bright previews both converge immediately to ~0.5 mid-gray in 1 click.
    {
        const auto gl_init = dr::compute_auto_depth_config(2, false, true, 0.1f, 500.0f, {});
        CHECK(gl_init.linearize && !gl_init.reversed_z);

        // Dark DX11 preview (median ~20/255 at R=5000): must brighten to ~0.5, not darken!
        const float raw_d = 1.0f - 0.99746f; // reversed-Z hardware depth
        const uint8_t cur_luma = dr::to_u8(dr::linearize_depth(raw_d, 0.1f, 500.0f, true));
        CHECK(cur_luma < 30);
        std::vector<uint8_t> dark_lumas(128, cur_luma);
        const auto fixed_dark = dr::compute_auto_depth_config(1, true, true, 0.1f, 500.0f, dark_lumas);
        const float after_dark = dr::linearize_depth(raw_d, fixed_dark.z_near, fixed_dark.z_far, fixed_dark.reversed_z);
        CHECK(fixed_dark.linearize && fixed_dark.reversed_z);
        CHECK(std::fabs(after_dark - 0.5f) < 0.05f);

        // Bright OpenGL preview (median ~230/255 at R=300): must darken to ~0.5, not brighten!
        const float gl_raw = 0.9996f;
        const uint8_t gl_luma = dr::to_u8(dr::linearize_depth(gl_raw, 0.5f, 150.0f, false));
        CHECK(gl_luma > 210);
        std::vector<uint8_t> bright_lumas(128, gl_luma);
        const auto fixed_bright = dr::compute_auto_depth_config(2, true, false, 0.5f, 150.0f, bright_lumas);
        const float after_bright = dr::linearize_depth(gl_raw, fixed_bright.z_near, fixed_bright.z_far, fixed_bright.reversed_z);
        CHECK(fixed_bright.linearize && !fixed_bright.reversed_z);
        CHECK(std::fabs(after_bright - 0.5f) < 0.05f);

        // Clipped all-black preview must decrease ratio R (brighten), never increase R!
        std::vector<uint8_t> all_black(128, 0);
        const auto unclipped = dr::compute_auto_depth_config(1, true, true, 0.1f, 500.0f, all_black);
        CHECK((unclipped.z_far / unclipped.z_near) < (500.0f / 0.1f));

        // Raw preview (e.g. Rgb24Lossless where cur_linearize=false): DX11 reversed-Z raw depth ~0.005
        const uint8_t raw_luma = dr::to_u8(0.008f); // ~2/255
        std::vector<uint8_t> raw_lumas(128, raw_luma);
        const auto fixed_raw = dr::compute_auto_depth_config(1, false, true, 0.1f, 500.0f, raw_lumas);
        const float after_raw = dr::linearize_depth(static_cast<float>(raw_luma) / 255.0f,
                                                    fixed_raw.z_near, fixed_raw.z_far, fixed_raw.reversed_z);
        CHECK(fixed_raw.linearize && fixed_raw.reversed_z);
        CHECK(std::fabs(after_raw - 0.5f) < 0.05f);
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
        dr::IpcRing ring;
        CHECK(ring.open_or_create(true));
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
