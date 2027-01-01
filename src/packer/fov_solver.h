#pragma once
// Self-contained C++20 deterministic multi-frame rigid-depth FOV solver.
// Zero external dependencies (no OpenCV, Eigen, or Ceres):
//   1. 4-level grayscale pyramid + Shi-Tomasi corners masked to valid interior 3D geometry
//   2. Forward-backward Pyramidal Lucas-Kanade (PyrLK) optical flow
//   3. Closed-form pairwise rigid-distance 1/f^2 initializer
//   4. Deterministic RANSAC Kabsch SE(3) registration (3x3 Jacobi SVD) rejecting dynamic actors
//   5. Huber-weighted Levenberg-Marquardt refinement over [rvec(3), t(3), log_f(1), b(1)]
//      with Gauss-Newton covariance uncertainty gating
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numeric>
#include <random>
#include <string>
#include <vector>

namespace dr::packer {

inline constexpr double kPi = 3.14159265358979323846;

struct Vec2d { double x = 0, y = 0; };
struct Vec3d { double x = 0, y = 0, z = 0; };
struct Mat3d { double m[3][3]{}; };

struct PairFovEstimate {
    bool has_fov = false;
    double fov_y_deg = 0.0;
    double confidence = 0.0;
    double focal_px = 0.0;
    double far_shift_b = 0.0;
    int inliers = 0;
    int total_tracks = 0;
    double reproj_rmse_px = 999.0;
    double median_flow_px = 0.0;
    std::string reason = "unsolved";
};

namespace detail {

inline Vec3d mat3_mul(const Mat3d& A, const Vec3d& v) {
    return {
        A.m[0][0] * v.x + A.m[0][1] * v.y + A.m[0][2] * v.z,
        A.m[1][0] * v.x + A.m[1][1] * v.y + A.m[1][2] * v.z,
        A.m[2][0] * v.x + A.m[2][1] * v.y + A.m[2][2] * v.z,
    };
}

inline Mat3d mat3_mul(const Mat3d& A, const Mat3d& B) {
    Mat3d C{};
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j)
            C.m[i][j] = A.m[i][0] * B.m[0][j] + A.m[i][1] * B.m[1][j] + A.m[i][2] * B.m[2][j];
    return C;
}

inline Mat3d mat3_transpose(const Mat3d& A) {
    Mat3d T{};
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j)
            T.m[i][j] = A.m[j][i];
    return T;
}

inline double mat3_det(const Mat3d& A) {
    return A.m[0][0] * (A.m[1][1] * A.m[2][2] - A.m[1][2] * A.m[2][1])
         - A.m[0][1] * (A.m[1][0] * A.m[2][2] - A.m[1][2] * A.m[2][0])
         + A.m[0][2] * (A.m[1][0] * A.m[2][1] - A.m[1][1] * A.m[2][0]);
}

inline Mat3d mat3_identity() {
    Mat3d I{};
    I.m[0][0] = I.m[1][1] = I.m[2][2] = 1.0;
    return I;
}

inline Mat3d rodrigues(const Vec3d& r) {
    const double th2 = r.x * r.x + r.y * r.y + r.z * r.z;
    if (th2 < 1e-24) {
        Mat3d R = mat3_identity();
        R.m[0][1] = -r.z; R.m[0][2] =  r.y;
        R.m[1][0] =  r.z; R.m[1][2] = -r.x;
        R.m[2][0] = -r.y; R.m[2][1] =  r.x;
        return R;
    }
    const double th = std::sqrt(th2);
    const double kx = r.x / th, ky = r.y / th, kz = r.z / th;
    const double c = std::cos(th), s = std::sin(th), v = 1.0 - c;
    Mat3d R{};
    R.m[0][0] = c + kx * kx * v;      R.m[0][1] = kx * ky * v - kz * s; R.m[0][2] = kx * kz * v + ky * s;
    R.m[1][0] = ky * kx * v + kz * s; R.m[1][1] = c + ky * ky * v;      R.m[1][2] = ky * kz * v - kx * s;
    R.m[2][0] = kz * kx * v - ky * s; R.m[2][1] = kz * ky * v + kx * s; R.m[2][2] = c + kz * kz * v;
    return R;
}

inline Vec3d inv_rodrigues(const Mat3d& R) {
    const double tr = R.m[0][0] + R.m[1][1] + R.m[2][2];
    const double cos_th = std::clamp(0.5 * (tr - 1.0), -1.0, 1.0);
    const double th = std::acos(cos_th);
    if (th < 1e-8) {
        return {0.5 * (R.m[2][1] - R.m[1][2]), 0.5 * (R.m[0][2] - R.m[2][0]), 0.5 * (R.m[1][0] - R.m[0][1])};
    }
    const double s = 2.0 * std::sin(th);
    if (std::fabs(s) < 1e-8) {
        // Near 180 deg fallback
        const double x = std::sqrt(std::max(0.0, 0.5 * (R.m[0][0] + 1.0)));
        const double y = std::sqrt(std::max(0.0, 0.5 * (R.m[1][1] + 1.0)));
        const double z = std::sqrt(std::max(0.0, 0.5 * (R.m[2][2] + 1.0)));
        return {th * x, th * (R.m[0][1] >= 0 ? y : -y), th * (R.m[0][2] >= 0 ? z : -z)};
    }
    const double k = th / s;
    return {k * (R.m[2][1] - R.m[1][2]), k * (R.m[0][2] - R.m[2][0]), k * (R.m[1][0] - R.m[0][1])};
}

// Symmetric 3x3 Jacobi eigendecomposition: A = V * diag(evals) * V^T
inline void jacobi_eig3(Mat3d A, Mat3d& V, double evals[3]) {
    V = mat3_identity();
    for (int iter = 0; iter < 50; ++iter) {
        int p = 0, q = 1;
        double max_off = std::fabs(A.m[0][1]);
        if (std::fabs(A.m[0][2]) > max_off) { max_off = std::fabs(A.m[0][2]); p = 0; q = 2; }
        if (std::fabs(A.m[1][2]) > max_off) { max_off = std::fabs(A.m[1][2]); p = 1; q = 2; }
        if (max_off < 1e-14) break;

        const double app = A.m[p][p], aqq = A.m[q][q], apq = A.m[p][q];
        const double tau = (aqq - app) / (2.0 * apq);
        const double t = (tau >= 0.0) ? (1.0 / (tau + std::sqrt(1.0 + tau * tau)))
                                      : (-1.0 / (-tau + std::sqrt(1.0 + tau * tau)));
        const double c = 1.0 / std::sqrt(1.0 + t * t);
        const double s = t * c;

        A.m[p][p] = app - t * apq;
        A.m[q][q] = aqq + t * apq;
        A.m[p][q] = A.m[q][p] = 0.0;
        const int r = 3 - p - q;
        const double arp = A.m[r][p], arq = A.m[r][q];
        A.m[r][p] = A.m[p][r] = c * arp - s * arq;
        A.m[r][q] = A.m[q][r] = s * arp + c * arq;

        for (int i = 0; i < 3; ++i) {
            const double vip = V.m[i][p], viq = V.m[i][q];
            V.m[i][p] = c * vip - s * viq;
            V.m[i][q] = s * vip + c * viq;
        }
    }
    evals[0] = A.m[0][0];
    evals[1] = A.m[1][1];
    evals[2] = A.m[2][2];
}

