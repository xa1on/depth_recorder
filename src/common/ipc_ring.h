#pragma once
#include "config.h"
#include <atomic>
#include <cstdint>
#include <cstring>
#if defined(_M_X64) || defined(_M_IX86) || defined(__x86_64__) || defined(__i386__)
#include <emmintrin.h>
#endif
#include <windows.h>

namespace dr {

// Non-temporal streaming copy for large GPU staging -> IpcRing and IpcRing -> FramePacket transfers.
// Uses SSE2 _mm_stream_si128 (zero AVX/SSE transition penalty in non-AVX2 hook DLLs) to bypass
// L1/L2/L3 write-allocate so moving 16+ MB/frame never evicts the game's working set.
inline void memcpy_streaming(uint8_t* dst, const uint8_t* src, size_t bytes) {
    if (!bytes) return;
#if defined(_M_X64) || defined(_M_IX86) || defined(__x86_64__) || defined(__i386__)
    if (bytes < 256) {
        std::memcpy(dst, src, bytes);
        return;
    }
    const uintptr_t mis = reinterpret_cast<uintptr_t>(dst) & 15u;
    if (mis) {
        const size_t head = 16u - mis;
        std::memcpy(dst, src, head);
        dst += head;
        src += head;
        bytes -= head;
    }
    size_t i = 0;
    for (; i + 64 <= bytes; i += 64) {
        const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i));
        const __m128i v1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i + 16));
        const __m128i v2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i + 32));
        const __m128i v3 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i + 48));
        _mm_stream_si128(reinterpret_cast<__m128i*>(dst + i), v0);
        _mm_stream_si128(reinterpret_cast<__m128i*>(dst + i + 16), v1);
        _mm_stream_si128(reinterpret_cast<__m128i*>(dst + i + 32), v2);
        _mm_stream_si128(reinterpret_cast<__m128i*>(dst + i + 48), v3);
    }
    for (; i + 16 <= bytes; i += 16) {
        _mm_stream_si128(reinterpret_cast<__m128i*>(dst + i),
                         _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i)));
    }
    _mm_sfence();
    if (i < bytes) std::memcpy(dst + i, src + i, bytes - i);
#else
    std::memcpy(dst, src, bytes);
#endif
}

// Supports up to 4K frames: 3840*2160 * 4 (color) + 3840*2160 * 4 (depth) ~= 66 MB per slot.
// 3 slots = 200 MB virtual shared mapping (Windows commits pages lazily on touch).
inline constexpr uint32_t kRingSlots = 3;
inline constexpr uint32_t kMaxSlotPayloadBytes = 68u * 1024u * 1024u;
inline constexpr size_t   kRingTotalBytes = 4096u + kRingSlots * kMaxSlotPayloadBytes;

enum CaptureFlags : uint32_t {
    kCaptureFlagNone          = 0u,
    kCaptureFlagClearSnapUsed = 1u << 0,
    kCaptureFlagMsaaDepth     = 1u << 1,
    kCaptureFlagHdrSwapchain  = 1u << 2,
    kCaptureFlagResMismatch   = 1u << 3,
};

struct FrameHeader {
    uint64_t frame_index;         // Producer present index at flush time (legacy)
    int64_t  qpc_timestamp;
    int64_t  qpc_freq;
    uint32_t width;
    uint32_t height;
    uint32_t color_bytes;         // BGRA8 or RGBA8: width * height * 4 (0 for depth-only preview)
    uint32_t depth_bytes;         // 0 if !has_depth; width * height * (1 or 4)
    uint32_t depth_mode;          // DepthMode
    uint32_t has_depth;
    uint8_t  color_is_rgba;       // 1 = RGBA8, 0 = BGRA8
    uint8_t  is_preview_only;     // 1 = idle preview or readiness check
    uint8_t  reserved[2]{};
    LONG     capture_generation;
    uint32_t producer_pid;
    uint64_t capture_frame_index; // Producer frame index stamped at capture time
    uint32_t depth_src_width;     // Native depth buffer width prior to sampling
    uint32_t depth_src_height;    // Native depth buffer height prior to sampling
    uint32_t depth_src_format;    // API-native format (DXGI_FORMAT / VkFormat / GL enum)
    float    clear_depth_value;   // Observed hardware clear depth (NaN if unobserved)
    uint32_t capture_flags;       // CaptureFlags bitmask
    uint32_t reserved2;
};

struct RingControlBlock {
    uint32_t magic; // 'DRNG'
    uint32_t slot_count;
    uint32_t slot_payload_bytes;
    uint32_t reserved;
    std::atomic<uint64_t> write_idx;
    std::atomic<uint64_t> read_idx;
};

static_assert(sizeof(FrameHeader) == 96);
static_assert(std::atomic<uint64_t>::is_always_lock_free);

class IpcRing {
public:
    ~IpcRing() { close(); }

