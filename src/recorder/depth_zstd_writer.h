#pragma once
#include "packer/drd_log16.h"
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <windows.h>
#include <zstd.h>

namespace dr {

inline constexpr uint32_t kDrdVersion = 1;
inline constexpr uint32_t kDrdPixelFormatFloat32Le = 1;
inline constexpr uint32_t kDrdPixelFormatLog16U16 = 2;
inline constexpr uint32_t kDrdCompressionZstdByteShuffle = 1;
inline constexpr uint32_t kDrdMaxDim = 16384;

#pragma pack(push, 1)
struct DrdFileHeader {
    char     magic[4] = {'D', 'R', 'D', '1'};
    uint32_t version = kDrdVersion;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t pixel_format = kDrdPixelFormatFloat32Le;
    uint32_t compression = kDrdCompressionZstdByteShuffle;
    uint32_t frame_count = 0;
    uint32_t reserved = 0;
};

struct DrdFrameHeader {
    uint64_t capture_frame_index = 0;
    int64_t  qpc_timestamp = 0;
    uint32_t compressed_bytes = 0;
    uint32_t uncompressed_bytes = 0;
};
#pragma pack(pop)

static_assert(sizeof(DrdFileHeader) == 32);
static_assert(sizeof(DrdFrameHeader) == 24);

inline void byte_shuffle_4(const uint8_t* src, uint8_t* dst, size_t pixel_count) {
    uint8_t* p0 = dst;
    uint8_t* p1 = dst + pixel_count;
    uint8_t* p2 = dst + pixel_count * 2;
    uint8_t* p3 = dst + pixel_count * 3;
    const auto* src32 = reinterpret_cast<const uint32_t*>(src);
    size_t i = 0;
    for (; i + 4 <= pixel_count; i += 4) {
        const uint32_t v0 = src32[i + 0];
        const uint32_t v1 = src32[i + 1];
        const uint32_t v2 = src32[i + 2];
        const uint32_t v3 = src32[i + 3];
        p0[i + 0] = static_cast<uint8_t>(v0);
        p0[i + 1] = static_cast<uint8_t>(v1);
        p0[i + 2] = static_cast<uint8_t>(v2);
        p0[i + 3] = static_cast<uint8_t>(v3);
        p1[i + 0] = static_cast<uint8_t>(v0 >> 8);
        p1[i + 1] = static_cast<uint8_t>(v1 >> 8);
        p1[i + 2] = static_cast<uint8_t>(v2 >> 8);
        p1[i + 3] = static_cast<uint8_t>(v3 >> 8);
        p2[i + 0] = static_cast<uint8_t>(v0 >> 16);
        p2[i + 1] = static_cast<uint8_t>(v1 >> 16);
        p2[i + 2] = static_cast<uint8_t>(v2 >> 16);
        p2[i + 3] = static_cast<uint8_t>(v3 >> 16);
        p3[i + 0] = static_cast<uint8_t>(v0 >> 24);
        p3[i + 1] = static_cast<uint8_t>(v1 >> 24);
        p3[i + 2] = static_cast<uint8_t>(v2 >> 24);
        p3[i + 3] = static_cast<uint8_t>(v3 >> 24);
    }
    for (; i < pixel_count; ++i) {
        const uint32_t v = src32[i];
        p0[i] = static_cast<uint8_t>(v);
        p1[i] = static_cast<uint8_t>(v >> 8);
        p2[i] = static_cast<uint8_t>(v >> 16);
        p3[i] = static_cast<uint8_t>(v >> 24);
    }
}

inline void byte_unshuffle_4(const uint8_t* src, uint8_t* dst, size_t pixel_count) {
    const uint8_t* p0 = src;
    const uint8_t* p1 = src + pixel_count;
    const uint8_t* p2 = src + pixel_count * 2;
    const uint8_t* p3 = src + pixel_count * 3;
    for (size_t i = 0; i < pixel_count; ++i) {
        const size_t d = i * 4;
        dst[d + 0] = p0[i];
        dst[d + 1] = p1[i];
        dst[d + 2] = p2[i];
        dst[d + 3] = p3[i];
    }
}

class ZstdDepthWriter {
public:
    ~ZstdDepthWriter() { close(); }