// Exact Kabsch rigid alignment Q ~ R * P + t for 4 points (or any subset via indices)
inline void kabsch_4(const Vec3d P[4], const Vec3d Q[4], Mat3d& R_out, Vec3d& t_out) {
    Vec3d pc{}, qc{};
    for (int i = 0; i < 4; ++i) {
        pc.x += P[i].x; pc.y += P[i].y; pc.z += P[i].z;
        qc.x += Q[i].x; qc.y += Q[i].y; qc.z += Q[i].z;
    }
    pc.x *= 0.25; pc.y *= 0.25; pc.z *= 0.25;
    qc.x *= 0.25; qc.y *= 0.25; qc.z *= 0.25;

    // Cross-covariance H = sum (P_i - pc) * (Q_i - qc)^T
    Mat3d H{};
    for (int i = 0; i < 4; ++i) {
        const double px = P[i].x - pc.x, py = P[i].y - pc.y, pz = P[i].z - pc.z;
        const double qx = Q[i].x - qc.x, qy = Q[i].y - qc.y, qz = Q[i].z - qc.z;
        H.m[0][0] += px * qx; H.m[0][1] += px * qy; H.m[0][2] += px * qz;
        H.m[1][0] += py * qx; H.m[1][1] += py * qy; H.m[1][2] += py * qz;
        H.m[2][0] += pz * qx; H.m[2][1] += pz * qy; H.m[2][2] += pz * qz;
    }

    // Solve closest rotation via polar decomposition: H = U S V^T -> R = V U^T.
    // Compute V from H^T H = V S^2 V^T, then U = H V S^{-1}.
    const Mat3d HtH = mat3_mul(mat3_transpose(H), H);
    Mat3d V{};
    double evals[3]{};
    jacobi_eig3(HtH, V, evals);

    // Sort eigenvalues descending so degenerate small singular value is column 2
    int ord[3] = {0, 1, 2};
    if (evals[ord[0]] < evals[ord[1]]) std::swap(ord[0], ord[1]);
    if (evals[ord[1]] < evals[ord[2]]) std::swap(ord[1], ord[2]);
    if (evals[ord[0]] < evals[ord[1]]) std::swap(ord[0], ord[1]);

    Mat3d Vs{};
    double sig[3]{};
    for (int k = 0; k < 3; ++k) {
        sig[k] = std::sqrt(std::max(evals[ord[k]], 0.0));
        for (int i = 0; i < 3; ++i) Vs.m[i][k] = V.m[i][ord[k]];
    }
    if (mat3_det(Vs) < 0.0) {
        for (int i = 0; i < 3; ++i) Vs.m[i][2] = -Vs.m[i][2];
    }

    // U columns u_k = (H * v_k) / sig_k for k = 0, 1; u_2 = u_0 x u_1 (guarantees det(U)=+1, det(R)=+1)
    Mat3d HV = mat3_mul(H, Vs);
    if (sig[0] < 1e-12 || sig[1] < 1e-12) {
        R_out = mat3_identity();
        t_out = {qc.x - pc.x, qc.y - pc.y, qc.z - pc.z};
        return;
    }
    Vec3d u0{HV.m[0][0] / sig[0], HV.m[1][0] / sig[0], HV.m[2][0] / sig[0]};
    const double n0 = std::sqrt(u0.x * u0.x + u0.y * u0.y + u0.z * u0.z);
    if (n0 > 1e-12) { u0.x /= n0; u0.y /= n0; u0.z /= n0; }
    Vec3d u1{HV.m[0][1] / sig[1], HV.m[1][1] / sig[1], HV.m[2][1] / sig[1]};
    const double dot01 = u0.x * u1.x + u0.y * u1.y + u0.z * u1.z;
    u1.x -= dot01 * u0.x; u1.y -= dot01 * u0.y; u1.z -= dot01 * u0.z;
    const double n1 = std::sqrt(u1.x * u1.x + u1.y * u1.y + u1.z * u1.z);
    if (n1 < 1e-12) {
        R_out = mat3_identity();
        t_out = {qc.x - pc.x, qc.y - pc.y, qc.z - pc.z};
        return;
    }
    u1.x /= n1; u1.y /= n1; u1.z /= n1;
    Vec3d u2{u0.y * u1.z - u0.z * u1.y, u0.z * u1.x - u0.x * u1.z, u0.x * u1.y - u0.y * u1.x};

    // Match sign of u2 to H*v2 only if det(H) >= 0; since det(Vs)=+1 and det(U)=+1, det(R)=+1 always!
    // Wait: if det(H) < 0 (reflection), optimal proper rotation flips sign of smallest singular vector:
    // keeping det(U)=+1 with u2 = u0 x u1 already guarantees det(V * U^T) = +1, check trace sign of u2 . (H v2):
    const double d2 = u2.x * HV.m[0][2] + u2.y * HV.m[1][2] + u2.z * HV.m[2][2];
    if (d2 < 0.0 && sig[2] > 1e-12 && mat3_det(H) > 0.0) {
        u2.x = -u2.x; u2.y = -u2.y; u2.z = -u2.z;
    }

    Mat3d U{};
    U.m[0][0] = u0.x; U.m[0][1] = u1.x; U.m[0][2] = u2.x;
    U.m[1][0] = u0.y; U.m[1][1] = u1.y; U.m[1][2] = u2.y;
    U.m[2][0] = u0.z; U.m[2][1] = u1.z; U.m[2][2] = u2.z;
    R_out = mat3_mul(Vs, mat3_transpose(U));
    const Vec3d Rpc = mat3_mul(R_out, pc);
    t_out = {qc.x - Rpc.x, qc.y - Rpc.y, qc.z - Rpc.z};
}

// Solve dense N x N linear system A x = b (N <= 8) via Gaussian elimination with partial pivoting
inline bool solve_linear(int n, const double A_in[8][8], const double b_in[8], double x_out[8]) {
    double M[8][9]{};
    for (int i = 0; i < n; ++i) {
        for (int j = 0; j < n; ++j) M[i][j] = A_in[i][j];
        M[i][n] = b_in[i];
    }
    for (int col = 0; col < n; ++col) {
        int piv = col;
        double best = std::fabs(M[col][col]);
        for (int r = col + 1; r < n; ++r) {
            if (std::fabs(M[r][col]) > best) { best = std::fabs(M[r][col]); piv = r; }
        }
        if (best < 1e-15) return false;
        if (piv != col) {
            for (int j = col; j <= n; ++j) std::swap(M[col][j], M[piv][j]);
        }
        const double inv_diag = 1.0 / M[col][col];
        for (int r = col + 1; r < n; ++r) {
            const double f = M[r][col] * inv_diag;
            for (int j = col + 1; j <= n; ++j) M[r][j] -= f * M[col][j];
        }
    }
    for (int i = n - 1; i >= 0; --i) {
        double s = M[i][n];
        for (int j = i + 1; j < n; ++j) s -= M[i][j] * x_out[j];
        x_out[i] = s / M[i][i];
    }
    return true;
}