    bool open_or_create(bool create_new,
                        const wchar_t* mapping_name = kRingMappingName,
                        const wchar_t* event_name = kFrameEventName) {
        const DWORD size_hi = static_cast<DWORD>(static_cast<uint64_t>(kRingTotalBytes) >> 32);
        const DWORD size_lo = static_cast<DWORD>(kRingTotalBytes & 0xFFFFFFFFULL);
        bool existed = false;
        if (create_new) {
            mapping_ = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, size_hi, size_lo, mapping_name);
            existed = GetLastError() == ERROR_ALREADY_EXISTS;
            event_ = CreateEventW(nullptr, FALSE, FALSE, event_name);
        } else {
            mapping_ = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, mapping_name);
            event_ = OpenEventW(EVENT_MODIFY_STATE | SYNCHRONIZE, FALSE, event_name);
        }
        if (!mapping_ || !event_) {
            close();
            return false;
        }
        base_ = static_cast<uint8_t*>(MapViewOfFile(mapping_, FILE_MAP_ALL_ACCESS, 0, 0, kRingTotalBytes));
        if (!base_) {
            close();
            return false;
        }
        ctrl_ = reinterpret_cast<RingControlBlock*>(base_);
        if (create_new && !existed) {
            ctrl_->magic = 0x44524E47;
            ctrl_->slot_count = kRingSlots;
            ctrl_->slot_payload_bytes = kMaxSlotPayloadBytes;
            ctrl_->write_idx.store(0, std::memory_order_relaxed);
            ctrl_->read_idx.store(0, std::memory_order_relaxed);
        }
        if (ctrl_->magic != 0x44524E47 || ctrl_->slot_count != kRingSlots ||
            ctrl_->slot_payload_bytes != kMaxSlotPayloadBytes) {
            close();
            return false;
        }
        return true;
    }

    void close() {
        if (base_) { UnmapViewOfFile(base_); base_ = nullptr; ctrl_ = nullptr; }
        if (mapping_) { CloseHandle(mapping_); mapping_ = nullptr; }
        if (event_) { CloseHandle(event_); event_ = nullptr; }
    }

    // Reserve next slot directly so caller can write payload into shared memory without an extra copy.
    uint8_t* begin_push(uint32_t payload_bytes) {
        if (!ctrl_) return nullptr;
        const size_t total = sizeof(FrameHeader) + static_cast<size_t>(payload_bytes);
        if (total > kMaxSlotPayloadBytes) return nullptr;

        const uint64_t w = ctrl_->write_idx.load(std::memory_order_relaxed);
        const uint64_t r = ctrl_->read_idx.load(std::memory_order_acquire);
        if (w - r >= kRingSlots) return nullptr; // ring full

        return slot_ptr(w % kRingSlots) + sizeof(FrameHeader);
    }

    void commit_push(const FrameHeader& hdr) {
        if (!ctrl_) return;
        const uint64_t w = ctrl_->write_idx.load(std::memory_order_relaxed);
        std::memcpy(slot_ptr(w % kRingSlots), &hdr, sizeof(FrameHeader));
        ctrl_->write_idx.store(w + 1, std::memory_order_release);
        SetEvent(event_);
    }

    // Returns pointer to slot; caller MUST call release_pop() after consuming.
    const uint8_t* try_peek(FrameHeader& out_hdr) const {
        if (!ctrl_) return nullptr;
        const uint64_t r = ctrl_->read_idx.load(std::memory_order_relaxed);
        const uint64_t w = ctrl_->write_idx.load(std::memory_order_acquire);
        if (r == w) return nullptr;
        if (w < r || (w - r) > kRingSlots) {
            // Recover cleanly if indices were ever desynced instead of spinning for 2^64 pops.
            ctrl_->read_idx.store(w, std::memory_order_release);
            return nullptr;
        }

        const uint8_t* src = slot_ptr(r % kRingSlots);
        std::memcpy(&out_hdr, src, sizeof(FrameHeader));
        if (static_cast<uint64_t>(out_hdr.color_bytes) + out_hdr.depth_bytes >
            kMaxSlotPayloadBytes - sizeof(FrameHeader)) {
            ctrl_->read_idx.store(r + 1, std::memory_order_release);
            return nullptr;
        }
        return src + sizeof(FrameHeader);
    }

    void release_pop() {
        if (!ctrl_) return;
        const uint64_t r = ctrl_->read_idx.load(std::memory_order_relaxed);
        ctrl_->read_idx.store(r + 1, std::memory_order_release);
    }

    void reset_indices() {
        if (!ctrl_) return;
        ctrl_->write_idx.store(0, std::memory_order_relaxed);
        ctrl_->read_idx.store(0, std::memory_order_relaxed);
    }

    HANDLE event_handle() const { return event_; }

private:
    uint8_t* slot_ptr(uint64_t slot) const {
        return base_ + 4096u + slot * static_cast<size_t>(kMaxSlotPayloadBytes);
    }

    HANDLE mapping_ = nullptr;
    HANDLE event_ = nullptr;
    uint8_t* base_ = nullptr;
    RingControlBlock* ctrl_ = nullptr;
};

} // namespace dr

