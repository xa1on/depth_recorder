#include "packer/drd_log16.h"
#include "packer/fov_solver.h"
#include "recorder/depth_zstd_writer.h"

#include <windows.h>
#undef near
#undef far
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

using namespace dr::packer;

namespace {

#define CHECK(expr) do { if (!(expr)) throw std::runtime_error("Check failed: " #expr); } while (0)

void test_log16_and_forward_z() {
    constexpr size_t N = 2048;
    std::vector<float> disp(N);
    for (size_t i = 0; i < N; ++i) {
        const double t = static_cast<double>(i) / static_cast<double>(N - 1);
        disp[i] = static_cast<float>(std::exp(std::log(static_cast<double>(kLog16Eps)) * (1.0 - t)));
    }

    // 1. Reversed-Z (clear = 0.0)
    std::vector<float> rev_raw;
    rev_raw.push_back(0.0f);
    rev_raw.push_back(std::numeric_limits<float>::quiet_NaN());
    rev_raw.push_back(-0.25f); // sign-bit tagged post-clear viewmodel pixel
    rev_raw.insert(rev_raw.end(), disp.begin(), disp.end());

    std::vector<uint16_t> u16_rev(rev_raw.size());
    convert_depth_f32_to_log16_and_qc(rev_raw.data(), static_cast<uint32_t>(rev_raw.size()), 1, 0.0f, true, u16_rev.data());
    CHECK(u16_rev[0] == kLog16Sky);
    CHECK(u16_rev[1] == kLog16Invalid);
    CHECK(u16_rev[2] == kLog16Invalid);

    double max_rel = 0.0;
    for (size_t i = 0; i < N; ++i) {
        const float rec = log16_to_disparity_scalar(u16_rev[3 + i]);
        max_rel = std::max(max_rel, std::fabs(static_cast<double>(rec) - disp[i]) / disp[i]);
    }
    CHECK(max_rel < 2.5e-4);

    // 2. Forward-Z (clear = 1.0): distant region [0.90, 0.999] must NOT be crushed!
    std::vector<float> fwd_raw(1 + N);
    fwd_raw[0] = 1.0f;
    for (size_t i = 0; i < N; ++i) {
        const double t = static_cast<double>(i) / static_cast<double>(N - 1);
        const float d = static_cast<float>(std::exp(std::log(1e-5) * (1.0 - t)));
        fwd_raw[1 + i] = 1.0f - d;
    }
    std::vector<uint16_t> u16_fwd(fwd_raw.size());
    convert_depth_f32_to_log16_and_qc(fwd_raw.data(), static_cast<uint32_t>(fwd_raw.size()), 1, 1.0f, true, u16_fwd.data());
    CHECK(u16_fwd[0] == kLog16Sky);
    std::vector<uint16_t> far_bins;
    for (size_t i = 0; i < N; ++i) {
        const float d = 1.0f - fwd_raw[1 + i];
        if (d >= 1e-3f && d <= 0.1f) far_bins.push_back(u16_fwd[1 + i]);
    }
    std::sort(far_bins.begin(), far_bins.end());
    far_bins.erase(std::unique(far_bins.begin(), far_bins.end()), far_bins.end());
    CHECK(far_bins.size() > 600);

    // 3. 2-lane byte shuffle round-trip
    std::vector<uint8_t> shuf(u16_rev.size() * 2);
    std::vector<uint16_t> unshuf(u16_rev.size());
    byte_shuffle_2(u16_rev.data(), shuf.data(), u16_rev.size());
    byte_unshuffle_2(shuf.data(), unshuf.data(), u16_rev.size());
    CHECK(unshuf == u16_rev);

    // 4. reconcile_clear_depth catches contradictory or missing clear_depth
    {
        std::vector<float> rev_scene(4096);
        for (size_t i = 0; i < rev_scene.size(); ++i) rev_scene[i] = 0.0005f + 0.015f * (static_cast<float>(i) / 4096.0f);
        bool ov = false;
        CHECK(reconcile_clear_depth(1.0f, rev_scene.data(), rev_scene.size(), &ov) == 0.0f && ov);
        CHECK(reconcile_clear_depth(0.0f, rev_scene.data(), rev_scene.size(), &ov) == 0.0f && !ov);
        CHECK(reconcile_clear_depth(std::numeric_limits<float>::quiet_NaN(), rev_scene.data(), rev_scene.size(), &ov) == 0.0f && !ov);

        std::vector<float> fwd_scene(4096);
        for (size_t i = 0; i < fwd_scene.size(); ++i) fwd_scene[i] = 0.90f + 0.099f * (static_cast<float>(i) / 4096.0f);
        CHECK(reconcile_clear_depth(0.0f, fwd_scene.data(), fwd_scene.size(), &ov) == 1.0f && ov);
        CHECK(reconcile_clear_depth(1.0f, fwd_scene.data(), fwd_scene.size(), &ov) == 1.0f && !ov);
        CHECK(reconcile_clear_depth(std::numeric_limits<float>::quiet_NaN(), fwd_scene.data(), fwd_scene.size(), &ov) == 1.0f && !ov);

        // Flat 2D menu/pause quad (zero spread) must never override a hook-reported clear or infer from NaN.
        std::vector<float> flat_quad(4096, 0.99f);
        CHECK(reconcile_clear_depth(0.0f, flat_quad.data(), flat_quad.size(), &ov) == 0.0f && !ov);
        CHECK(std::isnan(reconcile_clear_depth(std::numeric_limits<float>::quiet_NaN(), flat_quad.data(), flat_quad.size(), &ov)) && !ov);
    }
    std::printf("[PASS] C++20 log16 Forward-Z/Reversed-Z round-trip (max_rel_err=%.6f)\n", max_rel);
}

void test_qc_and_segmentation() {
    std::vector<float> flat(640 * 480, 0.0f);
    CHECK(!convert_depth_f32_to_log16_and_qc(flat.data(), 640, 480, 0.0f, true, nullptr).passed);

    std::vector<float> menu(640 * 480, 0.5f);
    for (size_t i = 0; i < 640 * 100; ++i) menu[i] = 0.2f;
    CHECK(!convert_depth_f32_to_log16_and_qc(menu.data(), 640, 480, 0.0f, true, nullptr).passed);

    std::vector<float> rich(640 * 480);
    for (int y = 0; y < 480; ++y) {
        for (int x = 0; x < 640; ++x) {
            const float yn = static_cast<float>(y) / 480.0f;
            rich[static_cast<size_t>(y) * 640 + x] = 0.005f + 0.4f * yn * yn + 0.05f * std::sin(static_cast<float>(x) / 30.0f);
        }
    }
    CHECK(convert_depth_f32_to_log16_and_qc(rich.data(), 640, 480, 0.0f, true, nullptr).passed);

    // High invalid_frac (>50%, e.g. misfired clear_snap masking 95% of world) must FAIL all 3 QC paths,
    // while realistic FPS viewmodel masking (~20% invalid) must PASS.
    {
        std::vector<float> mostly_inv = rich;
        for (size_t i = 0; i < (640 * 480 * 95) / 100; ++i) mostly_inv[i] = -mostly_inv[i];
        const auto q_bad = convert_depth_f32_to_log16_and_qc(mostly_inv.data(), 640, 480, 0.0f, true, nullptr);
        CHECK(!q_bad.passed && std::string(q_bad.reason) == "invalid_frac>0.50");

        std::vector<uint8_t> shuf2(640 * 480 * 2);
        convert_f32_to_shuf2_log16(mostly_inv.data(), 640, 480, 0.0f, true, shuf2.data(), shuf2.data() + 640 * 480);
        const auto q_bad2 = qc_and_disp_from_shuf2_log16(shuf2.data(), 640, 480);
        CHECK(!q_bad2.passed && std::string(q_bad2.reason) == "invalid_frac>0.50");

        std::vector<float> viewmodel = rich;
        for (size_t i = 0; i < (640 * 480 * 20) / 100; ++i) viewmodel[i] = -viewmodel[i];
        CHECK(convert_depth_f32_to_log16_and_qc(viewmodel.data(), 640, 480, 0.0f, true, nullptr).passed);
        convert_f32_to_shuf2_log16(viewmodel.data(), 640, 480, 0.0f, true, shuf2.data(), shuf2.data() + 640 * 480);
        CHECK(qc_and_disp_from_shuf2_log16(shuf2.data(), 640, 480).passed);
    }

    // Whole-frame clipped/flat RGB luma QC
    std::vector<uint8_t> black(640 * 480, 1);
    for (int i = 0; i < 640 * 4; ++i) black[i] = 220; // <1% bright HUD on pitch-black fade
    CHECK(!check_luma_qc(black.data(), 640, 480));
    std::vector<uint8_t> white(640 * 480, 254);
    CHECK(!check_luma_qc(white.data(), 640, 480));
    std::vector<uint8_t> flat_gray(640 * 480, 128);
    CHECK(!check_luma_qc(flat_gray.data(), 640, 480));
    std::vector<uint8_t> normal(640 * 480);
    for (int y = 0; y < 480; ++y) for (int x = 0; x < 640; ++x) normal[y * 640 + x] = static_cast<uint8_t>((x + y) & 255);
    CHECK(check_luma_qc(normal.data(), 640, 480));
    // Dark night scene (visible low-luma geometry, NOT clipped black) must pass
    std::vector<uint8_t> dark_night(640 * 480);
    for (int y = 0; y < 480; ++y) for (int x = 0; x < 640; ++x) dark_night[y * 640 + x] = static_cast<uint8_t>(6 + (x % 24));
    CHECK(check_luma_qc(dark_night.data(), 640, 480));

    std::vector<FrameRowMeta> rows(10);
    for (auto& r : rows) r.delta_ms = 18.0;
    rows[4].delta_ms = 80.0;
    rows[8].dropped_since_prev = 1;
    std::vector<bool> valid(10, true);
    valid[2] = false;
    const auto runs = segment_continuous_runs(rows, valid, 55.0);
    CHECK(runs.size() == 4);
    CHECK((runs[0] == std::vector<size_t>{0, 1}));
    CHECK((runs[1] == std::vector<size_t>{3}));
    CHECK((runs[2] == std::vector<size_t>{4, 5, 6, 7}));
    CHECK((runs[3] == std::vector<size_t>{8, 9}));
    std::puts("[PASS] C++20 QC filter & continuous-run segmentation");
}

double run_synthetic_fov(double true_fov_y, Vec3d rot_deg, Vec3d trans, double finite_far, uint32_t seed) {
    std::mt19937 rng(seed);
    std::uniform_real_distribution<double> u_z(2.0, 40.0), u_u(192.0, 1728.0), u_v(108.0, 918.0), u_out(-1.5, 1.5);
    std::normal_distribution<double> noise(0.0, 0.15);

    const int w = 1920, h = 1080;
    const double cx = 0.5 * w, cy = 0.5 * h;
    const double f_true = 0.5 * h / std::tan(true_fov_y * kPi / 360.0);
    const double near = 0.1;
    const Mat3d R = detail::rodrigues({rot_deg.x * kPi / 180.0, rot_deg.y * kPi / 180.0, rot_deg.z * kPi / 180.0});

    constexpr int N = 400;
    std::vector<Vec2d> pts0(N), pts1(N);
    std::vector<double> d0(N), d1(N);
    for (int i = 0; i < N; ++i) {
        const double z0 = u_z(rng), u0 = u_u(rng), v0 = u_v(rng);
        const Vec3d P0{(u0 - cx) * (z0 / f_true), (v0 - cy) * (z0 / f_true), z0};
        Vec3d P1 = detail::mat3_mul(R, P0);
        P1.x += trans.x; P1.y += trans.y; P1.z += trans.z;
        if (i < N / 4) { // 25% moving outlier objects
            P1.x += u_out(rng); P1.y += u_out(rng); P1.z += u_out(rng);
        }
        pts0[i] = {u0, v0};
        pts1[i] = {cx + f_true * (P1.x / P1.z) + noise(rng), cy + f_true * (P1.y / P1.z) + noise(rng)};
        if (finite_far <= 0.0) {
            d0[i] = near / P0.z;
            d1[i] = near / P1.z;
        } else {
            const double a = (near * finite_far) / (finite_far - near);
            const double b = near / (finite_far - near);
            d0[i] = a / P0.z - b;
            d1[i] = a / P1.z - b;
        }
    }

    const auto est = solve_fov_from_correspondences(pts0, pts1, d0, d1, w, h, true, seed);
    CHECK(est.has_fov && est.confidence > 0.5);
    CHECK(std::fabs(est.fov_y_deg - true_fov_y) < 0.6);
    return est.fov_y_deg;
}

void test_fov_solver() {
    const double f1 = run_synthetic_fov(70.0, {1.5, 4.0, -0.4}, {0.35, -0.05, 0.2}, 0.0, 1);
    const double f2 = run_synthetic_fov(95.0, {-1.2, 5.5, 0.3}, {0.0, 0.0, 0.0}, 200.0, 2);
    const double f3 = run_synthetic_fov(42.0, {0.8, -3.5, 0.0}, {-0.15, 0.02, 0.4}, 500.0, 3);
    std::printf("[PASS] C++20 synthetic FOV solver: 70->%.2f deg, pure-rot 95->%.2f deg, ADS 42->%.2f deg\n", f1, f2, f3);
}

void test_tar_writer() {
    const auto tmp = std::filesystem::temp_directory_path() / "test_drd_packer.tar";
    const auto tmp_staging = std::filesystem::path(tmp.string() + ".tmp");
    std::error_code ec;
    std::filesystem::remove(tmp, ec);
    std::filesystem::remove(tmp_staging, ec);
    {
        TarWriter tw;
        CHECK(tw.open(tmp.string()));
        CHECK(!tw.add_file(std::string(100, 'a'), "x", 1)); // >=100 char name rejected
        const std::string payload = "hello webdataset";
        CHECK(tw.add_file("sample_0000.txt", payload.data(), payload.size()));
        // Hold .tmp open without FILE_SHARE_DELETE for 150ms (simulates Windows Defender scan lock on close)
        HANDLE lock_h = CreateFileW(tmp_staging.wstring().c_str(), GENERIC_READ,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        CHECK(lock_h != INVALID_HANDLE_VALUE);
        std::thread releaser([lock_h] {
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            CloseHandle(lock_h);
        });
        CHECK(tw.close());
        releaser.join();
    }
    const auto sz = std::filesystem::file_size(tmp);
    CHECK(sz == 512 + 512 + 1024);
    std::filesystem::remove(tmp, ec);

    // Verify abort() cleans up .tmp without publishing final .tar
    {
        TarWriter tw;
        CHECK(tw.open(tmp.string()));
        CHECK(tw.add_file("partial.txt", "abc", 3));
        tw.abort();
    }
    CHECK(!std::filesystem::exists(tmp) && !std::filesystem::exists(tmp_staging));
    std::puts("[PASS] C++20 POSIX ustar TarWriter (retry-on-lock & abort)");
}

void test_adversarial_fuzz_invariants() {
    // 1. Short finite far plane (60m with objects at 40m -> true b = 0.00167 > d_min) regression
    const double f_short = run_synthetic_fov(73.6, {1.2, 3.8, -0.2}, {0.3, -0.1, 0.25}, 60.0, 136);
    CHECK(std::fabs(f_short - 73.6) < 0.8);

    // 2. Degenerate motions must NOT produce false high confidence:
    //    (a) pure Z-roll (FOV physically unobservable), (b) mid-pair ADS zoom (70->50 deg), (c) NaN/Inf tracks
    {
        std::mt19937 rng(777);
        std::uniform_real_distribution<double> u_z(2.0, 35.0), u_u(150.0, 1770.0), u_v(100.0, 930.0);
        const int w = 1920, h = 1080;
        const double cx = 0.5 * w, cy = 0.5 * h;
        const double f70 = 0.5 * h / std::tan(70.0 * kPi / 360.0);
        const double f50 = 0.5 * h / std::tan(50.0 * kPi / 360.0);

        auto make_pair = [&](Vec3d rot_deg, double f_next) {
            const Mat3d R = detail::rodrigues({rot_deg.x * kPi / 180.0, rot_deg.y * kPi / 180.0, rot_deg.z * kPi / 180.0});
            std::vector<Vec2d> p0(300), p1(300);
            std::vector<double> d0(300), d1(300);
            for (int i = 0; i < 300; ++i) {
                const double z0 = u_z(rng), u0 = u_u(rng), v0 = u_v(rng);
                const Vec3d P0{(u0 - cx) * (z0 / f70), (v0 - cy) * (z0 / f70), z0};
                const Vec3d P1 = detail::mat3_mul(R, P0);
                p0[i] = {u0, v0};
                p1[i] = {cx + f_next * (P1.x / P1.z), cy + f_next * (P1.y / P1.z)};
                d0[i] = 0.1 / P0.z;
                d1[i] = 0.1 / P1.z;
            }
            return solve_fov_from_correspondences(p0, p1, d0, d1, w, h, true, 77);
        };

        const auto e_roll = make_pair({0.0, 0.0, 5.0}, f70);
        CHECK(e_roll.confidence < 0.35);

        const auto e_zoom = make_pair({0.5, 2.0, 0.0}, f50);
        CHECK(e_zoom.confidence < 0.35);

        // NaN/Inf/zero/huge coordinates must never crash or output non-finite values
        std::vector<Vec2d> bad_p(60, {std::numeric_limits<double>::quiet_NaN(), 1e9});
        std::vector<double> bad_d(60, -1.0);
        const auto e_nan = solve_fov_from_correspondences(bad_p, bad_p, bad_d, bad_d, w, h);
        CHECK(!e_nan.has_fov && e_nan.confidence == 0.0 && std::isfinite(e_nan.reproj_rmse_px));
    }

    // 3. Abrupt ADS step preservation in smooth_segment_fov (70 -> 45 deg + static gap + outlier)
    {
        std::vector<PairFovEstimate> seq(24);
        for (int i = 0; i < 24; ++i) {
            seq[i].has_fov = true;
            seq[i].fov_y_deg = (i < 12) ? 70.0 : 45.0;
            seq[i].confidence = 0.8;
        }
        seq[5].has_fov = false; seq[5].confidence = 0.0;
        seq[18].fov_y_deg = 110.0; seq[18].confidence = 0.2;
        std::vector<double> fovs, confs;
        std::vector<bool> has_f;
        smooth_segment_fov(seq, fovs, has_f, confs);
        CHECK(has_f[5] && std::fabs(fovs[5] - 70.0) < 0.5);
        CHECK(has_f[11] && std::fabs(fovs[11] - 70.0) < 0.5);
        CHECK(has_f[12] && std::fabs(fovs[12] - 45.0) < 0.5);
        CHECK(has_f[18] && std::fabs(fovs[18] - 45.0) < 0.5);

        // 3b. Low-confidence outlier leak & uncorroborated extrapolation regression:
        // (a) Single noisy low-conf pair (e.g. conf=0.057, 101.3 deg) must NOT leak to any frame.
        {
            std::vector<PairFovEstimate> noisy(16);
            noisy[4].has_fov = true; noisy[4].fov_y_deg = 101.3; noisy[4].confidence = 0.057;
            smooth_segment_fov(noisy, fovs, has_f, confs);
            for (size_t i = 0; i < noisy.size(); ++i) CHECK(!has_f[i] && confs[i] == 0.0);
        }
        // (b) Single uncorroborated moderate-conf outlier (conf=0.25) must NOT leak to any frame.
        {
            std::vector<PairFovEstimate> spike(16);
            spike[6].has_fov = true; spike[6].fov_y_deg = 101.3; spike[6].confidence = 0.25;
            smooth_segment_fov(spike, fovs, has_f, confs);
            for (size_t i = 0; i < spike.size(); ++i) CHECK(!has_f[i] && confs[i] == 0.0);
        }
        // (c) Single high-conf isolated solve (conf=0.70) is kept ONLY on itself, never extrapolated to unsolved neighbors.
        {
            std::vector<PairFovEstimate> iso(16);
            iso[6].has_fov = true; iso[6].fov_y_deg = 60.0; iso[6].confidence = 0.70;
            smooth_segment_fov(iso, fovs, has_f, confs);
            for (size_t i = 0; i < iso.size(); ++i) {
                if (i == 6) CHECK(has_f[i] && std::fabs(fovs[i] - 60.0) < 1e-6 && std::fabs(confs[i] - 0.70) < 1e-6);
                else CHECK(!has_f[i] && confs[i] == 0.0);
            }
        }
        // (d) Two strongly disagreeing neighbors (50 deg vs 95 deg) must NOT extrapolate to unsolved frames.
        {
            std::vector<PairFovEstimate> split(16);
            split[5].has_fov = true; split[5].fov_y_deg = 50.0; split[5].confidence = 0.40;
            split[7].has_fov = true; split[7].fov_y_deg = 95.0; split[7].confidence = 0.40;
            smooth_segment_fov(split, fovs, has_f, confs);
            CHECK(!has_f[4] && !has_f[6] && !has_f[8]);
        }
        // (e) Two agreeing pairs (50.2 deg & 50.8 deg, conf=0.30) DO corroborate and interpolate adjacent unsolved frames.
        {
            std::vector<PairFovEstimate> agree(16);
            agree[5].has_fov = true; agree[5].fov_y_deg = 50.2; agree[5].confidence = 0.30;
            agree[7].has_fov = true; agree[7].fov_y_deg = 50.8; agree[7].confidence = 0.30;
            smooth_segment_fov(agree, fovs, has_f, confs);
            CHECK(has_f[5] && has_f[6] && has_f[7]);
            CHECK(std::fabs(fovs[6] - 50.2) < 1.0 && confs[6] >= 0.14);
        }
    }

    // 4. Random bit-pattern float fuzz on convert_depth_f32_to_log16_and_qc
    {
        std::mt19937 rng(999);
        std::vector<float> raw(128 * 128), disp(128 * 128);
        std::vector<uint16_t> u16(128 * 128);
        for (size_t i = 0; i < raw.size(); ++i) {
            const uint32_t bits = rng();
            std::memcpy(&raw[i], &bits, 4);
        }
        const auto qc = convert_depth_f32_to_log16_and_qc(raw.data(), 128, 128, 0.0f, true, u16.data(), disp.data());
        CHECK(std::isfinite(qc.sky_frac) && qc.sky_frac >= 0.0f && qc.sky_frac <= 1.0f);
        CHECK(std::isfinite(qc.depth_std) && qc.depth_std >= 0.0f);
        for (float d : disp) CHECK(std::isfinite(d) && d >= 0.0f);
    }

    // 5. Null/zero-dim convert, NaN/negative segment breaks, TarWriter bad inputs, smooth_segment_fov NaN/Inf
    {
        CHECK(!convert_depth_f32_to_log16_and_qc(nullptr, 64, 64, 0.0f, true, nullptr, nullptr).passed);
        std::vector<FrameRowMeta> rows(4);
        for (auto& r : rows) r.delta_ms = 16.0;
        rows[2].delta_ms = std::numeric_limits<double>::quiet_NaN();
        rows[3].delta_ms = -10.0;
        CHECK(segment_continuous_runs(rows, std::vector<bool>(4, true), 60.0).size() == 3);

        TarWriter tw;
        const auto tp = std::filesystem::temp_directory_path() / "test_tar_bad.tar";
        CHECK(tw.open(tp.string()));
        CHECK(!tw.add_file("", "x", 1));
        CHECK(!tw.add_file("null.bin", nullptr, 8));
        CHECK(!tw.add_file("huge.bin", "x", 0x200000000ULL));
        CHECK(tw.close());
        std::error_code ec;
        std::filesystem::remove(tp, ec);

        const auto bad_img = solve_pair_fov(nullptr, nullptr, nullptr, nullptr, 0, 0, 4);
        CHECK(!bad_img.has_fov && bad_img.confidence == 0.0);

        std::vector<PairFovEstimate> nasty(4);
        nasty[0].has_fov = true; nasty[0].fov_y_deg = std::numeric_limits<double>::quiet_NaN(); nasty[0].confidence = 0.9;
        nasty[1].has_fov = true; nasty[1].fov_y_deg = 70.0; nasty[1].confidence = std::numeric_limits<double>::infinity();
        nasty[2].has_fov = true; nasty[2].fov_y_deg = 72.0; nasty[2].confidence = 0.8;
        std::vector<double> fovs, confs;
        std::vector<bool> has_f;
        smooth_segment_fov(nasty, fovs, has_f, confs);
        for (size_t i = 0; i < 4; ++i) {
            CHECK(std::isfinite(confs[i]) && confs[i] >= 0.0 && confs[i] <= 1.0);
            if (has_f[i]) CHECK(std::isfinite(fovs[i]));
        }
    }

    // 6. Fused AVX2 convert_shuf4_to_shuf2_log16_and_qc parity vs scalar (both Reversed-Z and Forward-Z)
    {
        constexpr uint32_t W = 80, H = 64;
        constexpr size_t N = W * H;
        std::vector<float> raw(N);
        for (size_t i = 0; i < N; ++i) {
            if (i % 41 == 0) raw[i] = 0.0f;
            else if (i % 53 == 0) raw[i] = 1.0f;
            else if (i % 67 == 0) raw[i] = -0.25f;
            else if (i % 97 == 0) raw[i] = std::numeric_limits<float>::quiet_NaN();
            else raw[i] = 0.0005f + 0.99f * (static_cast<float>(i % 500) / 500.0f);
        }
        std::vector<uint8_t> shuf4(N * 4);
        for (size_t i = 0; i < N; ++i) {
            uint32_t b = 0; std::memcpy(&b, &raw[i], 4);
            shuf4[i] = static_cast<uint8_t>(b & 0xFFu);
            shuf4[N + i] = static_cast<uint8_t>((b >> 8) & 0xFFu);
            shuf4[2 * N + i] = static_cast<uint8_t>((b >> 16) & 0xFFu);
            shuf4[3 * N + i] = static_cast<uint8_t>((b >> 24) & 0xFFu);
        }
        for (float cd : {0.0f, 1.0f}) {
            std::vector<uint16_t> u_scalar(N);
            std::vector<float> d_scalar(N);
            const auto qc_s = convert_depth_f32_to_log16_and_qc(raw.data(), W, H, cd, true, u_scalar.data(), d_scalar.data());
            std::vector<uint8_t> u_lo(N), u_hi(N);
            std::vector<float> d_half((W / 2) * (H / 2));
            const auto qc_v = convert_shuf4_to_shuf2_log16_and_qc(shuf4.data(), W, H, cd, true, u_lo.data(), u_hi.data(), d_half.data());
            CHECK(qc_s.passed == qc_v.passed);
            CHECK(std::fabs(qc_s.sky_frac - qc_v.sky_frac) < 1e-5f);
            CHECK(std::fabs(qc_s.invalid_frac - qc_v.invalid_frac) < 1e-5f);
            for (size_t i = 0; i < N; ++i) {
                const uint16_t qv = static_cast<uint16_t>(u_lo[i]) | (static_cast<uint16_t>(u_hi[i]) << 8);
                if (u_scalar[i] == kLog16Sky || u_scalar[i] == kLog16Invalid) {
                    CHECK(qv == u_scalar[i]);
                } else {
                    CHECK(std::abs(static_cast<int>(qv) - static_cast<int>(u_scalar[i])) <= 1);
                }
            }
            for (uint32_t y = 0; y < H / 2; ++y) {
                for (uint32_t x = 0; x < W / 2; ++x) {
                    CHECK(std::fabs(d_half[y * (W / 2) + x] - d_scalar[(y * 2) * W + (x * 2)]) < 1e-6f);
                }
            }
        }
        CHECK(!convert_shuf4_to_shuf2_log16_and_qc(nullptr, 64, 64, 0.0f, true, nullptr, nullptr).passed);
    }
    std::puts("[PASS] C++20 adversarial fuzz invariants");
}

void test_packer_cli_hardening() {
    // Run drd_packer.exe (if built beside this test) against OOM-bomb, overflow, negative-dim, and key-in-string clips.
    wchar_t exe_buf[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe_buf, MAX_PATH);
    const auto packer_exe = std::filesystem::path(exe_buf).parent_path() / L"drd_packer.exe";
    if (!std::filesystem::is_regular_file(packer_exe)) return;

    const auto root = std::filesystem::temp_directory_path() /
        ("test_drdp_harden_" + std::to_string(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(root, ec);

    auto run_inspect = [&](const char* name, const std::string& meta, const std::vector<uint8_t>& drd_bytes) -> DWORD {
        const auto d = root / name;
        std::filesystem::create_directories(d, ec);
        { std::ofstream o(d / "clip_meta.json", std::ios::binary); o.write(meta.data(), static_cast<std::streamsize>(meta.size())); }
        const std::string jl = R"({"seq":0,"capture_frame_idx":0,"qpc":1000,"qpc_freq":10000000,"delta_ms":0.0,"dropped_since_prev":0,"flags":0,"sky_frac":0.0,"post_clear_frac":0.0})";
        { std::ofstream o(d / "frames.jsonl", std::ios::binary); o.write(jl.data(), static_cast<std::streamsize>(jl.size())); }
        { std::ofstream o(d / "t_depth.drd", std::ios::binary); o.write(reinterpret_cast<const char*>(drd_bytes.data()), static_cast<std::streamsize>(drd_bytes.size())); }
        { std::ofstream o(d / "t_color.mkv", std::ios::binary); o.write("dummy", 5); }
        std::wstring cmd = L"\"" + packer_exe.wstring() + L"\" inspect \"" + d.wstring() + L"\"";
        STARTUPINFOW si{sizeof(si)};
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi{};
        CHECK(CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi));
        CloseHandle(pi.hThread);
        CHECK(WaitForSingleObject(pi.hProcess, 8000) == WAIT_OBJECT_0);
        DWORD code = 999;
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hProcess);
        return code;
    };

    auto make_hdr = [](uint32_t w, uint32_t h) {
        struct { char m[4]; uint32_t v, w, h, pf, c, fc, r; } hd{{'D','R','D','1'}, 1, w, h, 1, 1, 1, 0};
        std::vector<uint8_t> b(sizeof(hd)); std::memcpy(b.data(), &hd, sizeof(hd));
        return b;
    };
    auto add_fh = [](std::vector<uint8_t>& b, uint32_t cb, uint32_t ub) {
        struct { uint64_t i; int64_t q; uint32_t cb, ub; } fh{0, 1000, cb, ub};
        const size_t p = b.size(); b.resize(p + sizeof(fh) + 16, 0xAB); std::memcpy(b.data() + p, &fh, sizeof(fh));
    };

    const std::string good_meta = R"({"game_exe":"a.exe","backend":"DX11","swap_width":64,"swap_height":64,"target_fps":30,"observed_clear_depth":0.0})";
    { auto b = make_hdr(65536, 65536); add_fh(b, 16, 0); const DWORD rc = run_inspect("ovf", good_meta, b); CHECK(rc == 1); }
    { auto b = make_hdr(64, 64); add_fh(b, 0x7FFFFFFFu, 64 * 64 * 4); const DWORD rc = run_inspect("oom", good_meta, b); CHECK(rc == 1); }
    { auto b = make_hdr(64, 64); add_fh(b, 16, 64 * 64 * 4); const DWORD rc = run_inspect("neg", R"({"game_exe":"a","swap_width":-1,"swap_height":-1})", b); CHECK(rc == 1); }
    { auto b = make_hdr(128, 128); add_fh(b, 16, 128 * 128 * 4); const DWORD rc = run_inspect("mis", good_meta, b); CHECK(rc == 1); }

    std::filesystem::remove_all(root, ec);
    std::puts("[PASS] C++20 drd_packer CLI hardening");
}

void test_live_log16_drd_roundtrip() {
    constexpr uint32_t W = 128, H = 96;
    constexpr size_t N = W * H;
    for (float clear_d : {0.0f, 1.0f}) {
        std::vector<float> f32(N);
        for (uint32_t y = 0; y < H; ++y) {
            for (uint32_t x = 0; x < W; ++x) {
                const size_t i = static_cast<size_t>(y) * W + x;
                if (y < 4) { f32[i] = clear_d; continue; }
                if (y == 4 && x < 10) { f32[i] = -0.25f; continue; }
                if (y == 4 && x == 10) { f32[i] = std::numeric_limits<float>::quiet_NaN(); continue; }
                const float disp = 0.002f + 0.5f * (static_cast<float>(y) / H) + 0.05f * std::sin(static_cast<float>(x) * 0.1f);
                f32[i] = (clear_d < 0.5f) ? disp : (1.0f - disp);
            }
        }
        // Reference path: DRD1 shuf4 -> convert_shuf4_to_shuf2_log16_and_qc
        std::vector<uint8_t> shuf4(N * 4), ref_lo(N), ref_hi(N);
        std::vector<float> ref_half((W / 2) * (H / 2));
        dr::byte_shuffle_4(reinterpret_cast<const uint8_t*>(f32.data()), shuf4.data(), N);
        const auto ref_qc = convert_shuf4_to_shuf2_log16_and_qc(
            shuf4.data(), W, H, clear_d, true, ref_lo.data(), ref_hi.data(), ref_half.data());

        // Live log16 path: convert_f32_to_shuf2_log16 -> qc_and_disp_from_shuf2_log16
        std::vector<uint8_t> live_shuf2(N * 2);
        convert_f32_to_shuf2_log16(f32.data(), W, H, clear_d, true, live_shuf2.data(), live_shuf2.data() + N);
        CHECK(std::memcmp(live_shuf2.data(), ref_lo.data(), N) == 0);
        CHECK(std::memcmp(live_shuf2.data() + N, ref_hi.data(), N) == 0);

        std::vector<float> live_half((W / 2) * (H / 2));
        const auto live_qc = qc_and_disp_from_shuf2_log16(live_shuf2.data(), W, H, live_half.data());
        CHECK(live_qc.passed == ref_qc.passed && live_qc.passed);
        CHECK(live_qc.unique_12bit_bins == ref_qc.unique_12bit_bins);
        CHECK(std::fabs(live_qc.sky_frac - ref_qc.sky_frac) < 1e-5f);
        CHECK(std::fabs(live_qc.invalid_frac - ref_qc.invalid_frac) < 1e-5f);
        double max_disp_rel = 0.0;
        for (size_t k = 0; k < ref_half.size(); ++k) {
            if (ref_half[k] > 1e-4f) {
                max_disp_rel = std::max(max_disp_rel, std::fabs(static_cast<double>(live_half[k]) - ref_half[k]) / ref_half[k]);
            }
        }
        CHECK(max_disp_rel < 3e-4);

        // End-to-end ZstdDepthWriter -> drd_packer inspect round-trip
        const auto root = std::filesystem::temp_directory_path() /
            ("test_drd_log16_" + std::to_string(GetCurrentProcessId()) + "_" + (clear_d < 0.5f ? "rev" : "fwd"));
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
        std::filesystem::create_directories(root, ec);
        dr::ZstdDepthWriter writer;
        CHECK(writer.open((root / "t_depth.drd").wstring(), W, H, 1, clear_d));
        CHECK(writer.is_log16());
        auto owned_f32 = std::make_shared<std::vector<float>>(f32);
        CHECK(writer.write_frame(reinterpret_cast<const uint8_t*>(owned_f32->data()), static_cast<uint32_t>(N * 4), 0, 1000, owned_f32));
        CHECK(writer.close());
        CHECK(owned_f32.use_count() == 1);
        CHECK(writer.frames_written() == 1 && writer.total_compressed_bytes() > 0);

        wchar_t exe_buf[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exe_buf, MAX_PATH);
        const auto packer_exe = std::filesystem::path(exe_buf).parent_path() / L"drd_packer.exe";
        if (std::filesystem::is_regular_file(packer_exe)) {
            const std::string meta = std::string(R"({"game_exe":"a.exe","backend":"DX11","swap_width":128,"swap_height":96,"target_fps":30,"observed_clear_depth":)") +
                (clear_d < 0.5f ? "0.0}" : "1.0}");
            { std::ofstream o(root / "clip_meta.json", std::ios::binary); o.write(meta.data(), static_cast<std::streamsize>(meta.size())); }
            const std::string jl = R"({"seq":0,"capture_frame_idx":0,"qpc":1000,"qpc_freq":10000000,"delta_ms":0.0,"dropped_since_prev":0,"flags":0,"sky_frac":0.0,"post_clear_frac":0.0})";
            { std::ofstream o(root / "frames.jsonl", std::ios::binary); o.write(jl.data(), static_cast<std::streamsize>(jl.size())); }
            { std::ofstream o(root / "t_color.mkv", std::ios::binary); o.write("dummy", 5); }
            std::wstring cmd = L"\"" + packer_exe.wstring() + L"\" inspect \"" + root.wstring() + L"\" --fov-pairs 0";
            STARTUPINFOW si{sizeof(si)};
            si.dwFlags = STARTF_USESHOWWINDOW;
            si.wShowWindow = SW_HIDE;
            PROCESS_INFORMATION pi{};
            CHECK(CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi));
            CloseHandle(pi.hThread);
            CHECK(WaitForSingleObject(pi.hProcess, 8000) == WAIT_OBJECT_0);
            DWORD code = 999;
            GetExitCodeProcess(pi.hProcess, &code);
            CloseHandle(pi.hProcess);
            CHECK(code == 0);
        }
        std::filesystem::remove_all(root, ec);
    }
    std::puts("[PASS] C++20 live log16 DRD writer & drd_packer round-trip (0-LSB exact)");
}

void test_packer_e2e_stream_copy_and_stride() {
    wchar_t exe_buf[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe_buf, MAX_PATH);
    const auto bin_dir = std::filesystem::path(exe_buf).parent_path();
    const auto packer_exe = bin_dir / L"drd_packer.exe";
    const auto ffmpeg_exe = bin_dir / L"ffmpeg.exe";
    if (!std::filesystem::is_regular_file(packer_exe) || !std::filesystem::is_regular_file(ffmpeg_exe)) return;

    constexpr uint32_t W = 128, H = 96, NF = 16;
    const auto root = std::filesystem::temp_directory_path() /
        ("test_drdp_e2e_" + std::to_string(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    const auto clip_dir = root / "clip_e2e";
    std::filesystem::create_directories(clip_dir, ec);

    auto run_proc = [](std::wstring cmd) -> DWORD {
        STARTUPINFOW si{sizeof(si)};
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi{};
        CHECK(CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi));
        CloseHandle(pi.hThread);
        CHECK(WaitForSingleObject(pi.hProcess, 30000) == WAIT_OBJECT_0);
        DWORD code = 999;
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hProcess);
        return code;
    };

    // 1. Synthesize 16-frame -g 8 full-range BT.709 4:4:4 MKV + matching log16 DRD + metadata
    const auto raw_yuv = root / "in.yuv";
    {
        std::ofstream o(raw_yuv, std::ios::binary);
        std::vector<uint8_t> yuv(W * H * 3, 128);
        for (uint32_t f = 0; f < NF; ++f) {
            for (uint32_t y = 0; y < H; ++y)
                for (uint32_t x = 0; x < W; ++x)
                    yuv[static_cast<size_t>(y) * W + x] = static_cast<uint8_t>((x * 2 + y + f * 7) & 255);
            o.write(reinterpret_cast<const char*>(yuv.data()), static_cast<std::streamsize>(yuv.size()));
        }
    }
    const auto mkv_path = clip_dir / "e2e_color.mkv";
    CHECK(run_proc(L"\"" + ffmpeg_exe.wstring() +
                   L"\" -nostdin -y -hide_banner -loglevel error -f rawvideo -pixel_format yuv444p -video_size 128x96 "
                   L"-framerate 30 -colorspace bt709 -color_primaries bt709 -color_trc iec61966-2-1 -color_range pc -i \"" +
                   raw_yuv.wstring() + L"\" -c:v libx264 -preset ultrafast -crf 12 -pix_fmt yuv444p -bf 0 -g 8 "
                   L"-x264-params colorprim=bt709:transfer=iec61966-2-1:colormatrix=bt709:fullrange=on "
                   L"-colorspace bt709 -color_primaries bt709 -color_trc iec61966-2-1 -color_range pc \"" +
                   mkv_path.wstring() + L"\"") == 0);

    dr::ZstdDepthWriter writer;
    CHECK(writer.open((clip_dir / "e2e_depth.drd").wstring(), W, H, 1, 0.0f));
    std::vector<float> f32(W * H);
    for (uint32_t y = 0; y < H; ++y)
        for (uint32_t x = 0; x < W; ++x)
            f32[static_cast<size_t>(y) * W + x] = 0.005f + 0.4f * (static_cast<float>(y) / H) + 0.05f * std::sin(static_cast<float>(x) * 0.1f);
    for (uint32_t i = 0; i < NF; ++i) {
        auto frame_buf = std::make_shared<std::vector<float>>(f32);
        CHECK(writer.write_frame(reinterpret_cast<const uint8_t*>(frame_buf->data()), static_cast<uint32_t>(f32.size() * 4),
                                 i, static_cast<int64_t>(i) * 333333, frame_buf));
    }
    CHECK(writer.close());

    {
        std::ofstream o(clip_dir / "clip_meta.json", std::ios::binary);
        const std::string meta = R"({"game_exe":"e2e.exe","backend":"DX11","swap_width":128,"swap_height":96,"target_fps":30,"observed_clear_depth":0.0})";
        o.write(meta.data(), static_cast<std::streamsize>(meta.size()));
    }
    {
        std::ofstream o(clip_dir / "frames.jsonl", std::ios::binary);
        for (uint32_t i = 0; i < NF; ++i) {
            o << R"({"seq":)" << i << R"(,"capture_frame_idx":)" << i
              << R"(,"qpc":)" << (1000 + i * 333333)
              << R"(,"qpc_freq":10000000,"delta_ms":33.333,"dropped_since_prev":0,"flags":0,"sky_frac":0.0,"post_clear_frac":0.0})" << "\n";
        }
    }

    // 2. Pack with keyframe-aligned stride=8 (pipe:1 stream-copy path -> 2 micro-clips)
    const auto out_sc = root / "shards_sc";
    CHECK(run_proc(L"\"" + packer_exe.wstring() + L"\" pack \"" + clip_dir.wstring() +
                   L"\" --out \"" + out_sc.wstring() + L"\" --clip-len 8 --clip-stride 8 --fov-step 4") == 0);
    const auto tar_sc = out_sc / "e2e" / "shard_00000.tar";
    CHECK(std::filesystem::is_regular_file(tar_sc) && std::filesystem::file_size(tar_sc) > 4096);

    // 3. Pack with non-aligned stride=4 (must safely fall back to Yuv444p encode, never OOB-read HalfGray)
    const auto out_ov = root / "shards_ov";
    CHECK(run_proc(L"\"" + packer_exe.wstring() + L"\" pack \"" + clip_dir.wstring() +
                   L"\" --out \"" + out_ov.wstring() + L"\" --clip-len 8 --clip-stride 4 --fov-step 4 --software-encoder") == 0);
    const auto tar_ov = out_ov / "e2e" / "shard_00000.tar";
    CHECK(std::filesystem::is_regular_file(tar_ov) && std::filesystem::file_size(tar_ov) > 4096);

    std::filesystem::remove_all(root, ec);
    std::puts("[PASS] C++20 drd_packer E2E pipe:1 stream-copy & overlapping-stride fallback");
}

} // namespace

int main() {
    try {
        test_log16_and_forward_z();
        test_qc_and_segmentation();
        test_fov_solver();
        test_tar_writer();
        test_adversarial_fuzz_invariants();
        test_packer_cli_hardening();
        test_live_log16_drd_roundtrip();
        test_packer_e2e_stream_copy_and_stride();
        std::puts("All C++20 drd_packer self-checks PASSED.");
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FAILED: %s\n", e.what());
        return 1;
    }
}