inline bool invert_matrix(int n, const double A_in[8][8], double inv_out[8][8]) {
    double M[8][16]{};
    for (int i = 0; i < n; ++i) {
        for (int j = 0; j < n; ++j) M[i][j] = A_in[i][j];
        M[i][n + i] = 1.0;
    }
    for (int col = 0; col < n; ++col) {
        int piv = col;
        double best = std::fabs(M[col][col]);
        for (int r = col + 1; r < n; ++r) {
            if (std::fabs(M[r][col]) > best) { best = std::fabs(M[r][col]); piv = r; }
        }
        if (best < 1e-15) return false;
        if (piv != col) {
            for (int j = 0; j < 2 * n; ++j) std::swap(M[col][j], M[piv][j]);
        }
        const double inv_d = 1.0 / M[col][col];
        for (int j = 0; j < 2 * n; ++j) M[col][j] *= inv_d;
        for (int r = 0; r < n; ++r) {
            if (r == col) continue;
            const double f = M[r][col];
            for (int j = 0; j < 2 * n; ++j) M[r][j] -= f * M[col][j];
        }
    }
    for (int i = 0; i < n; ++i)
        for (int j = 0; j < n; ++j)
            inv_out[i][j] = M[i][n + j];
    return true;
}

inline Vec3d unproject_pt(const Vec2d& p, double disp, double f, double cx, double cy, double b) {
    const double Z = 1.0 / std::max(disp + b, 1e-7);
    return {(p.x - cx) * (Z / f), (p.y - cy) * (Z / f), Z};
}

// Grayscale image pyramid for fast PyrLK tracking
struct GrayImage {
    int w = 0, h = 0;
    std::vector<float> data;
    float at_bilinear(float x, float y) const {
        const int x0 = static_cast<int>(std::floor(x));
        const int y0 = static_cast<int>(std::floor(y));
        const float fx = x - static_cast<float>(x0);
        const float fy = y - static_cast<float>(y0);
        const int cx0 = std::clamp(x0, 0, w - 1);
        const int cx1 = std::clamp(x0 + 1, 0, w - 1);
        const int cy0 = std::clamp(y0, 0, h - 1);
        const int cy1 = std::clamp(y0 + 1, 0, h - 1);
        const float v00 = data[static_cast<size_t>(cy0) * w + cx0];
        const float v10 = data[static_cast<size_t>(cy0) * w + cx1];
        const float v01 = data[static_cast<size_t>(cy1) * w + cx0];
        const float v11 = data[static_cast<size_t>(cy1) * w + cx1];
        return (1.0f - fy) * ((1.0f - fx) * v00 + fx * v10) + fy * ((1.0f - fx) * v01 + fx * v11);
    }
};

inline GrayImage rgb_to_half_gray(const uint8_t* rgb, int w, int h, int bpp = 3) {
    GrayImage g;
    g.w = w / 2;
    g.h = h / 2;
    g.data.resize(static_cast<size_t>(g.w) * g.h);
    const size_t row_stride = static_cast<size_t>(w) * bpp;
    for (int y = 0; y < g.h; ++y) {
        const uint8_t* r0 = rgb + static_cast<size_t>(2 * y) * row_stride;
        const uint8_t* r1 = rgb + static_cast<size_t>(2 * y + 1) * row_stride;
        float* dst = g.data.data() + static_cast<size_t>(y) * g.w;
        for (int x = 0; x < g.w; ++x) {
            const size_t o0 = static_cast<size_t>(2 * x) * bpp;
            const size_t o1 = o0 + static_cast<size_t>(bpp);
            const float l00 = 0.299f * r0[o0] + 0.587f * r0[o0 + 1] + 0.114f * r0[o0 + 2];
            const float l10 = 0.299f * r0[o1] + 0.587f * r0[o1 + 1] + 0.114f * r0[o1 + 2];
            const float l01 = 0.299f * r1[o0] + 0.587f * r1[o0 + 1] + 0.114f * r1[o0 + 2];
            const float l11 = 0.299f * r1[o1] + 0.587f * r1[o1 + 1] + 0.114f * r1[o1 + 2];
            dst[x] = 0.25f * (l00 + l10 + l01 + l11);
        }
    }
    return g;
}

inline GrayImage downsample_2x(const GrayImage& src) {
    GrayImage dst;
    dst.w = std::max(1, src.w / 2);
    dst.h = std::max(1, src.h / 2);
    dst.data.resize(static_cast<size_t>(dst.w) * dst.h);
    for (int y = 0; y < dst.h; ++y) {
        const float* r0 = src.data.data() + static_cast<size_t>(2 * y) * src.w;
        const float* r1 = src.data.data() + static_cast<size_t>(std::min(2 * y + 1, src.h - 1)) * src.w;
        float* out = dst.data.data() + static_cast<size_t>(y) * dst.w;
        for (int x = 0; x < dst.w; ++x) {
            const int x0 = 2 * x;
            const int x1 = std::min(x0 + 1, src.w - 1);
            out[x] = 0.25f * (r0[x0] + r0[x1] + r1[x0] + r1[x1]);
        }
    }
    return dst;
}