    bool open(const std::wstring& path, uint32_t width, uint32_t height, int level = 1,
              float clear_depth = std::numeric_limits<float>::quiet_NaN()) {
        close();
        if (!width || !height || width > kDrdMaxDim || height > kDrdMaxDim) return false;

        file_.clear();
        file_.open(std::filesystem::path(path), std::ios::binary | std::ios::trunc);
        if (!file_.is_open()) return false;
        file_buf_.resize(4 * 1024 * 1024);
        file_.rdbuf()->pubsetbuf(file_buf_.data(), static_cast<std::streamsize>(file_buf_.size()));

        cctx_ = ZSTD_createCCtx();
        if (!cctx_) {
            file_.close();
            return false;
        }
        width_ = width;
        height_ = height;
        pixels_ = static_cast<size_t>(width) * height;
        frame_bytes_ = pixels_ * 4;
        // When clear_depth is known on frame 0, encode directly to 2-plane byte-shuffled 16-bit log-disparity
        // (bit-exact to drd_packer's training format, ~6-8x smaller live disk writes: ~35-55 MB/s vs ~275-350 MB/s).
        // Fall back to full float32 DRD1 whenever clear_depth is unknown so we never mis-orient Forward-Z/Reversed-Z.
        use_log16_ = std::isfinite(clear_depth);
        clear_depth_ = clear_depth;
        is_reversed_z_ = use_log16_ ? (clear_depth < 0.5f) : true;
        uncompressed_bytes_ = use_log16_ ? (pixels_ * 2) : frame_bytes_;
        // nbWorkers=0 at <=1080p leaves CPU cores free for 300+ FPS games;
        // nbWorkers=2 above 1080p (1440p/4K) keeps live depth compression >150 FPS with zero drops.
        // Live log16 uses fast level -3 (drd_packer re-compresses 48-frame blocks offline at level 3).
        const int eff_level = (use_log16_ && level == 1) ? -3 : level;
        ZSTD_CCtx_setParameter(cctx_, ZSTD_c_compressionLevel, eff_level);
        ZSTD_CCtx_setParameter(cctx_, ZSTD_c_nbWorkers, pixels_ > 2'500'000 ? 2 : 0);
        frame_count_ = 0;
        total_compressed_bytes_ = 0;
        stopping_ = false;
        worker_failed_ = false;

        shuffle_buf_.resize(uncompressed_bytes_);
        compress_buf_.resize(ZSTD_compressBound(uncompressed_bytes_));
        pending_.clear();
        free_bufs_.clear();

        DrdFileHeader hdr{};
        hdr.width = width;
        hdr.height = height;
        hdr.pixel_format = use_log16_ ? kDrdPixelFormatLog16U16 : kDrdPixelFormatFloat32Le;
        hdr.reserved = use_log16_ ? (is_reversed_z_ ? 1u : 0u) : 0u;
        file_.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
        if (!file_.good()) {
            close();
            return false;
        }

        worker_ = std::thread(&ZstdDepthWriter::worker_loop, this);
        return true;
    }

    bool write_frame(const uint8_t* raw_float32_bytes, uint32_t byte_count,
                     uint64_t capture_frame_index, int64_t qpc_timestamp,
                     std::shared_ptr<const void> shared_owner = {}) {
        if (!file_.is_open() || !cctx_ || !raw_float32_bytes || byte_count != frame_bytes_) return false;
        if (shared_owner) {
            // Zero-copy path: keep caller's shared buffer alive until compression finishes.
            std::unique_lock lock(queue_mutex_);
            queue_cv_.wait(lock, [&] { return pending_.size() < kMaxQueued || worker_failed_ || stopping_; });
            if (worker_failed_ || stopping_) return false;
            pending_.push_back({{}, std::move(shared_owner), raw_float32_bytes, capture_frame_index, qpc_timestamp});
            lock.unlock();
            queue_cv_.notify_one();
            return true;
        }
        std::vector<uint8_t> buf;
        {
            std::unique_lock lock(queue_mutex_);
            queue_cv_.wait(lock, [&] { return pending_.size() < kMaxQueued || worker_failed_ || stopping_; });
            if (worker_failed_ || stopping_) return false;
            if (!free_bufs_.empty()) {
                buf = std::move(free_bufs_.back());
                free_bufs_.pop_back();
            }
        }
        if (buf.size() != frame_bytes_) buf.resize(frame_bytes_);
        std::memcpy(buf.data(), raw_float32_bytes, frame_bytes_);
        const uint8_t* ptr = buf.data();
        {
            std::lock_guard lock(queue_mutex_);
            if (worker_failed_ || stopping_) {
                free_bufs_.push_back(std::move(buf));
                return false;
            }
            pending_.push_back({std::move(buf), {}, ptr, capture_frame_index, qpc_timestamp});
        }
        queue_cv_.notify_one();
        return true;
    }

