#include "packer/drd_log16.h"
#include "packer/fov_solver.h"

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
    {
        TarWriter tw;
        CHECK(tw.open(tmp.string()));
        CHECK(!tw.add_file(std::string(100, 'a'), "x", 1)); // >=100 char name rejected
        const std::string payload = "hello webdataset";
        CHECK(tw.add_file("sample_0000.txt", payload.data(), payload.size()));
        CHECK(tw.close());
    }
    const auto sz = std::filesystem::file_size(tmp);
    CHECK(sz == 512 + 512 + 1024);
    std::filesystem::remove(tmp);
    std::puts("[PASS] C++20 POSIX ustar TarWriter");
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

} // namespace

int main() {
    try {
        test_log16_and_forward_z();
        test_qc_and_segmentation();
        test_fov_solver();
        test_tar_writer();
        test_adversarial_fuzz_invariants();
        test_packer_cli_hardening();
        std::puts("All C++20 drd_packer self-checks PASSED.");
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FAILED: %s\n", e.what());
        return 1;
    }
}