inline bool pyrlk_track_one(
    const std::array<GrayImage, 4>& pyr0,
    const std::array<GrayImage, 4>& pyr1,
    float x0_l0, float y0_l0,
    float& out_x1, float& out_y1) {
    float dx = 0.0f, dy = 0.0f;
    constexpr int kWin = 7; // 15x15 window
    for (int lvl = 3; lvl >= 0; --lvl) {
        const auto& I0 = pyr0[lvl];
        const auto& I1 = pyr1[lvl];
        const float scale = static_cast<float>(1 << lvl);
        const float px = x0_l0 / scale;
        const float py = y0_l0 / scale;
        if (lvl < 3) { dx *= 2.0f; dy *= 2.0f; }

        if (px < kWin + 1 || px >= I0.w - kWin - 2 || py < kWin + 1 || py >= I0.h - kWin - 2) {
            return false;
        }

        // Precompute template patch & spatial gradients on I0 (inverse-compositional LK)
        float patch[15 * 15];
        float gx[15 * 15];
        float gy[15 * 15];
        double gxx = 0.0, gxy = 0.0, gyy = 0.0;
        int k = 0;
        for (int wy = -kWin; wy <= kWin; ++wy) {
            for (int wx = -kWin; wx <= kWin; ++wx) {
                const float sx = px + static_cast<float>(wx);
                const float sy = py + static_cast<float>(wy);
                const float v = I0.at_bilinear(sx, sy);
                const float ix = 0.5f * (I0.at_bilinear(sx + 1.0f, sy) - I0.at_bilinear(sx - 1.0f, sy));
                const float iy = 0.5f * (I0.at_bilinear(sx, sy + 1.0f) - I0.at_bilinear(sx, sy - 1.0f));
                patch[k] = v;
                gx[k] = ix;
                gy[k] = iy;
                gxx += static_cast<double>(ix) * ix;
                gxy += static_cast<double>(ix) * iy;
                gyy += static_cast<double>(iy) * iy;
                ++k;
            }
        }
        const double det = gxx * gyy - gxy * gxy;
        if (det < 1e-4) return false;
        const double inv_det = 1.0 / det;

        for (int it = 0; it < 12; ++it) {
            const float cx = px + dx;
            const float cy = py + dy;
            if (cx < kWin + 1 || cx >= I1.w - kWin - 2 || cy < kWin + 1 || cy >= I1.h - kWin - 2) {
                return false;
            }
            double bx = 0.0, by = 0.0;
            k = 0;
            for (int wy = -kWin; wy <= kWin; ++wy) {
                for (int wx = -kWin; wx <= kWin; ++wx) {
                    const float diff = I1.at_bilinear(cx + static_cast<float>(wx), cy + static_cast<float>(wy)) - patch[k];
                    bx += static_cast<double>(diff) * gx[k];
                    by += static_cast<double>(diff) * gy[k];
                    ++k;
                }
            }
            const float step_x = static_cast<float>(-(gyy * bx - gxy * by) * inv_det);
            const float step_y = static_cast<float>(-(-gxy * bx + gxx * by) * inv_det);
            dx += step_x;
            dy += step_y;
            if (step_x * step_x + step_y * step_y < 1e-4f) break;
        }
    }
    out_x1 = x0_l0 + dx;
    out_y1 = y0_l0 + dy;
    return true;
}

inline bool is_depth_smooth_3x3(const float* disp, int w, int h, int u, int v, float rel_thresh = 0.04f) {
    if (u < 2 || u >= w - 2 || v < 2 || v >= h - 2) return false;
    const float d = disp[static_cast<size_t>(v) * w + u];
    if (d <= 1e-6f) return false;
    const float tol = rel_thresh * d;
    const int offs[4][2] = {{-2, 0}, {2, 0}, {0, -2}, {0, 2}};
    for (auto& o : offs) {
        const float dn = disp[static_cast<size_t>(v + o[1]) * w + (u + o[0])];
        if (std::fabs(dn - d) > tol) return false;
    }
    return true;
}

} // namespace detail