    bool close() {
        if (worker_.joinable()) {
            {
                std::lock_guard lock(queue_mutex_);
                stopping_ = true;
            }
            queue_cv_.notify_all();
            worker_.join();
        }
        bool ok = !worker_failed_;
        if (file_.is_open()) {
            if (file_.good()) {
                file_.seekp(offsetof(DrdFileHeader, frame_count), std::ios::beg);
                file_.write(reinterpret_cast<const char*>(&frame_count_), sizeof(frame_count_));
            }
            file_.flush();
            ok = ok && file_.good();
            file_.close();
        }
        if (cctx_) {
            ZSTD_freeCCtx(cctx_);
            cctx_ = nullptr;
        }
        pending_.clear();
        free_bufs_.clear();
        return ok;
    }

    bool is_open() const { return file_.is_open(); }
    bool is_log16() const { return use_log16_; }
    uint32_t frames_written() const { return frame_count_; }
    uint64_t total_compressed_bytes() const { return total_compressed_bytes_; }
    double avg_mb_per_frame() const {
        return frame_count_ ? (static_cast<double>(total_compressed_bytes_) / static_cast<double>(frame_count_) / 1e6) : 0.0;
    }

private:
    static constexpr size_t kMaxQueued = 8;

    struct QueuedFrame {
        std::vector<uint8_t> raw;
        std::shared_ptr<const void> owner;
        const uint8_t* ptr = nullptr;
        uint64_t capture_frame_index = 0;
        int64_t qpc_timestamp = 0;
    };

    void worker_loop() {
        while (true) {
            QueuedFrame job;
            {
                std::unique_lock lock(queue_mutex_);
                queue_cv_.wait(lock, [&] { return !pending_.empty() || stopping_; });
                if (pending_.empty()) break;
                job = std::move(pending_.front());
                pending_.pop_front();
            }

            bool ok = false;
            if (!worker_failed_ && job.ptr) {
                if (use_log16_) {
                    dr::packer::convert_f32_to_shuf2_log16(
                        reinterpret_cast<const float*>(job.ptr),
                        width_, height_, clear_depth_, true,
                        shuffle_buf_.data(), shuffle_buf_.data() + pixels_);
                } else {
                    byte_shuffle_4(job.ptr, shuffle_buf_.data(), pixels_);
                }
                const size_t csize = ZSTD_compress2(cctx_, compress_buf_.data(), compress_buf_.size(),
                                                    shuffle_buf_.data(), uncompressed_bytes_);
                if (!ZSTD_isError(csize)) {
                    DrdFrameHeader fhdr{};
                    fhdr.capture_frame_index = job.capture_frame_index;
                    fhdr.qpc_timestamp = job.qpc_timestamp;
                    fhdr.compressed_bytes = static_cast<uint32_t>(csize);
                    fhdr.uncompressed_bytes = static_cast<uint32_t>(uncompressed_bytes_);
                    file_.write(reinterpret_cast<const char*>(&fhdr), sizeof(fhdr));
                    file_.write(reinterpret_cast<const char*>(compress_buf_.data()), static_cast<std::streamsize>(csize));
                    ok = file_.good();
                    if (ok) {
                        ++frame_count_;
                        total_compressed_bytes_ += csize;
                    }
                }
            }

            job.owner.reset();
            {
                std::lock_guard lock(queue_mutex_);
                if (!ok) worker_failed_ = true;
                if (!job.raw.empty()) free_bufs_.push_back(std::move(job.raw));
            }
            queue_cv_.notify_all();
        }
    }