// Core solver from matched full-res 2D correspondences & positive disparities.
inline PairFovEstimate solve_fov_from_correspondences(
    const std::vector<Vec2d>& pts0,
    const std::vector<Vec2d>& pts1,
    const std::vector<double>& d0,
    const std::vector<double>& d1,
    int width,
    int height,
    bool allow_finite_far = true,
    uint32_t seed = 0) {
    PairFovEstimate out{};
    // Sanitize non-finite or non-positive inputs up front so median/RANSAC/LM are never poisoned.
    std::vector<Vec2d> c_pts0, c_pts1;
    std::vector<double> c_d0, c_d1;
    const size_t raw_n = std::min({pts0.size(), pts1.size(), d0.size(), d1.size()});
    c_pts0.reserve(raw_n); c_pts1.reserve(raw_n); c_d0.reserve(raw_n); c_d1.reserve(raw_n);
    for (size_t i = 0; i < raw_n; ++i) {
        if (std::isfinite(pts0[i].x) && std::isfinite(pts0[i].y) &&
            std::isfinite(pts1[i].x) && std::isfinite(pts1[i].y) &&
            std::isfinite(d0[i]) && std::isfinite(d1[i]) &&
            d0[i] > 1e-7 && d1[i] > 1e-7 &&
            std::fabs(pts0[i].x) < 1e6 && std::fabs(pts0[i].y) < 1e6 &&
            std::fabs(pts1[i].x) < 1e6 && std::fabs(pts1[i].y) < 1e6) {
            c_pts0.push_back(pts0[i]);
            c_pts1.push_back(pts1[i]);
            c_d0.push_back(d0[i]);
            c_d1.push_back(d1[i]);
        }
    }
    const int n = static_cast<int>(c_pts0.size());
    out.total_tracks = n;
    if (n < 30 || width < 16 || height < 16) {
        out.reason = "too_few_tracks";
        return out;
    }

    std::vector<double> flows(n);
    for (int i = 0; i < n; ++i) flows[i] = std::hypot(c_pts1[i].x - c_pts0[i].x, c_pts1[i].y - c_pts0[i].y);
    auto mid_f = flows.begin() + n / 2;
    std::nth_element(flows.begin(), mid_f, flows.end());
    out.median_flow_px = *mid_f;
    if (out.median_flow_px < 1.5) {
        out.reproj_rmse_px = 0.0;
        out.reason = "static_camera";
        return out;
    }

    const double cx = 0.5 * width;
    const double cy = 0.5 * height;
    const double f_min = 0.5 * height / std::tan(135.0 * kPi / 360.0);
    const double f_max = 0.5 * height / std::tan(25.0 * kPi / 360.0);
    std::mt19937 rng(seed);
    std::uniform_int_distribution<int> dist_idx(0, n - 1);

    // 1. Closed-form pairwise rigid-distance initializer for 1/f^2
    double f_init = 0.5 * height / std::tan(70.0 * kPi / 360.0);
    {
        std::vector<double> z0(n), z1(n), x0(n), y0(n), x1(n), y1(n);
        for (int i = 0; i < n; ++i) {
            z0[i] = 1.0 / std::max(c_d0[i], 1e-7);
            z1[i] = 1.0 / std::max(c_d1[i], 1e-7);
            x0[i] = c_pts0[i].x - cx; y0[i] = c_pts0[i].y - cy;
            x1[i] = c_pts1[i].x - cx; y1[i] = c_pts1[i].y - cy;
        }
        const int m = std::min(4000, n * (n - 1) / 2);
        std::vector<double> A_abs, A_vals, B_vals;
        A_abs.reserve(m); A_vals.reserve(m); B_vals.reserve(m);
        for (int k = 0; k < m; ++k) {
            const int i = dist_idx(rng), j = dist_idx(rng);
            if (i == j) continue;
            const double dx0 = z0[i] * x0[i] - z0[j] * x0[j];
            const double dy0 = z0[i] * y0[i] - z0[j] * y0[j];
            const double dx1 = z1[i] * x1[i] - z1[j] * x1[j];
            const double dy1 = z1[i] * y1[i] - z1[j] * y1[j];
            const double A = (dx0 * dx0 + dy0 * dy0) - (dx1 * dx1 + dy1 * dy1);
            const double B = (z1[i] - z1[j]) * (z1[i] - z1[j]) - (z0[i] - z0[j]) * (z0[i] - z0[j]);
            A_abs.push_back(std::fabs(A));
            A_vals.push_back(A);
            B_vals.push_back(B);
        }
        if (A_abs.size() >= 30) {
            auto p65 = A_abs.begin() + (A_abs.size() * 65) / 100;
            std::nth_element(A_abs.begin(), p65, A_abs.end());
            const double a_thr = std::max(*p65, 1e-6);
            const double inv_lo = 1.0 / (f_max * f_max);
            const double inv_hi = 1.0 / (f_min * f_min);
            std::vector<double> inv_f2;
            inv_f2.reserve(A_vals.size() / 3);
            for (size_t k = 0; k < A_vals.size(); ++k) {
                if (std::fabs(A_vals[k]) > a_thr && A_vals[k] * B_vals[k] > 0.0) {
                    const double val = B_vals[k] / A_vals[k];
                    if (val >= inv_lo && val <= inv_hi) inv_f2.push_back(val);
                }
            }
            if (inv_f2.size() >= 10) {
                auto mid = inv_f2.begin() + inv_f2.size() / 2;
                std::nth_element(inv_f2.begin(), mid, inv_f2.end());
                f_init = std::clamp(1.0 / std::sqrt(*mid), f_min, f_max);
            }
        }
    }

    // 2. RANSAC Kabsch SE(3) across 3 focal candidates
    const double f_cands[3] = {
        f_init,
        0.5 * height / std::tan(65.0 * kPi / 360.0),
        0.5 * height / std::tan(90.0 * kPi / 360.0),
    };
    std::vector<uint8_t> best_inl(n, 0);
    int best_inl_cnt = 0;
    Mat3d best_R = detail::mat3_identity();
    Vec3d best_t{};
    double best_f0 = f_init;

    std::vector<Vec3d> P(n), Q(n);
    for (double fc : f_cands) {
        for (int i = 0; i < n; ++i) {
            P[i] = detail::unproject_pt(c_pts0[i], c_d0[i], fc, cx, cy, 0.0);
            Q[i] = detail::unproject_pt(c_pts1[i], c_d1[i], fc, cx, cy, 0.0);
        }
        for (int trial = 0; trial < 80; ++trial) {
            int s[4]{};
            for (int k = 0; k < 4; ++k) {
                while (true) {
                    const int cand = dist_idx(rng);
                    bool dup = false;
                    for (int j = 0; j < k; ++j) if (s[j] == cand) { dup = true; break; }
                    if (!dup) { s[k] = cand; break; }
                }
            }
            Vec3d Ps[4] = {P[s[0]], P[s[1]], P[s[2]], P[s[3]]};
            Vec3d Qs[4] = {Q[s[0]], Q[s[1]], Q[s[2]], Q[s[3]]};
            Mat3d R{};
            Vec3d t{};
            detail::kabsch_4(Ps, Qs, R, t);

            const double ransac_px = allow_finite_far ? 4.5 : 3.0;
            const double ransac_d = allow_finite_far ? 0.08 : 0.03;
            int cnt = 0;
            for (int i = 0; i < n; ++i) {
                const Vec3d ptr = detail::mat3_mul(R, P[i]);
                const double tx = ptr.x + t.x, ty = ptr.y + t.y, tz = std::max(ptr.z + t.z, 1e-7);
                const double err_px = std::hypot(cx + fc * (tx / tz) - c_pts1[i].x, cy + fc * (ty / tz) - c_pts1[i].y);
                const double err_d = std::fabs((1.0 / tz) - c_d1[i]) / std::max(c_d1[i], 1e-6);
                if (err_px < ransac_px && err_d < ransac_d) ++cnt;
            }
            if (cnt > best_inl_cnt) {
                best_inl_cnt = cnt;
                best_R = R; best_t = t; best_f0 = fc;
                for (int i = 0; i < n; ++i) {
                    const Vec3d ptr = detail::mat3_mul(R, P[i]);
                    const double tx = ptr.x + t.x, ty = ptr.y + t.y, tz = std::max(ptr.z + t.z, 1e-7);
                    const double err_px = std::hypot(cx + fc * (tx / tz) - c_pts1[i].x, cy + fc * (ty / tz) - c_pts1[i].y);
                    const double err_d = std::fabs((1.0 / tz) - c_d1[i]) / std::max(c_d1[i], 1e-6);
                    best_inl[i] = (err_px < ransac_px && err_d < ransac_d) ? 1 : 0;
                }
            }
        }
    }

    if (best_inl_cnt < 25 || static_cast<double>(best_inl_cnt) / n < 0.25) {
        out.inliers = best_inl_cnt;
        out.reason = "low_rigid_inliers";
        return out;
    }

    // Collect RANSAC inliers
    std::vector<int> inl_idx;
    inl_idx.reserve(best_inl_cnt);
    std::vector<double> d_mins;
    d_mins.reserve(best_inl_cnt);
    for (int i = 0; i < n; ++i) {
        if (best_inl[i]) {
            inl_idx.push_back(i);
            d_mins.push_back(std::min(c_d0[i], c_d1[i]));
        }
    }
    auto p5 = d_mins.begin() + (d_mins.size() * 5) / 100;
    std::nth_element(d_mins.begin(), p5, d_mins.end());
    // Allow finite-far shift b = n/(f-n) even when objects approach f_far (e.g. Z=40m with f_far=60m).
    const double b_max = std::max((*p5) * 5.0, 0.05);

    // 3. Huber-weighted Levenberg-Marquardt over p = [rx, ry, rz, tx, ty, tz, log_f, (b)]
    const int n_params = allow_finite_far ? 8 : 7;
    const Vec3d r0 = detail::inv_rodrigues(best_R);
    double params[8] = {r0.x, r0.y, r0.z, best_t.x, best_t.y, best_t.z, std::log(best_f0), 0.0};
    const double log_f_min = std::log(f_min);
    const double log_f_max = std::log(f_max);
    const int m_inl = static_cast<int>(inl_idx.size());

    auto eval_residuals = [&](const double p[8], std::vector<double>& res_out) -> double {
        res_out.resize(static_cast<size_t>(m_inl) * 3);
        const Mat3d R = detail::rodrigues({p[0], p[1], p[2]});
        const double f = std::exp(p[6]);
        const double b = allow_finite_far ? p[7] : 0.0;
        double cost = 0.0;
        for (int k = 0; k < m_inl; ++k) {
            const int i = inl_idx[k];
            const Vec3d X = detail::unproject_pt(c_pts0[i], c_d0[i], f, cx, cy, b);
            const Vec3d RX = detail::mat3_mul(R, X);
            const double tx = RX.x + p[3], ty = RX.y + p[4], tz = std::max(RX.z + p[5], 1e-7);
            const double ru = (cx + f * (tx / tz)) - c_pts1[i].x;
            const double rv = (cy + f * (ty / tz)) - c_pts1[i].y;
            const double rd = 100.0 * (((1.0 / tz) - b) - c_d1[i]) / std::max(c_d1[i], 1e-6);
            res_out[3 * k + 0] = ru;
            res_out[3 * k + 1] = rv;
            res_out[3 * k + 2] = rd;
            // Huber loss (delta = 1.0)
            for (double e : {ru, rv, rd}) {
                const double ae = std::fabs(e);
                cost += (ae <= 1.0) ? (0.5 * e * e) : (ae - 0.5);
            }
        }
        return cost;
    };

    std::vector<double> r_cur, r_tmp;
    double cur_cost = eval_residuals(params, r_cur);
    double lambda = 1e-3;
    double JtJ_final[8][8]{};
    const double eps_step[8] = {1e-6, 1e-6, 1e-6, 1e-6, 1e-6, 1e-6, 1e-5, 1e-7};

    for (int iter = 0; iter < 50; ++iter) {
        // Compute 3*m_inl x n_params Jacobian via forward difference & accumulate Huber-weighted J^T W J
        double JtJ[8][8]{};
        double Jtr[8]{};
        std::vector<double> J_cols(static_cast<size_t>(n_params) * r_cur.size());
        for (int j = 0; j < n_params; ++j) {
            double p_pert[8];
            std::copy(params, params + 8, p_pert);
            const double h_step = eps_step[j];
            p_pert[j] += h_step;
            eval_residuals(p_pert, r_tmp);
            const double inv_h = 1.0 / h_step;
            double* col = J_cols.data() + static_cast<size_t>(j) * r_cur.size();
            for (size_t row = 0; row < r_cur.size(); ++row) {
                col[row] = (r_tmp[row] - r_cur[row]) * inv_h;
            }
        }

        for (size_t row = 0; row < r_cur.size(); ++row) {
            const double e = r_cur[row];
            const double ae = std::fabs(e);
            const double w = (ae <= 1.0) ? 1.0 : (1.0 / ae);
            for (int a = 0; a < n_params; ++a) {
                const double ja = J_cols[static_cast<size_t>(a) * r_cur.size() + row];
                const double wja = w * ja;
                Jtr[a] -= wja * e;
                for (int b = a; b < n_params; ++b) {
                    const double jb = J_cols[static_cast<size_t>(b) * r_cur.size() + row];
                    JtJ[a][b] += wja * jb;
                }
            }
        }
        for (int a = 0; a < n_params; ++a) {
            for (int b = 0; b < a; ++b) JtJ[a][b] = JtJ[b][a];
            for (int b = 0; b < n_params; ++b) JtJ_final[a][b] = JtJ[a][b];
        }

        double A_damp[8][8]{};
        for (int a = 0; a < n_params; ++a) {
            for (int b = 0; b < n_params; ++b) A_damp[a][b] = JtJ[a][b];
            A_damp[a][a] += lambda * std::max(JtJ[a][a], 1e-6) + 1e-9;
        }
        double dp[8]{};
        if (!detail::solve_linear(n_params, A_damp, Jtr, dp)) {
            lambda *= 10.0;
            if (lambda > 1e8) break;
            continue;
        }

        double p_new[8];
        for (int j = 0; j < n_params; ++j) p_new[j] = params[j] + dp[j];
        p_new[6] = std::clamp(p_new[6], log_f_min, log_f_max);
        if (allow_finite_far) p_new[7] = std::clamp(p_new[7], 0.0, b_max);

        const double new_cost = eval_residuals(p_new, r_tmp);
        if (new_cost < cur_cost) {
            const double rel_imp = (cur_cost - new_cost) / std::max(cur_cost, 1e-12);
            std::copy(p_new, p_new + n_params, params);
            r_cur.swap(r_tmp);
            cur_cost = new_cost;
            lambda = std::max(lambda * 0.3, 1e-7);
            if (rel_imp < 1e-6) break;
        } else {
            lambda *= 5.0;
            if (lambda > 1e8) break;
        }
    }

    const double f_hat = std::exp(params[6]);
    const double b_hat = allow_finite_far ? params[7] : 0.0;
    const Mat3d R_hat = detail::rodrigues({params[0], params[1], params[2]});
    const Vec3d t_hat{params[3], params[4], params[5]};

    double sq_err = 0.0;
    int final_inl = 0;
    for (int i = 0; i < n; ++i) {
        const Vec3d X = detail::unproject_pt(c_pts0[i], c_d0[i], f_hat, cx, cy, b_hat);
        const Vec3d RX = detail::mat3_mul(R_hat, X);
        const double tx = RX.x + t_hat.x, ty = RX.y + t_hat.y, tz = std::max(RX.z + t_hat.z, 1e-7);
        const double err_px = std::hypot(cx + f_hat * (tx / tz) - c_pts1[i].x, cy + f_hat * (ty / tz) - c_pts1[i].y);
        const double err_d = std::fabs(((1.0 / tz) - b_hat) - c_d1[i]) / std::max(c_d1[i], 1e-6);
        if (err_px < 1.5 && err_d < 0.015) {
            ++final_inl;
            sq_err += err_px * err_px;
        }
    }

    out.inliers = final_inl;
    out.far_shift_b = b_hat;
    if (final_inl < 25) {
        out.reason = "post_lm_low_inliers";
        return out;
    }

    const double rmse = std::sqrt(sq_err / final_inl);
    out.reproj_rmse_px = rmse;

    for (int i = 0; i < n_params; ++i) JtJ_final[i][i] += 1e-9;
    double cov[8][8]{};
    double std_log_f = 1.0;
    if (detail::invert_matrix(n_params, JtJ_final, cov)) {
        std_log_f = std::sqrt(std::max(cov[6][6] * std::max(rmse * rmse, 0.05), 0.0));
    }

    const double fov_y = 2.0 * std::atan(0.5 * height / f_hat) * (180.0 / kPi);
    out.has_fov = true;
    out.fov_y_deg = fov_y;
    out.focal_px = f_hat;

    if (fov_y <= 26.0 || fov_y >= 134.0 || rmse > 1.8 || std_log_f > 0.08) {
        out.confidence = 0.0;
        char buf[64]{};
        std::snprintf(buf, sizeof(buf), "unconstrained(std=%.3f,rmse=%.2f)", std_log_f, rmse);
        out.reason = buf;
        return out;
    }

    const double c_jac = std::exp(-std::pow(std_log_f / 0.025, 2));
    const double c_rmse = std::exp(-std::pow(rmse / 1.0, 2));
    const double c_inl = std::min(1.0, static_cast<double>(final_inl) / 120.0);
    out.confidence = std::clamp(c_jac * c_rmse * c_inl, 0.0, 1.0);
    out.reason = "ok";
    return out;
}

struct GrayPyramid {
    std::array<detail::GrayImage, 4> levels;
    bool valid() const { return levels[0].w >= 16 && levels[0].h >= 16 && !levels[0].data.empty(); }
};

inline GrayPyramid build_gray_pyramid_from_half_u8(const uint8_t* gray_half, int half_w, int half_h) {
    GrayPyramid p;
    if (!gray_half || half_w < 16 || half_h < 16) return p;
    p.levels[0].w = half_w;
    p.levels[0].h = half_h;
    const size_t n = static_cast<size_t>(half_w) * half_h;
    p.levels[0].data.resize(n);
    for (size_t i = 0; i < n; ++i) p.levels[0].data[i] = static_cast<float>(gray_half[i]);
    for (int l = 1; l < 4; ++l) p.levels[l] = detail::downsample_2x(p.levels[l - 1]);
    return p;
}

inline GrayPyramid build_gray_pyramid_from_y_plane(const uint8_t* y_full, int width, int height) {
    GrayPyramid p;
    if (!y_full || width < 32 || height < 32) return p;
    const int hw = width / 2, hh = height / 2;
    p.levels[0].w = hw;
    p.levels[0].h = hh;
    p.levels[0].data.resize(static_cast<size_t>(hw) * hh);
    for (int y = 0; y < hh; ++y) {
        const uint8_t* r0 = y_full + static_cast<size_t>(2 * y) * width;
        const uint8_t* r1 = y_full + static_cast<size_t>(2 * y + 1) * width;
        float* dst = p.levels[0].data.data() + static_cast<size_t>(y) * hw;
        for (int x = 0; x < hw; ++x) {
            const int x2 = 2 * x;
            dst[x] = 0.25f * static_cast<float>(static_cast<int>(r0[x2]) + r0[x2 + 1] + r1[x2] + r1[x2 + 1]);
        }
    }
    for (int l = 1; l < 4; ++l) p.levels[l] = detail::downsample_2x(p.levels[l - 1]);
    return p;
}