    std::vector<char> file_buf_;
    std::ofstream file_;
    ZSTD_CCtx* cctx_ = nullptr;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    size_t pixels_ = 0;
    size_t frame_bytes_ = 0;
    size_t uncompressed_bytes_ = 0;
    bool use_log16_ = false;
    bool is_reversed_z_ = true;
    float clear_depth_ = std::numeric_limits<float>::quiet_NaN();
    uint32_t frame_count_ = 0;
    uint64_t total_compressed_bytes_ = 0;
    std::vector<uint8_t> shuffle_buf_;
    std::vector<uint8_t> compress_buf_;

    std::mutex queue_mutex_;
    std::condition_variable queue_cv_;
    std::deque<QueuedFrame> pending_;
    std::vector<std::vector<uint8_t>> free_bufs_;
    bool stopping_ = false;
    bool worker_failed_ = false;
    std::thread worker_;
};

// Minimal reader used by self-check tests and offline verification.
inline bool read_drd_file(const std::filesystem::path& path, DrdFileHeader& out_header,
                          std::vector<DrdFrameHeader>& out_frame_headers,
                          std::vector<std::vector<float>>& out_frames) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in.is_open()) return false;
    const auto end_pos = in.tellg();
    if (end_pos < static_cast<std::streamoff>(sizeof(DrdFileHeader))) return false;
    const uint64_t file_size = static_cast<uint64_t>(end_pos);
    in.seekg(0, std::ios::beg);
    in.read(reinterpret_cast<char*>(&out_header), sizeof(out_header));
    if (!in.good() || std::memcmp(out_header.magic, "DRD1", 4) != 0 ||
        out_header.version != kDrdVersion || out_header.pixel_format != kDrdPixelFormatFloat32Le ||
        out_header.compression != kDrdCompressionZstdByteShuffle ||
        out_header.width == 0 || out_header.height == 0 ||
        out_header.width > kDrdMaxDim || out_header.height > kDrdMaxDim) {
        return false;
    }
    const uint64_t pixels_u64 = static_cast<uint64_t>(out_header.width) * out_header.height;
    const uint64_t frame_bytes_u64 = pixels_u64 * 4;
    const size_t pixels = static_cast<size_t>(pixels_u64);
    const size_t frame_bytes = static_cast<size_t>(frame_bytes_u64);
    std::vector<uint8_t> comp, shuffled(frame_bytes);
    out_frame_headers.clear();
    out_frames.clear();
    while (true) {
        DrdFrameHeader fhdr{};
        in.read(reinterpret_cast<char*>(&fhdr), sizeof(fhdr));
        if (in.eof() && in.gcount() == 0) break;
        if (!in.good() || fhdr.uncompressed_bytes != frame_bytes_u64 || fhdr.compressed_bytes == 0) return false;
        const auto pos = in.tellg();
        if (pos < 0 || static_cast<uint64_t>(pos) + fhdr.compressed_bytes > file_size) return false;
        comp.resize(fhdr.compressed_bytes);
        in.read(reinterpret_cast<char*>(comp.data()), static_cast<std::streamsize>(fhdr.compressed_bytes));
        if (!in.good()) return false;
        const unsigned long long csz = ZSTD_getFrameContentSize(comp.data(), comp.size());
        if (csz != ZSTD_CONTENTSIZE_UNKNOWN && csz != frame_bytes_u64) return false;
        const size_t dsize = ZSTD_decompress(shuffled.data(), shuffled.size(), comp.data(), comp.size());
        if (ZSTD_isError(dsize) || dsize != frame_bytes) return false;
        std::vector<float> frame(pixels);
        byte_unshuffle_4(shuffled.data(), reinterpret_cast<uint8_t*>(frame.data()), pixels);
        out_frame_headers.push_back(fhdr);
        out_frames.push_back(std::move(frame));
    }
    return true;
}

} // namespace dr