inline GrayPyramid build_gray_pyramid_from_rgb(const uint8_t* rgb, int width, int height, int rgb_bpp = 3) {
    GrayPyramid p;
    if (!rgb || width < 32 || height < 32 || (rgb_bpp != 3 && rgb_bpp != 4)) return p;
    p.levels[0] = detail::rgb_to_half_gray(rgb, width, height, rgb_bpp);
    for (int l = 1; l < 4; ++l) p.levels[l] = detail::downsample_2x(p.levels[l - 1]);
    return p;
}

// Fast FOV solve from prebuilt 4-level grayscale pyramids + either full-res or half-res disparity maps.
// Sharing cached pyramids across overlapping pairs cuts pyramid construction work in half.
inline PairFovEstimate solve_pair_fov_from_pyramids(
    const GrayPyramid& p0,
    const float* disp0,
    const GrayPyramid& p1,
    const float* disp1,
    int full_width,
    int full_height,
    int disp_width,
    int disp_height,
    bool allow_finite_far = true,
    uint32_t seed = 0) {
    if (!p0.valid() || !p1.valid() || !disp0 || !disp1 || full_width < 32 || full_height < 32 ||
        disp_width < 16 || disp_height < 16) {
        PairFovEstimate e{};
        e.reason = "invalid_image";
        return e;
    }
    const auto& pyr0 = p0.levels;
    const auto& pyr1 = p1.levels;
    const int sw = pyr0[0].w;
    const int sh = pyr0[0].h;
    const bool half_disp = (disp_width == sw && disp_height == sh);

    auto disp_coord = [&](int hx, int hy, int& dx, int& dy) {
        dx = half_disp ? hx : (hx * 2);
        dy = half_disp ? hy : (hy * 2);
    };

    // 2. Compute far 5% plateau cutoff on valid interior disparity
    std::vector<float> v_vals;
    v_vals.reserve(4096);
    for (int y = sh / 10; y < (sh * 86) / 100; y += 4) {
        for (int x = sw / 25; x < (sw * 96) / 100; x += 4) {
            int dx = 0, dy = 0;
            disp_coord(x, y, dx, dy);
            if (dx >= disp_width || dy >= disp_height) continue;
            const float d = disp0[static_cast<size_t>(dy) * disp_width + dx];
            if (std::isfinite(d) && d > 1e-6f) v_vals.push_back(d);
        }
    }
    if (v_vals.size() < 64) {
        PairFovEstimate e{};
        e.reason = "insufficient_valid_depth";
        return e;
    }
    auto p5 = v_vals.begin() + (v_vals.size() * 5) / 100;
    std::nth_element(v_vals.begin(), p5, v_vals.end());
    const float far_cut = std::max(*p5, 1e-6f);

    // 3. Fast Shi-Tomasi corner detection on half-res gray image inside HUD-free valid mask
    const int y_lo = std::max(8, (sh * 8) / 100);
    const int y_hi = std::min(sh - 8, (sh * 86) / 100);
    const int x_lo = std::max(8, (sw * 3) / 100);
    const int x_hi = std::min(sw - 8, (sw * 97) / 100);

    struct Corner { float x, y, score; };
    std::vector<Corner> cands;
    cands.reserve(2048);
    const float* g = pyr0[0].data.data();

    for (int y = y_lo; y < y_hi; y += 2) {
        for (int x = x_lo; x < x_hi; x += 2) {
            int dx = 0, dy = 0;
            disp_coord(x, y, dx, dy);
            if (dx < 2 || dx >= disp_width - 2 || dy < 2 || dy >= disp_height - 2) continue;
            const float d = disp0[static_cast<size_t>(dy) * disp_width + dx];
            if (d <= far_cut || !detail::is_depth_smooth_3x3(disp0, disp_width, disp_height, dx, dy)) continue;

            float sxx = 0.0f, sxy = 0.0f, syy = 0.0f;
            for (int oy = -1; oy <= 1; ++oy) {
                const float* rm = g + static_cast<size_t>(y + oy - 1) * sw + x;
                const float* rc = g + static_cast<size_t>(y + oy) * sw + x;
                const float* rp = g + static_cast<size_t>(y + oy + 1) * sw + x;
                for (int ox = -1; ox <= 1; ++ox) {
                    const float ix = (rm[ox + 1] + 2.0f * rc[ox + 1] + rp[ox + 1]) -
                                     (rm[ox - 1] + 2.0f * rc[ox - 1] + rp[ox - 1]);
                    const float iy = (rp[ox - 1] + 2.0f * rp[ox] + rp[ox + 1]) -
                                     (rm[ox - 1] + 2.0f * rm[ox] + rm[ox + 1]);
                    sxx += ix * ix;
                    sxy += ix * iy;
                    syy += iy * iy;
                }
            }
            const float diff = sxx - syy;
            const float lmin = 0.5f * ((sxx + syy) - std::sqrt(diff * diff + 4.0f * sxy * sxy));
            if (lmin > 2500.0f) {
                cands.push_back({static_cast<float>(x), static_cast<float>(y), lmin});
            }
        }
    }

    if (cands.size() < 30) {
        PairFovEstimate e{};
        e.reason = "too_few_corners";
        return e;
    }

    std::sort(cands.begin(), cands.end(), [](const Corner& a, const Corner& b) { return a.score > b.score; });

    // Grid-based 10px non-max suppression (O(N), cap at 600 strongest corners)
    const int gw = (sw + 9) / 10;
    const int gh = (sh + 9) / 10;
    std::vector<uint8_t> occupied(static_cast<size_t>(gw) * gh, 0);
    std::vector<Corner> corners;
    corners.reserve(600);
    for (const auto& c : cands) {
        const int gx = static_cast<int>(c.x) / 10;
        const int gy = static_cast<int>(c.y) / 10;
        bool busy = false;
        for (int oy = -1; oy <= 1 && !busy; ++oy) {
            const int ny = gy + oy;
            if (ny < 0 || ny >= gh) continue;
            for (int ox = -1; ox <= 1; ++ox) {
                const int nx = gx + ox;
                if (nx >= 0 && nx < gw && occupied[static_cast<size_t>(ny) * gw + nx]) { busy = true; break; }
            }
        }
        if (!busy) {
            occupied[static_cast<size_t>(gy) * gw + gx] = 1;
            corners.push_back(c);
            if (corners.size() >= 600) break;
        }
    }

    // 4. Forward-Backward PyrLK tracking
    std::vector<Vec2d> pts0, pts1;
    std::vector<double> d0_vec, d1_vec;
    pts0.reserve(corners.size());
    pts1.reserve(corners.size());
    d0_vec.reserve(corners.size());
    d1_vec.reserve(corners.size());

    for (const auto& c : corners) {
        float x1 = 0.0f, y1 = 0.0f;
        if (!detail::pyrlk_track_one(pyr0, pyr1, c.x, c.y, x1, y1)) continue;
        float xb = 0.0f, yb = 0.0f;
        if (!detail::pyrlk_track_one(pyr1, pyr0, x1, y1, xb, yb)) continue;
        if (std::hypot(xb - c.x, yb - c.y) > 0.5f) continue;

        const double u0 = static_cast<double>(c.x) * 2.0;
        const double v0 = static_cast<double>(c.y) * 2.0;
        const double u1 = static_cast<double>(x1) * 2.0;
        const double v1 = static_cast<double>(y1) * 2.0;
        const int iu0 = static_cast<int>(std::lround(half_disp ? c.x : u0));
        const int iv0 = static_cast<int>(std::lround(half_disp ? c.y : v0));
        const int iu1 = static_cast<int>(std::lround(half_disp ? x1 : u1));
        const int iv1 = static_cast<int>(std::lround(half_disp ? y1 : v1));
        const int margin = half_disp ? 2 : 4;
        if (iu0 < margin || iu0 >= disp_width - margin || iv0 < margin || iv0 >= disp_height - margin) continue;
        if (iu1 < margin || iu1 >= disp_width - margin || iv1 < margin || iv1 >= disp_height - margin) continue;

        const float dd0 = disp0[static_cast<size_t>(iv0) * disp_width + iu0];
        const float dd1 = disp1[static_cast<size_t>(iv1) * disp_width + iu1];
        if (dd0 <= far_cut || dd1 <= far_cut) continue;
        if (!detail::is_depth_smooth_3x3(disp1, disp_width, disp_height, iu1, iv1)) continue;

        pts0.push_back({u0, v0});
        pts1.push_back({u1, v1});
        d0_vec.push_back(static_cast<double>(dd0));
        d1_vec.push_back(static_cast<double>(dd1));
    }

    return solve_fov_from_correspondences(pts0, pts1, d0_vec, d1_vec, full_width, full_height, allow_finite_far, seed);
}

// End-to-end FOV solve from a pair of full-res (RGB24/RGBA32, disparity_f32) frames.
inline PairFovEstimate solve_pair_fov(
    const uint8_t* rgb0,
    const float* disp0,
    const uint8_t* rgb1,
    const float* disp1,
    int width,
    int height,
    int rgb_bpp = 3,
    bool allow_finite_far = true,
    uint32_t seed = 0) {
    if (!rgb0 || !disp0 || !rgb1 || !disp1 || width < 32 || height < 32 || (rgb_bpp != 3 && rgb_bpp != 4)) {
        PairFovEstimate e{};
        e.reason = "invalid_image";
        return e;
    }
    const GrayPyramid p0 = build_gray_pyramid_from_rgb(rgb0, width, height, rgb_bpp);
    const GrayPyramid p1 = build_gray_pyramid_from_rgb(rgb1, width, height, rgb_bpp);
    return solve_pair_fov_from_pyramids(p0, disp0, p1, disp1, width, height, width, height, allow_finite_far, seed);
}

inline void smooth_segment_fov(
    const std::vector<PairFovEstimate>& estimates,
    std::vector<double>& out_fovs,
    std::vector<bool>& out_has_fov,
    std::vector<double>& out_confs,
    int window = 7,
    double step_deg = 4.0) {
    constexpr double kMinPairConf = 0.15;
    constexpr double kMinIsolatedSelfConf = 0.35;
    const int n = static_cast<int>(estimates.size());
    out_fovs.assign(n, 0.0);
    out_has_fov.assign(n, false);
    out_confs.assign(n, 0.0);
    window = std::max(1, window);
    const int half = window / 2;

    std::vector<std::pair<double, double>> vw;
    vw.reserve(window);
    for (int i = 0; i < n; ++i) {
        vw.clear();
        const double raw_ci = estimates[i].confidence;
        const double ci = (std::isfinite(raw_ci) && raw_ci > 0.0) ? std::clamp(raw_ci, 0.0, 1.0) : 0.0;
        const double fi = estimates[i].fov_y_deg;
        const bool hi = estimates[i].has_fov && std::isfinite(fi);
        const bool self_solved = hi && ci >= kMinPairConf;
        double w_sum = 0.0;
        for (int j = std::max(0, i - half); j <= std::min(n - 1, i + half); ++j) {
            const auto& ej = estimates[j];
            if (!ej.has_fov || !std::isfinite(ej.fov_y_deg) || !std::isfinite(ej.confidence) || ej.confidence < kMinPairConf) continue;
            const double wj = std::clamp(ej.confidence, 0.0, 1.0);
            if (hi && ci > 0.25 && std::fabs(ej.fov_y_deg - fi) > step_deg) continue;
            vw.push_back({ej.fov_y_deg, wj});
            w_sum += wj;
        }
        if (vw.empty()) continue;

        std::sort(vw.begin(), vw.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        double acc = 0.0;
        double med = vw.back().first;
        for (const auto& [v, w] : vw) {
            acc += w;
            if (acc >= 0.5 * w_sum) { med = v; break; }
        }
        int agree_count = 0;
        double agree_w_sum = 0.0;
        for (const auto& [v, w] : vw) {
            if (std::fabs(v - med) <= step_deg) {
                ++agree_count;
                agree_w_sum += w;
            }
        }
        const bool corroborated = (agree_count >= 2 && agree_w_sum >= 0.5 * w_sum);
        if (!corroborated) {
            // Never extrapolate an uncorroborated or split-disagreement estimate to unsolved neighbors;
            // only keep an isolated self-solve when its own confidence is genuinely high.
            if (self_solved && ci >= kMinIsolatedSelfConf) {
                out_has_fov[i] = true;
                out_fovs[i] = fi;
                out_confs[i] = ci;
            }
            continue;
        }
        const double agree_mean_w = agree_w_sum / static_cast<double>(agree_count);
        out_has_fov[i] = true;
        out_fovs[i] = med;
        out_confs[i] = self_solved ? std::max(ci, 0.6 * agree_mean_w) : (0.5 * agree_mean_w);
    }
}

} // namespace dr::packer
