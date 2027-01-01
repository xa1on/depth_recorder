#include "dx11_hook.h"
#include "dx12_hook.h"
#include "slot_ring.h"
#include "fps_overlay_font.h"

#include "depth_convert_cs.h"
#include "depth_convert_msaa_cs.h"
#include "fps_overlay_ps.h"
#include "fps_overlay_vs.h"

#include <MinHook.h>
#include <d3d11.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <cstdio>
#include <cstring>
#include <limits>
#include <mutex>
#include <unordered_map>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace dr {

// Defined in dllmain.cpp
extern SharedConfigView g_config_view;
extern IpcRing g_ipc_ring;

namespace {

constexpr uint32_t kStagingSlots = 3;

struct OverlayRectCB {
    float ndc_rect[4];
};

// Original function pointers
using PFN_Present = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using PFN_Present1 = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
using PFN_ResizeBuffers = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
using PFN_CreateTexture2D_Real = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_TEXTURE2D_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Texture2D**);
using PFN_CreateDSV = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, ID3D11Resource*, const D3D11_DEPTH_STENCIL_VIEW_DESC*, ID3D11DepthStencilView**);
using PFN_OMSetRenderTargets = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*);
using PFN_OMSetRenderTargetsAndUAVs = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*, UINT, UINT, ID3D11UnorderedAccessView* const*, const UINT*);
using PFN_RSSetViewports = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, const D3D11_VIEWPORT*);
using PFN_ClearDSV = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11DepthStencilView*, UINT, FLOAT, UINT8);
using PFN_DrawIndexed = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, INT);
using PFN_Draw = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT);
using PFN_DrawIndexedInstanced = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT, INT, UINT);
using PFN_DrawInstanced = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT, UINT);
using PFN_DrawIndexedInstancedIndirect = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Buffer*, UINT);
using PFN_DrawInstancedIndirect = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Buffer*, UINT);
using PFN_ExecuteCommandList = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11CommandList*, BOOL);
using PFN_DiscardResource = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext1*, ID3D11Resource*);
using PFN_DiscardView = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext1*, ID3D11View*);
using PFN_DiscardView1 = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext1*, ID3D11View*, const D3D11_RECT*, UINT);

PFN_Present oPresent = nullptr;
PFN_Present1 oPresent1 = nullptr;
PFN_ResizeBuffers oResizeBuffers = nullptr;
PFN_CreateTexture2D_Real oCreateTexture2D = nullptr;
PFN_CreateDSV oCreateDSV = nullptr;
PFN_OMSetRenderTargets oOMSetRenderTargets = nullptr;
PFN_OMSetRenderTargetsAndUAVs oOMSetRenderTargetsAndUAVs = nullptr;
PFN_RSSetViewports oRSSetViewports = nullptr;
PFN_ClearDSV oClearDSV = nullptr;
PFN_DrawIndexed oDrawIndexed = nullptr;
PFN_Draw oDraw = nullptr;
PFN_DrawIndexedInstanced oDrawIndexedInstanced = nullptr;
PFN_DrawInstanced oDrawInstanced = nullptr;
PFN_DrawIndexedInstancedIndirect oDrawIndexedInstancedIndirect = nullptr;
PFN_DrawInstancedIndirect oDrawInstancedIndirect = nullptr;
PFN_ExecuteCommandList oExecuteCommandList = nullptr;
PFN_OMSetRenderTargets oProtectedOMSetRenderTargets = nullptr;
PFN_OMSetRenderTargetsAndUAVs oProtectedOMSetRenderTargetsAndUAVs = nullptr;
PFN_OMSetRenderTargets oDeferredOMSetRenderTargets = nullptr;
PFN_OMSetRenderTargetsAndUAVs oDeferredOMSetRenderTargetsAndUAVs = nullptr;
PFN_RSSetViewports oProtectedRSSetViewports = nullptr;
PFN_ClearDSV oProtectedClearDSV = nullptr;
PFN_DrawIndexed oProtectedDrawIndexed = nullptr;
PFN_Draw oProtectedDraw = nullptr;
PFN_DrawIndexedInstanced oProtectedDrawIndexedInstanced = nullptr;
PFN_DrawInstanced oProtectedDrawInstanced = nullptr;
PFN_DrawIndexedInstancedIndirect oProtectedDrawIndexedInstancedIndirect = nullptr;
PFN_DrawInstancedIndirect oProtectedDrawInstancedIndirect = nullptr;
PFN_ExecuteCommandList oProtectedExecuteCommandList = nullptr;
PFN_DiscardResource oDiscardResource = nullptr;
PFN_DiscardView oDiscardView = nullptr;
PFN_DiscardView1 oDiscardView1 = nullptr;
PFN_DiscardResource oProtectedDiscardResource = nullptr;
PFN_DiscardView oProtectedDiscardView = nullptr;
PFN_DiscardView1 oProtectedDiscardView1 = nullptr;

std::atomic<bool> g_dxgi_hooks_installed{false};
std::atomic<bool> g_dx11_logged_discard{false};
std::atomic<bool> g_dx11_logged_dcs_fail{false};
std::atomic<bool> g_dx11_has_device{false};
std::atomic<bool> g_dx11_cleanup_done{false};
void* g_hooked_bind[3]{};
void* g_hooked_bind_uav[3]{};
alignas(64) std::atomic<ID3D11DeviceContext*> g_dx11_ctx_atomic{nullptr};
alignas(64) std::atomic<uint32_t> g_dx11_pending_draws{0};
alignas(64) std::atomic<uint32_t> g_dx11_width{0};
alignas(64) std::atomic<uint32_t> g_dx11_height{0};
alignas(64) std::atomic<uint32_t> g_dx11_vp_epoch{1};

// Private-data GUID storing the original DXGI_FORMAT on depth textures promoted to typeless.
constexpr GUID kGuidOrigDepthFmt = {0x8f4b9b7a, 0x3c2d, 0x4e1f, {0x9a, 0x6b, 0x7d, 0x8e, 0x5f, 0x4c, 0x3b, 0x2a}};

thread_local bool g_forwarding_context_call = false;
struct ForwardContextCall {
    const bool previous = g_forwarding_context_call;
    ForwardContextCall() { g_forwarding_context_call = true; }
    ~ForwardContextCall() { g_forwarding_context_call = previous; }
};

thread_local bool g_in_dxgi_present = false;
struct PresentGuard {
    const bool active = !g_in_dxgi_present;
    PresentGuard() { if (active) g_in_dxgi_present = true; }
    ~PresentGuard() { if (active) g_in_dxgi_present = false; }
    explicit operator bool() const { return active; }
};

std::recursive_mutex g_mutex;

struct Dx11State {
    IDXGISwapChain* owner = nullptr;
    HWND window = nullptr;
    bool initialized = false;
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t frame_idx = 0;
    int64_t qpc_freq = 0;
    int64_t last_qpc = 0;
    double smoothed_fps = 0.0;
    DepthSelection depth_sel;

    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<ID3D11DeviceContext1> ctx1;
    uintptr_t bound_depth = 0;
    uint32_t bound_depth_w = 0;
    uint32_t bound_depth_h = 0;
    DepthRegion render_region;
    std::unordered_map<uintptr_t, ComPtr<ID3D11Texture2D>> known_depth_res;

    // Per-frame flat DSV lookup cache (avoids GetResource/QI/GetDesc on repeated OMSetRenderTargets binds).
    struct DsvCacheEntry {
        ID3D11DepthStencilView* dsv = nullptr;
        uintptr_t key = 0;
        uint32_t width = 0;
        uint32_t height = 0;
        bool plausible = false;
    };
    DsvCacheEntry dsv_cache[32]{};
    uint32_t dsv_cache_count = 0;

    // Depth conversion compute pipeline
    ComPtr<ID3D11ComputeShader> cs_depth;
    ComPtr<ID3D11ComputeShader> cs_depth_msaa;
    ComPtr<ID3D11Buffer> cb_depth;
    ComPtr<ID3DDeviceContextState> capture_context;
    ComPtr<ID3D11Texture2D> out_gray_tex;
    ComPtr<ID3D11UnorderedAccessView> out_gray_uav;
    ComPtr<ID3D11Texture2D> out_rgba_tex;
    ComPtr<ID3D11UnorderedAccessView> out_rgba_uav;

    // Fallback copy target if depth texture wasn't created with BIND_SHADER_RESOURCE
    ComPtr<ID3D11Texture2D> srv_copy_tex;
    uint32_t srv_copy_w = 0, srv_copy_h = 0;
    DXGI_FORMAT srv_copy_fmt = DXGI_FORMAT_UNKNOWN;
    DXGI_SAMPLE_DESC srv_copy_samples{};
    ComPtr<ID3D11ShaderResourceView> capture_depth_srv;
    ComPtr<ID3D11Texture2D> capture_depth_srv_source;
    DXGI_FORMAT capture_depth_srv_format = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D11ShaderResourceView> capture_post_srv;
    ComPtr<ID3D11Texture2D> capture_post_srv_source;
    DXGI_FORMAT capture_post_srv_format = DXGI_FORMAT_UNKNOWN;

    // Copy-before-clear snapshot
    ComPtr<ID3D11Texture2D> clear_snap_tex;
    uintptr_t clear_snap_key = 0;
    bool clear_snap_valid_this_frame = false;
    float observed_clear_depth = std::numeric_limits<float>::quiet_NaN();

    // 3-slot staging ring
    DXGI_FORMAT bb_format = DXGI_FORMAT_B8G8R8A8_UNORM;
    ComPtr<ID3D11Texture2D> color_resolve_tex;
    ComPtr<ID3D11Texture2D> color_staging[kStagingSlots];
    ComPtr<ID3D11Texture2D> depth_staging[kStagingSlots];
    uint32_t depth_staging_bpp[kStagingSlots]{};
    CaptureSlotTracker<kStagingSlots> slots;
    CaptureCadence cadence;

    // FPS overlay resources
    ComPtr<ID3D11VertexShader> vs_overlay;
    ComPtr<ID3D11PixelShader> ps_overlay;
    ComPtr<ID3D11Buffer> cb_overlay;
    ComPtr<ID3D11SamplerState> samp_overlay;
    ComPtr<ID3D11BlendState> blend_overlay;
    ComPtr<ID3D11RasterizerState> rs_overlay;
    ComPtr<ID3D11DepthStencilState> dss_overlay;
    ComPtr<ID3D11Texture2D> font_tex;
    ComPtr<ID3D11ShaderResourceView> font_srv;
    uint32_t font_w = 0, font_h = 0;
    OverlayCorner last_overlay_corner = OverlayCorner::TopLeft;
    bool overlay_cb_valid = false;
    std::unordered_map<ID3D11Texture2D*, ComPtr<ID3D11RenderTargetView>> backbuf_rtvs;
    OverlayBitmapCache overlay_cache;

    // Lightweight per-stage QPC telemetry (logged every 2s while recording / 4s idle)
    struct PerfCounters {
        int64_t window_start_qpc = 0;
        int64_t prev_present_end_qpc = 0;
        int64_t frame_ticks = 0;
        int64_t max_frame_ticks = 0;
        int64_t opres_ticks = 0;
        int64_t flush_map_ticks = 0;
        int64_t flush_copy_ticks = 0;
        int64_t cap_ticks = 0;
        int64_t ovl_ticks = 0;
        int64_t dcs_ticks = 0;
        int64_t plock_ticks = 0;
        int64_t clear_ticks = 0;
        uint32_t frames = 0;
        uint32_t caps = 0;
        uint32_t flushes = 0;
        uint32_t map_retries = 0;
        bool was_recording = false;
    } perf;

    DepthHeuristic heuristic;
};

// Intentionally heap-allocated so CRT static destructors never call ComPtr::Release()
// into torn-down D3D11/driver heaps during ExitProcess (LdrShutdownProcess).
// Explicit detach still releases every ComPtr cleanly in remove_dx11_hooks().
Dx11State& g_dx11 = *new Dx11State();

DXGI_FORMAT to_dsv_depth_format(DXGI_FORMAT fmt) {
    switch (fmt) {
        case DXGI_FORMAT_R24G8_TYPELESS: return DXGI_FORMAT_D24_UNORM_S8_UINT;
        case DXGI_FORMAT_R32_TYPELESS: return DXGI_FORMAT_D32_FLOAT;
        case DXGI_FORMAT_R32G8X24_TYPELESS: return DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        case DXGI_FORMAT_R16_TYPELESS: return DXGI_FORMAT_D16_UNORM;
        default: return fmt;
    }
}

void release_size_dependent() {
    for (uint32_t i = 0; i < kStagingSlots; ++i) {
        g_dx11.color_staging[i].Reset();
        g_dx11.depth_staging[i].Reset();
    }
    g_dx11.slots.reset_all();
    g_dx11.color_resolve_tex.Reset();
    g_dx11.out_gray_tex.Reset();
    g_dx11.out_gray_uav.Reset();
    g_dx11.out_rgba_tex.Reset();
    g_dx11.out_rgba_uav.Reset();
    g_dx11.srv_copy_tex.Reset();
    g_dx11.capture_depth_srv.Reset();
    g_dx11.capture_depth_srv_source.Reset();
    g_dx11.capture_post_srv.Reset();
    g_dx11.capture_post_srv_source.Reset();
    g_dx11.clear_snap_tex.Reset();
    g_dx11.capture_context.Reset();
    g_dx11.backbuf_rtvs.clear();
    g_dx11.overlay_cb_valid = false;
    g_dx11.dsv_cache_count = 0;
    g_dx11.known_depth_res.clear();
    g_dx11.width = 0;
    g_dx11.height = 0;
    g_dx11_width.store(0, std::memory_order_relaxed);
    g_dx11_height.store(0, std::memory_order_relaxed);
    g_dx11_vp_epoch.fetch_add(1, std::memory_order_relaxed);
    g_dx11.clear_snap_valid_this_frame = false;
    g_dx11.heuristic = DepthHeuristic{};
    g_dx11.heuristic.begin_frame(g_dx11.frame_idx);
}

bool ensure_pipeline(IDXGISwapChain* swap, const DXGI_SWAP_CHAIN_DESC& scd) {
    if (!g_dx11.device) {
        if (FAILED(swap->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(g_dx11.device.GetAddressOf())))) {
            return false;
        }
        g_dx11.device->GetImmediateContext(g_dx11.ctx.GetAddressOf());
        g_dx11.ctx.As(&g_dx11.ctx1);
        g_dx11_ctx_atomic.store(g_dx11.ctx.Get(), std::memory_order_release);
        g_dx11_pending_draws.store(0, std::memory_order_relaxed);
        g_dx11_has_device.store(true, std::memory_order_release);
        g_dx11_cleanup_done.store(false, std::memory_order_release);
        g_dx11.qpc_freq = qpc_frequency();
        {
            void** live_vt = g_dx11.ctx ? *reinterpret_cast<void***>(g_dx11.ctx.Get()) : nullptr;
            auto is_hooked = [](void* fn, void* const (&arr)[3]) {
                return fn && (fn == arr[0] || fn == arr[1] || fn == arr[2]);
            };
            log_push(g_config_view.get(), "DX11",
                     "Device ready: flags=0x%X fl=0x%X ctx1=%d vt33=%d vt34=%d",
                     g_dx11.device->GetCreationFlags(),
                     static_cast<unsigned>(g_dx11.device->GetFeatureLevel()),
                     g_dx11.ctx1 ? 1 : 0,
                     live_vt && is_hooked(live_vt[33], g_hooked_bind) ? 1 : 0,
                     live_vt && is_hooked(live_vt[34], g_hooked_bind_uav) ? 1 : 0);
        }

        g_dx11.device->CreateComputeShader(g_depth_convert_cs, sizeof(g_depth_convert_cs), nullptr, g_dx11.cs_depth.GetAddressOf());
        g_dx11.device->CreateComputeShader(g_depth_convert_msaa_cs, sizeof(g_depth_convert_msaa_cs), nullptr,
                                          g_dx11.cs_depth_msaa.GetAddressOf());
        g_dx11.device->CreateVertexShader(g_fps_overlay_vs, sizeof(g_fps_overlay_vs), nullptr, g_dx11.vs_overlay.GetAddressOf());
        g_dx11.device->CreatePixelShader(g_fps_overlay_ps, sizeof(g_fps_overlay_ps), nullptr, g_dx11.ps_overlay.GetAddressOf());

        D3D11_BUFFER_DESC cbd{};
        cbd.Usage = D3D11_USAGE_DYNAMIC;
        cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        cbd.ByteWidth = sizeof(DepthConvertParams);
        g_dx11.device->CreateBuffer(&cbd, nullptr, g_dx11.cb_depth.GetAddressOf());
        cbd.ByteWidth = sizeof(OverlayRectCB);
        g_dx11.device->CreateBuffer(&cbd, nullptr, g_dx11.cb_overlay.GetAddressOf());

        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        g_dx11.device->CreateSamplerState(&sd, g_dx11.samp_overlay.GetAddressOf());

        D3D11_BLEND_DESC bd{};
        bd.RenderTarget[0].BlendEnable = TRUE;
        bd.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
        bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
        bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        g_dx11.device->CreateBlendState(&bd, g_dx11.blend_overlay.GetAddressOf());

        D3D11_RASTERIZER_DESC rsd{};
        rsd.FillMode = D3D11_FILL_SOLID;
        rsd.CullMode = D3D11_CULL_NONE;
        g_dx11.device->CreateRasterizerState(&rsd, g_dx11.rs_overlay.GetAddressOf());

        D3D11_DEPTH_STENCIL_DESC dsd{};
        dsd.DepthEnable = FALSE;
        g_dx11.device->CreateDepthStencilState(&dsd, g_dx11.dss_overlay.GetAddressOf());
        g_dx11.initialized = true;
    }

    const uint32_t w = scd.BufferDesc.Width;
    const uint32_t h = scd.BufferDesc.Height;
    if (w == 0 || h == 0) return false;
    const DXGI_FORMAT bb_fmt = strip_srgb(scd.BufferDesc.Format);

    if (g_dx11.width != w || g_dx11.height != h || g_dx11.bb_format != bb_fmt) {
        release_size_dependent();
        g_dx11.width = w;
        g_dx11.height = h;
        g_dx11_width.store(w, std::memory_order_release);
        g_dx11_height.store(h, std::memory_order_release);
        g_dx11.bb_format = bb_fmt;

        D3D11_TEXTURE2D_DESC td{};
        td.Width = w;
        td.Height = h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_UNORDERED_ACCESS;

        td.Format = DXGI_FORMAT_R8_UNORM;
        g_dx11.device->CreateTexture2D(&td, nullptr, g_dx11.out_gray_tex.GetAddressOf());
        if (g_dx11.out_gray_tex) {
            g_dx11.device->CreateUnorderedAccessView(g_dx11.out_gray_tex.Get(), nullptr, g_dx11.out_gray_uav.GetAddressOf());
        }

        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        g_dx11.device->CreateTexture2D(&td, nullptr, g_dx11.out_rgba_tex.GetAddressOf());
        if (g_dx11.out_rgba_tex) {
            g_dx11.device->CreateUnorderedAccessView(g_dx11.out_rgba_tex.Get(), nullptr, g_dx11.out_rgba_uav.GetAddressOf());
        }

        td.Usage = D3D11_USAGE_STAGING;
        td.BindFlags = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        td.Format = bb_fmt;
        for (uint32_t i = 0; i < kStagingSlots; ++i) {
            g_dx11.device->CreateTexture2D(&td, nullptr, g_dx11.color_staging[i].GetAddressOf());
        }
    }
    return true;
}

class StagingMap {
public:
    ~StagingMap() {
        if (texture_) g_dx11.ctx->Unmap(texture_, 0);
    }

    bool try_map(ID3D11Texture2D* texture) {
        if (!texture) return true;
        if (FAILED(g_dx11.ctx->Map(texture, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped_))) return false;
        texture_ = texture;
        return true;
    }

    void copy_to(uint8_t* dst, uint32_t w, uint32_t h, uint32_t bpp, bool unpack_hdr = false) const {
        const size_t stride = static_cast<size_t>(w) * bpp;
        const auto* src = static_cast<const uint8_t*>(mapped_.pData);
        if (!unpack_hdr && mapped_.RowPitch == stride) {
            memcpy_streaming(dst, src, stride * h);
            return;
        }
        for (uint32_t y = 0; y < h; ++y) {
            if (unpack_hdr) unpack_r10g10b10a2_to_bgra(src, dst, w, false);
            else memcpy_streaming(dst, src, stride);
            src += mapped_.RowPitch;
            dst += stride;
        }
    }

private:
    ID3D11Texture2D* texture_ = nullptr;
    D3D11_MAPPED_SUBRESOURCE mapped_{};
};


void ensure_depth_staging(uint32_t slot, uint32_t bpp) {
    if (g_dx11.depth_staging[slot] && g_dx11.depth_staging_bpp[slot] == bpp) return;
    g_dx11.depth_staging[slot].Reset();
    D3D11_TEXTURE2D_DESC td{};
    td.Width = g_dx11.width;
    td.Height = g_dx11.height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_STAGING;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    td.Format = (bpp == 1) ? DXGI_FORMAT_R8_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
    g_dx11.device->CreateTexture2D(&td, nullptr, g_dx11.depth_staging[slot].GetAddressOf());
    g_dx11.depth_staging_bpp[slot] = bpp;
}

void draw_fps_overlay(IDXGISwapChain* swap, double fps, double rec_fps, bool recording, OverlayCorner corner,
                      int64_t now, RecordingActivity activity) {
    ComPtr<ID3D11Texture2D> backbuf;
    if (FAILED(swap->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(backbuf.GetAddressOf())))) return;
    ID3D11RenderTargetView* rtv = nullptr;
    if (auto it = g_dx11.backbuf_rtvs.find(backbuf.Get()); it != g_dx11.backbuf_rtvs.end()) {
        rtv = it->second.Get();
    } else {
        if (g_dx11.backbuf_rtvs.size() >= 8) g_dx11.backbuf_rtvs.clear();
        ComPtr<ID3D11RenderTargetView> created;
        if (FAILED(g_dx11.device->CreateRenderTargetView(backbuf.Get(), nullptr, created.GetAddressOf()))) return;
        rtv = created.Get();
        g_dx11.backbuf_rtvs.emplace(backbuf.Get(), std::move(created));
    }

    const bool text_changed = g_dx11.overlay_cache.update(fps, rec_fps, recording, activity, now, g_dx11.qpc_freq);
    const uint32_t bw = g_dx11.overlay_cache.bw;
    const uint32_t bh = g_dx11.overlay_cache.bh;

    const bool recreated = (!g_dx11.font_tex || g_dx11.font_w != bw || g_dx11.font_h != bh);
    if (recreated) {
        g_dx11.font_tex.Reset();
        g_dx11.font_srv.Reset();
        D3D11_TEXTURE2D_DESC td{};
        td.Width = bw;
        td.Height = bh;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DYNAMIC;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (SUCCEEDED(g_dx11.device->CreateTexture2D(&td, nullptr, g_dx11.font_tex.GetAddressOf()))) {
            g_dx11.device->CreateShaderResourceView(g_dx11.font_tex.Get(), nullptr, g_dx11.font_srv.GetAddressOf());
            g_dx11.font_w = bw;
            g_dx11.font_h = bh;
        }
    }
    if (!g_dx11.font_srv) return;

    D3D11_MAPPED_SUBRESOURCE m{};
    if ((text_changed || recreated) && SUCCEEDED(g_dx11.ctx->Map(g_dx11.font_tex.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        for (uint32_t y = 0; y < bh; ++y) {
            std::memcpy(static_cast<uint8_t*>(m.pData) + y * m.RowPitch,
                        g_dx11.overlay_cache.rgba.data() + y * bw * 4, bw * 4);
        }
        g_dx11.ctx->Unmap(g_dx11.font_tex.Get(), 0);
    }

    if (!g_dx11.overlay_cb_valid || recreated || corner != g_dx11.last_overlay_corner) {
        float ndc_rect[4]{};
        compute_overlay_ndc_rect(bw, bh, g_dx11.width, g_dx11.height, corner, ndc_rect);
        if (SUCCEEDED(g_dx11.ctx->Map(g_dx11.cb_overlay.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            auto* cb = static_cast<OverlayRectCB*>(m.pData);
            std::memcpy(cb->ndc_rect, ndc_rect, sizeof(ndc_rect));
            g_dx11.ctx->Unmap(g_dx11.cb_overlay.Get(), 0);
            g_dx11.last_overlay_corner = corner;
            g_dx11.overlay_cb_valid = true;
        }
    }

    D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(g_dx11.width), static_cast<float>(g_dx11.height), 0.0f, 1.0f};
    ID3D11RenderTargetView* rtvs[] = {rtv};
    ForwardContextCall overlay_context;
    g_dx11.ctx->OMSetRenderTargets(1, rtvs, nullptr);
    g_dx11.ctx->RSSetViewports(1, &vp);
    g_dx11.ctx->RSSetState(g_dx11.rs_overlay.Get());
    g_dx11.ctx->OMSetDepthStencilState(g_dx11.dss_overlay.Get(), 0);
    const float bf[4]{};
    g_dx11.ctx->OMSetBlendState(g_dx11.blend_overlay.Get(), bf, 0xFFFFFFFF);
    g_dx11.ctx->IASetInputLayout(nullptr);
    g_dx11.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g_dx11.ctx->VSSetShader(g_dx11.vs_overlay.Get(), nullptr, 0);
    g_dx11.ctx->VSSetConstantBuffers(0, 1, g_dx11.cb_overlay.GetAddressOf());
    g_dx11.ctx->PSSetShader(g_dx11.ps_overlay.Get(), nullptr, 0);
    g_dx11.ctx->PSSetShaderResources(0, 1, g_dx11.font_srv.GetAddressOf());
    g_dx11.ctx->PSSetSamplers(0, 1, g_dx11.samp_overlay.GetAddressOf());
    g_dx11.ctx->Draw(6, 0);

    // Unbind the backbuffer RTV from capture_context so IDXGISwapChain::ResizeBuffers never sees a lingering ref.
    ID3D11RenderTargetView* null_rtv = nullptr;
    ID3D11ShaderResourceView* null_srv = nullptr;
    g_dx11.ctx->OMSetRenderTargets(1, &null_rtv, nullptr);
    g_dx11.ctx->PSSetShaderResources(0, 1, &null_srv);
}

void flush_pending_slot(SharedConfig* cfg, LONG generation) {
    const uint32_t slot = g_dx11.slots.pick_oldest_pending(generation);
    if (slot >= kStagingSlots) return;

    const auto& meta = g_dx11.slots.slots[slot];
    auto* color = meta.has_color ? g_dx11.color_staging[slot].Get() : nullptr;
    auto* depth = meta.has_depth ? g_dx11.depth_staging[slot].Get() : nullptr;
    const uint32_t w = g_dx11.width, h = g_dx11.height;
    const uint32_t depth_bpp = meta.depth_bpp;
    const bool unpack_hdr = (g_dx11.bb_format == DXGI_FORMAT_R10G10B10A2_UNORM);

    // Map BOTH staging textures before copying either so a busy depth slot never wastes an 8.3 MB color copy.
    const int64_t t_map0 = qpc_now();
    StagingMap m_color, m_depth;
    if (!m_color.try_map(color) || !m_depth.try_map(depth)) {
        g_dx11.perf.flush_map_ticks += qpc_now() - t_map0;
        g_dx11.perf.map_retries++;
        return;
    }
    const int64_t t_copy0 = qpc_now();
    g_dx11.perf.flush_map_ticks += t_copy0 - t_map0;

    if (g_dx11.slots.try_publish_slot(
            slot, g_ipc_ring, cfg, g_dx11.frame_idx, g_dx11.qpc_freq, w, h,
            [&](uint8_t* dst) {
                m_color.copy_to(dst, w, h, 4, unpack_hdr);
                return true;
            },
            [&](uint8_t* dst) {
                m_depth.copy_to(dst, w, h, depth_bpp);
                return true;
            })) {
        g_dx11.perf.flush_copy_ticks += qpc_now() - t_copy0;
        g_dx11.perf.flushes++;
    }
}


class ScopedContextState {
public:
    explicit ScopedContextState(ID3D11DeviceContext1* ctx1) : context_(ctx1) {
        if (!context_) return;
        if (!g_dx11.capture_context) {
            ComPtr<ID3D11Device1> device;
            HRESULT hr = g_dx11.device.As(&device);
            if (SUCCEEDED(hr)) {
                const auto level = g_dx11.device->GetFeatureLevel();
                // D3D11 requires the single-threaded flag to match the device's creation flags,
                // otherwise CreateDeviceContextState fails with E_INVALIDARG (0x80070057).
                const UINT flags = (g_dx11.device->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED)
                                       ? D3D11_1_CREATE_DEVICE_CONTEXT_STATE_SINGLETHREADED
                                       : 0u;
                hr = device->CreateDeviceContextState(flags, &level, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device),
                                                      nullptr, &g_dx11.capture_context);
            }
            if (FAILED(hr)) {
                if (!g_dx11_logged_dcs_fail.exchange(true, std::memory_order_relaxed)) {
                    log_push(g_config_view.get(), "DX11",
                             "CreateDeviceContextState failed: hr=0x%08X dev_flags=0x%X",
                             static_cast<unsigned>(hr), g_dx11.device ? g_dx11.device->GetCreationFlags() : 0u);
                }
                return;
            }
        }
        context_->SwapDeviceContextState(g_dx11.capture_context.Get(), &saved_);
    }

    ~ScopedContextState() {
        if (saved_) context_->SwapDeviceContextState(saved_.Get(), nullptr);
    }

    explicit operator bool() const { return saved_ != nullptr; }

private:
    ID3D11DeviceContext1* context_ = nullptr;
    ComPtr<ID3DDeviceContextState> saved_;
};

void capture_frame(IDXGISwapChain* swap, SharedConfig* cfg, uint32_t write_slot, int64_t now_qpc, bool preview_only,
                   LONG generation) {
    if (!g_dx11.color_staging[write_slot]) return;

    const bool want_depth = (cfg && cfg->depth_enabled != 0);
    const uint32_t mode = cfg ? static_cast<uint32_t>(cfg->depth_mode) : static_cast<uint32_t>(DepthMode::Rgb24Lossless);
    bool captured_depth = false;
    uint32_t depth_bpp = (mode == static_cast<uint32_t>(DepthMode::Gray8)) ? 1u : 4u;
    uint32_t depth_src_w = 0, depth_src_h = 0, depth_src_fmt = 0;
    uint32_t capture_flags = kCaptureFlagNone;
    if (g_dx11.bb_format == DXGI_FORMAT_R10G10B10A2_UNORM || g_dx11.bb_format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
        capture_flags |= kCaptureFlagHdrSwapchain;
    }

    DepthCandidate cand{};
    if (want_depth && g_dx11.cs_depth &&
        select_depth_candidate(g_dx11.heuristic.ranked_candidates(), cfg, g_dx11.depth_sel, cand)) {
        g_dx11.observed_clear_depth = cand.last_clear_depth;
        write_observed_clear_depth(cfg, cand.last_clear_depth);
        ComPtr<ID3D11Texture2D> src_ref;
        ComPtr<ID3D11Texture2D> live_ref;
        bool using_clear_snap = false;
        if (auto it = g_dx11.known_depth_res.find(static_cast<uintptr_t>(cand.key));
            it != g_dx11.known_depth_res.end()) {
            live_ref = it->second;
        }
        if (g_dx11.clear_snap_valid_this_frame && g_dx11.clear_snap_key == cand.key &&
            g_dx11.clear_snap_tex && g_dx11.heuristic.prefer_clear_snap(cand.key)) {
            src_ref = g_dx11.clear_snap_tex;
            using_clear_snap = true;
        } else {
            src_ref = live_ref;
        }
        ID3D11Texture2D* src_tex = src_ref.Get();
        if (src_tex) {
        D3D11_TEXTURE2D_DESC td{};
        src_tex->GetDesc(&td);
        depth_src_w = td.Width;
        depth_src_h = td.Height;
        depth_src_fmt = static_cast<uint32_t>(td.Format);
        if (using_clear_snap) capture_flags |= kCaptureFlagClearSnapUsed;
        if (td.SampleDesc.Count > 1) capture_flags |= kCaptureFlagMsaaDepth;
        if (td.Width != g_dx11.width || td.Height != g_dx11.height) capture_flags |= kCaptureFlagResMismatch;
        const DXGI_FORMAT srv_fmt = to_srv_depth_format(td.Format);
        const bool multisampled = td.SampleDesc.Count > 1;
        auto* shader = multisampled ? g_dx11.cs_depth_msaa.Get() : g_dx11.cs_depth.Get();
        if (srv_fmt != DXGI_FORMAT_UNKNOWN && shader) {
            auto make_sampleable = [&](ID3D11Texture2D* tex) -> ID3D11Texture2D* {
                D3D11_TEXTURE2D_DESC d{};
                tex->GetDesc(&d);
                // Always copy live DSV textures out before SRV sampling inside SwapDeviceContextState:
                // binding an active DSV directly as SRV under a swapped context state can skip NVIDIA
                // Z-decompression and produce tiled corruption (clear_snap_tex has SRV-only bind flags,
                // so it returns directly here and never aliases srv_copy_tex).
                if ((d.BindFlags & D3D11_BIND_DEPTH_STENCIL) == 0 &&
                    (d.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0 &&
                    d.Format == to_typeless_depth(d.Format)) {
                    return tex;
                }
                if (!g_dx11.srv_copy_tex || g_dx11.srv_copy_w != d.Width ||
                    g_dx11.srv_copy_h != d.Height || g_dx11.srv_copy_fmt != d.Format ||
                    g_dx11.srv_copy_samples.Count != d.SampleDesc.Count ||
                    g_dx11.srv_copy_samples.Quality != d.SampleDesc.Quality) {
                    g_dx11.srv_copy_tex.Reset();
                    D3D11_TEXTURE2D_DESC ctd = d;
                    ctd.Format = to_typeless_depth(d.Format);
                    ctd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                    ctd.Usage = D3D11_USAGE_DEFAULT;
                    ctd.CPUAccessFlags = 0;
                    ctd.MiscFlags = 0;
                    if (SUCCEEDED(g_dx11.device->CreateTexture2D(&ctd, nullptr, g_dx11.srv_copy_tex.GetAddressOf()))) {
                        g_dx11.srv_copy_w = d.Width;
                        g_dx11.srv_copy_h = d.Height;
                        g_dx11.srv_copy_fmt = d.Format;
                        g_dx11.srv_copy_samples = d.SampleDesc;
                    }
                }
                if (g_dx11.srv_copy_tex) {
                    g_dx11.ctx->CopyResource(g_dx11.srv_copy_tex.Get(), tex);
                    return g_dx11.srv_copy_tex.Get();
                }
                return tex;
            };
            ID3D11Texture2D* srv_tex = make_sampleable(src_tex);

            D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
            srvd.Format = srv_fmt;
            srvd.ViewDimension = multisampled ? D3D11_SRV_DIMENSION_TEXTURE2DMS : D3D11_SRV_DIMENSION_TEXTURE2D;
            if (!multisampled) srvd.Texture2D.MipLevels = 1;
            HRESULT view_result = S_OK;
            if (!g_dx11.capture_depth_srv || g_dx11.capture_depth_srv_source.Get() != srv_tex ||
                g_dx11.capture_depth_srv_format != srv_fmt) {
                view_result = g_dx11.device->CreateShaderResourceView(srv_tex, &srvd, g_dx11.capture_depth_srv.ReleaseAndGetAddressOf());
                g_dx11.capture_depth_srv_source = SUCCEEDED(view_result) ? srv_tex : nullptr;
                g_dx11.capture_depth_srv_format = srv_fmt;
            }
            bool composite_post = false;
            ID3D11ShaderResourceView* post_srv = g_dx11.capture_depth_srv.Get();
            if (SUCCEEDED(view_result) && using_clear_snap && live_ref &&
                g_dx11.heuristic.draws_after_clear(cand.key) > 0 && std::isfinite(g_dx11.observed_clear_depth)) {
                D3D11_TEXTURE2D_DESC ltd{};
                live_ref->GetDesc(&ltd);
                if (ltd.Width == td.Width && ltd.Height == td.Height && ltd.SampleDesc.Count == td.SampleDesc.Count) {
                    const DXGI_FORMAT post_fmt = to_srv_depth_format(ltd.Format);
                    if (post_fmt != DXGI_FORMAT_UNKNOWN) {
                        ID3D11Texture2D* post_tex = make_sampleable(live_ref.Get());
                        D3D11_SHADER_RESOURCE_VIEW_DESC psrvd = srvd;
                        psrvd.Format = post_fmt;
                        HRESULT pres = S_OK;
                        if (!g_dx11.capture_post_srv || g_dx11.capture_post_srv_source.Get() != post_tex ||
                            g_dx11.capture_post_srv_format != post_fmt) {
                            pres = g_dx11.device->CreateShaderResourceView(post_tex, &psrvd, g_dx11.capture_post_srv.ReleaseAndGetAddressOf());
                            g_dx11.capture_post_srv_source = SUCCEEDED(pres) ? post_tex : nullptr;
                            g_dx11.capture_post_srv_format = post_fmt;
                        }
                        if (SUCCEEDED(pres) && g_dx11.capture_post_srv) {
                            post_srv = g_dx11.capture_post_srv.Get();
                            composite_post = true;
                        }
                    }
                }
            }
            if (SUCCEEDED(view_result)) {
                D3D11_MAPPED_SUBRESOURCE m{};
                if (!g_dx11.cb_depth || FAILED(g_dx11.ctx->Map(g_dx11.cb_depth.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return;
                auto* p = static_cast<DepthConvertParams*>(m.pData);
                *p = make_depth_convert_params(g_dx11.width, g_dx11.height, td.Width, td.Height, mode, cfg, &cand.region,
                                               composite_post, g_dx11.observed_clear_depth);
                g_dx11.ctx->Unmap(g_dx11.cb_depth.Get(), 0);

                g_dx11.ctx->CSSetShader(shader, nullptr, 0);
                g_dx11.ctx->CSSetConstantBuffers(0, 1, g_dx11.cb_depth.GetAddressOf());
                ID3D11ShaderResourceView* srvs[2] = {g_dx11.capture_depth_srv.Get(), post_srv};
                g_dx11.ctx->CSSetShaderResources(0, 2, srvs);
                ID3D11UnorderedAccessView* uavs[] = {g_dx11.out_gray_uav.Get(), g_dx11.out_rgba_uav.Get()};
                g_dx11.ctx->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
                g_dx11.ctx->Dispatch((g_dx11.width + 15) / 16, (g_dx11.height + 15) / 16, 1);

                ID3D11UnorderedAccessView* null_uavs[2]{};
                ID3D11ShaderResourceView* null_srvs[2]{};
                g_dx11.ctx->CSSetUnorderedAccessViews(0, 2, null_uavs, nullptr);
                g_dx11.ctx->CSSetShaderResources(0, 2, null_srvs);

                ensure_depth_staging(write_slot, depth_bpp);
                if (g_dx11.depth_staging[write_slot]) {
                    g_dx11.ctx->CopyResource(g_dx11.depth_staging[write_slot].Get(),
                                             (depth_bpp == 1) ? g_dx11.out_gray_tex.Get() : g_dx11.out_rgba_tex.Get());
                    captured_depth = true;
                }
            }
        }
        }
    }

    if (want_depth && !captured_depth) return;
    const bool capture_color = !preview_only || cfg->preview_pair_generation != generation;
    if (capture_color) {
        ComPtr<ID3D11Texture2D> backbuf;
        if (SUCCEEDED(swap->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(backbuf.GetAddressOf())))) {
            D3D11_TEXTURE2D_DESC bbd{};
            backbuf->GetDesc(&bbd);
            if (bbd.SampleDesc.Count > 1) {
                if (!g_dx11.color_resolve_tex) {
                    D3D11_TEXTURE2D_DESC rtd = bbd;
                    rtd.SampleDesc.Count = 1;
                    rtd.SampleDesc.Quality = 0;
                    rtd.Format = g_dx11.bb_format;
                    rtd.BindFlags = 0;
                    rtd.Usage = D3D11_USAGE_DEFAULT;
                    rtd.MiscFlags = 0;
                    g_dx11.device->CreateTexture2D(&rtd, nullptr, g_dx11.color_resolve_tex.GetAddressOf());
                }
                if (g_dx11.color_resolve_tex) {
                    g_dx11.ctx->ResolveSubresource(g_dx11.color_resolve_tex.Get(), 0, backbuf.Get(), 0, g_dx11.bb_format);
                    backbuf = g_dx11.color_resolve_tex;
                } else return;
            }
            g_dx11.ctx->CopyResource(g_dx11.color_staging[write_slot].Get(), backbuf.Get());
        } else return;
    }

    g_dx11.slots.mark_queued(write_slot, now_qpc, generation, preview_only, mode, capture_color,
                             captured_depth, depth_bpp, g_dx11.bb_format == DXGI_FORMAT_R8G8B8A8_UNORM,
                             g_dx11.frame_idx, depth_src_w, depth_src_h, depth_src_fmt,
                             g_dx11.observed_clear_depth, capture_flags);
}

void on_present_common(IDXGISwapChain* swap, UINT flags) {
    if (flags & DXGI_PRESENT_TEST) return;
    if (unload_requested().load(std::memory_order_acquire)) {
        if (g_dx11_has_device.load(std::memory_order_acquire) &&
            !g_dx11_cleanup_done.load(std::memory_order_acquire)) {
            std::lock_guard lock(g_mutex);
            if (g_dx11.owner == swap) {
                g_dx11_ctx_atomic.store(nullptr, std::memory_order_release);
                g_dx11_pending_draws.store(0, std::memory_order_relaxed);
                release_size_dependent();
                g_dx11 = Dx11State{};
                g_dx11_has_device.store(false, std::memory_order_release);
                g_dx11_cleanup_done.store(true, std::memory_order_release);
            }
        }
        return;
    }
    PresentGuard present_guard;
    if (!present_guard) return;
    {
        ComPtr<ID3D12Device> d12;
        if (SUCCEEDED(swap->GetDevice(IID_PPV_ARGS(&d12)))) {
            dx12_on_present(swap);
            return;
        }
    }
    const int64_t t_plock0 = qpc_now();
    std::lock_guard lock(g_mutex);
    const int64_t t_plock_dt = qpc_now() - t_plock0;
    ensure_ipc_connected(g_config_view, g_ipc_ring);
    SharedConfig* cfg = g_config_view.get();
    const LONG generation = cfg ? cfg->capture_generation : -1;
    DXGI_SWAP_CHAIN_DESC scd{};
    const bool desc_ok = get_swapchain_desc(swap, scd);
    const bool selected = desc_ok && register_and_is_selected_swapchain(cfg, reinterpret_cast<uint64_t>(swap),
                                                                        scd.BufferDesc.Width, scd.BufferDesc.Height, scd.OutputWindow);
    if (selected && g_dx11.owner != swap) {
        g_dx11 = Dx11State{};
        g_dx11_ctx_atomic.store(nullptr, std::memory_order_release);
        g_dx11_pending_draws.store(0, std::memory_order_relaxed);
        g_dx11.owner = swap;
        g_dx11.window = scd.OutputWindow;
    }
    if (selected && g_dx11.owner == swap) g_dx11.perf.plock_ticks += t_plock_dt;
    const bool capture_or_overlay = selected && cfg &&
        (cfg->recording || cfg->preview_enabled || cfg->overlay_enabled);
    if (capture_or_overlay && ensure_pipeline(swap, scd)) {
        const uint32_t pending = g_dx11_pending_draws.exchange(0, std::memory_order_relaxed);
        if (pending > 0 && g_dx11.bound_depth && g_dx11.width > 0) {
            g_dx11.heuristic.record_draws(g_dx11.bound_depth, pending, g_dx11.bound_depth_w, g_dx11.bound_depth_h, g_dx11.width, g_dx11.height);
        }
        int64_t now_qpc = 0;
        const double fps = tick_fps_and_telemetry(cfg, 1, g_dx11.last_qpc, g_dx11.qpc_freq,
                                                  g_dx11.smoothed_fps, g_dx11.depth_sel, now_qpc);

        const bool ipc_active = (cfg && (cfg->recording != 0 || cfg->preview_enabled != 0) && g_ipc_ring.event_handle() != nullptr);
        if (ipc_active) {
            flush_pending_slot(cfg, generation);
        } else {
            g_dx11.slots.reset_all();
        }
        const uint32_t slot = g_dx11.slots.acquire_free_slot();
        const auto decision = decide_capture(cfg, g_ipc_ring, slot < kStagingSlots, now_qpc, g_dx11.qpc_freq, g_dx11.cadence);

        // DX11 CopyResource executes strictly before draw_fps_overlay on the immediate context,
        // so the red recording FPS indicator is safe to display without contaminating RGB.
        const bool draw_overlay = (cfg && cfg->overlay_enabled != 0);
        if (decision.capture_now() || draw_overlay) {
            const int64_t t_dcs0 = qpc_now();
            int64_t t_body_ticks = 0;
            {
                ScopedContextState state(g_dx11.ctx1.Get());
                const int64_t t_body0 = qpc_now();
                if (state) {
                    if (decision.capture_now()) {
                        capture_frame(swap, cfg, slot, now_qpc, decision.is_preview, generation);
                        g_dx11.perf.caps++;
                    }
                    const int64_t t_ovl0 = qpc_now();
                    if (decision.capture_now()) g_dx11.perf.cap_ticks += t_ovl0 - t_body0;
                    if (draw_overlay) {
                        const double rec_fps = static_cast<double>(cfg->actual_rec_fps_x10) / 10.0;
                        draw_fps_overlay(swap, fps, rec_fps, cfg->recording != 0,
                                         static_cast<OverlayCorner>(cfg->overlay_corner), now_qpc,
                                         static_cast<RecordingActivity>(cfg->recording_activity));
                        g_dx11.perf.ovl_ticks += qpc_now() - t_ovl0;
                    }
                }
                t_body_ticks = qpc_now() - t_body0;
            }
            const int64_t t_dcs_total = qpc_now() - t_dcs0;
            if (t_dcs_total > t_body_ticks) g_dx11.perf.dcs_ticks += (t_dcs_total - t_body_ticks);
        }

        g_dx11.frame_idx++;
        g_dx11.dsv_cache_count = 0;
        g_dx11.heuristic.end_frame_prune();
        if (g_dx11.known_depth_res.size() > 8) {
            const auto active = g_dx11.heuristic.ranked_candidates();
            std::erase_if(g_dx11.known_depth_res, [&](const auto& kv) {
                return std::none_of(active.begin(), active.end(),
                                    [&](const auto& c) { return c.key == kv.first; });
            });
        }
        g_dx11.heuristic.begin_frame(g_dx11.frame_idx);
        g_dx11.clear_snap_valid_this_frame = false;
    }
}

void record_present_perf(IDXGISwapChain* swap, int64_t t_opres_start, int64_t t_opres_end) {
    if (unload_requested().load(std::memory_order_acquire)) return;
    std::lock_guard lock(g_mutex);
    if (g_dx11.owner != swap || g_dx11.qpc_freq <= 0) return;
    SharedConfig* cfg = g_config_view.get();
    if (!cfg) return;
    const bool rec = (cfg->recording != 0);
    auto& p = g_dx11.perf;
    if (p.window_start_qpc == 0 || p.was_recording != rec) {
        p = {};
        p.window_start_qpc = t_opres_end;
        p.prev_present_end_qpc = t_opres_end;
        p.was_recording = rec;
        return;
    }
    const int64_t dt = t_opres_end - p.prev_present_end_qpc;
    p.prev_present_end_qpc = t_opres_end;
    p.frame_ticks += dt;
    if (dt > p.max_frame_ticks) p.max_frame_ticks = dt;
    p.opres_ticks += (t_opres_end - t_opres_start);
    p.frames++;

    const int64_t interval = rec ? (g_dx11.qpc_freq * 2) : (g_dx11.qpc_freq * 4);
    const int64_t elapsed = t_opres_end - p.window_start_qpc;
    if (elapsed >= interval && p.frames > 0) {
        const double to_ms = 1000.0 / static_cast<double>(g_dx11.qpc_freq);
        const double inv_f = 1.0 / static_cast<double>(p.frames);
        const double fps = static_cast<double>(p.frames) * static_cast<double>(g_dx11.qpc_freq) / static_cast<double>(elapsed);
        const double avg_dt = p.frame_ticks * to_ms * inv_f;
        const double max_dt = p.max_frame_ticks * to_ms;
        const double opres = p.opres_ticks * to_ms * inv_f;
        const double map_ms = p.flush_map_ticks * to_ms * inv_f;
        const double cp_ms = p.flush_copy_ticks * to_ms * inv_f;
        const double cap_ms = p.cap_ticks * to_ms * inv_f;
        const double ovl_ms = p.ovl_ticks * to_ms * inv_f;
        const double dcs_ms = p.dcs_ticks * to_ms * inv_f;
        const double plk_ms = p.plock_ticks * to_ms * inv_f;
        const double clr_ms = p.clear_ticks * to_ms * inv_f;
        const double game_ms = std::max(0.0, avg_dt - opres - map_ms - cp_ms - cap_ms - ovl_ms - dcs_ms - plk_ms - clr_ms);
        log_push(cfg, "DX11",
                 "Perf(%s): %.1ffps max=%.1fms | oPres=%.2f game=%.2f | map=%.2f(r=%u) cp=%.2f cap=%.2f ovl=%.2f clr=%.2f (c=%u f=%u)",
                 rec ? "rec" : "idle", fps, max_dt, opres, game_ms,
                 map_ms, p.map_retries, cp_ms, cap_ms, ovl_ms, clr_ms, p.caps, p.flushes);
        p = {};
        p.window_start_qpc = t_opres_end;
        p.prev_present_end_qpc = t_opres_end;
        p.was_recording = rec;
    }
}

HRESULT STDMETHODCALLTYPE hkPresent(IDXGISwapChain* swap, UINT sync, UINT flags) {
    DetourScope detour;
    on_present_common(swap, flags);
    const int64_t t0 = qpc_now();
    const HRESULT hr = oPresent(swap, sync, flags);
    if (!(flags & DXGI_PRESENT_TEST)) record_present_perf(swap, t0, qpc_now());
    return hr;
}

HRESULT STDMETHODCALLTYPE hkPresent1(IDXGISwapChain1* swap, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* params) {
    DetourScope detour;
    on_present_common(swap, flags);
    const int64_t t0 = qpc_now();
    const HRESULT hr = oPresent1(swap, sync, flags, params);
    if (!(flags & DXGI_PRESENT_TEST)) record_present_perf(swap, t0, qpc_now());
    return hr;
}

HRESULT STDMETHODCALLTYPE hkResizeBuffers(IDXGISwapChain* swap, UINT count, UINT w, UINT h, DXGI_FORMAT fmt, UINT flags) {
    DetourScope detour;
    if (!unload_requested().load(std::memory_order_acquire)) {
        dx12_on_resize(swap);
        std::lock_guard lock(g_mutex);
        if (g_dx11.owner == swap) release_size_dependent();
    }
    return oResizeBuffers(swap, count, w, h, fmt, flags);
}

HRESULT STDMETHODCALLTYPE hkCreateTexture2D(ID3D11Device* dev, const D3D11_TEXTURE2D_DESC* desc,
                                            const D3D11_SUBRESOURCE_DATA* init, ID3D11Texture2D** out) {
    DetourScope detour;
    if (unload_requested().load(std::memory_order_acquire)) return oCreateTexture2D(dev, desc, init, out);
    D3D11_TEXTURE2D_DESC mod{};
    DXGI_FORMAT orig_fmt = DXGI_FORMAT_UNKNOWN;
    const D3D11_TEXTURE2D_DESC* orig_desc = desc;
    if (desc && (desc->BindFlags & D3D11_BIND_DEPTH_STENCIL) && desc->SampleDesc.Count == 1) {
        const DXGI_FORMAT typeless = to_typeless_depth(desc->Format);
        if (typeless != desc->Format) {
            mod = *desc;
            orig_fmt = desc->Format;
            mod.Format = typeless;
            mod.BindFlags |= D3D11_BIND_SHADER_RESOURCE;
            desc = &mod;
        }
    }
    HRESULT hr = oCreateTexture2D(dev, desc, init, out);
    if (FAILED(hr) && orig_fmt != DXGI_FORMAT_UNKNOWN) {
        orig_fmt = DXGI_FORMAT_UNKNOWN;
        hr = oCreateTexture2D(dev, orig_desc, init, out);
    }
    if (SUCCEEDED(hr) && out && *out && orig_fmt != DXGI_FORMAT_UNKNOWN) {
        (*out)->SetPrivateData(kGuidOrigDepthFmt, sizeof(orig_fmt), &orig_fmt);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE hkCreateDSV(ID3D11Device* dev, ID3D11Resource* res,
                                      const D3D11_DEPTH_STENCIL_VIEW_DESC* desc, ID3D11DepthStencilView** out) {
    DetourScope detour;
    if (unload_requested().load(std::memory_order_acquire)) return oCreateDSV(dev, res, desc, out);
    D3D11_DEPTH_STENCIL_VIEW_DESC mod{};
    if (res && (!desc || desc->Format == DXGI_FORMAT_UNKNOWN)) {
        DXGI_FORMAT orig_fmt = DXGI_FORMAT_UNKNOWN;
        UINT sz = sizeof(orig_fmt);
        if (FAILED(res->GetPrivateData(kGuidOrigDepthFmt, &sz, &orig_fmt)) || sz != sizeof(orig_fmt)) {
            orig_fmt = DXGI_FORMAT_UNKNOWN;
        }
        if (orig_fmt != DXGI_FORMAT_UNKNOWN) {
            if (desc) {
                mod = *desc;
            } else {
                ComPtr<ID3D11Texture2D> tex;
                D3D11_TEXTURE2D_DESC td{};
                if (SUCCEEDED(res->QueryInterface(IID_PPV_ARGS(&tex)))) {
                    tex->GetDesc(&td);
                    if (td.SampleDesc.Count > 1) {
                        mod.ViewDimension = td.ArraySize > 1 ? D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY : D3D11_DSV_DIMENSION_TEXTURE2DMS;
                        if (td.ArraySize > 1) mod.Texture2DMSArray.ArraySize = td.ArraySize;
                    } else if (td.ArraySize > 1) {
                        mod.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DARRAY;
                        mod.Texture2DArray.ArraySize = td.ArraySize;
                    } else {
                        mod.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
                    }
                } else {
                    mod.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
                }
            }
            mod.Format = to_dsv_depth_format(orig_fmt);
            desc = &mod;
        }
    }
    return oCreateDSV(dev, res, desc, out);
}

inline void record_dx11_draw(ID3D11DeviceContext* ctx) {
    if (!g_forwarding_context_call && ctx == g_dx11_ctx_atomic.load(std::memory_order_relaxed)) {
        // Immediate context calls are serialized by D3D11; avoid LOCK XADD on every draw call.
        const uint32_t cur = g_dx11_pending_draws.load(std::memory_order_relaxed);
        if (cur < 100000) g_dx11_pending_draws.store(cur + 1, std::memory_order_relaxed);
    }
}

void flush_dx11_pending_draws_locked() {
    const uint32_t pending = g_dx11_pending_draws.exchange(0, std::memory_order_relaxed);
    if (pending > 0 && g_dx11.bound_depth && g_dx11.width > 0) {
        g_dx11.heuristic.record_draws(g_dx11.bound_depth, pending, g_dx11.bound_depth_w, g_dx11.bound_depth_h,
                                      g_dx11.width, g_dx11.height);
    }
}

template<unsigned variant>
void STDMETHODCALLTYPE hkDrawIndexed(ID3D11DeviceContext* ctx, UINT index_count, UINT start_index, INT base_vertex) {
    DetourScope detour;
    record_dx11_draw(ctx);
    ForwardContextCall forward;
    (variant == 1 ? oProtectedDrawIndexed : oDrawIndexed)(ctx, index_count, start_index, base_vertex);
}

template<unsigned variant>
void STDMETHODCALLTYPE hkDraw(ID3D11DeviceContext* ctx, UINT vertex_count, UINT start_vertex) {
    DetourScope detour;
    record_dx11_draw(ctx);
    ForwardContextCall forward;
    (variant == 1 ? oProtectedDraw : oDraw)(ctx, vertex_count, start_vertex);
}

template<unsigned variant>
void STDMETHODCALLTYPE hkDrawIndexedInstanced(ID3D11DeviceContext* ctx, UINT index_count, UINT instance_count,
                                              UINT start_index, INT base_vertex, UINT start_instance) {
    DetourScope detour;
    record_dx11_draw(ctx);
    ForwardContextCall forward;
    (variant == 1 ? oProtectedDrawIndexedInstanced : oDrawIndexedInstanced)(
        ctx, index_count, instance_count, start_index, base_vertex, start_instance);
}

template<unsigned variant>
void STDMETHODCALLTYPE hkDrawInstanced(ID3D11DeviceContext* ctx, UINT vertex_count, UINT instance_count,
                                       UINT start_vertex, UINT start_instance) {
    DetourScope detour;
    record_dx11_draw(ctx);
    ForwardContextCall forward;
    (variant == 1 ? oProtectedDrawInstanced : oDrawInstanced)(ctx, vertex_count, instance_count, start_vertex, start_instance);
}

template<unsigned variant>
void STDMETHODCALLTYPE hkDrawIndexedInstancedIndirect(ID3D11DeviceContext* ctx, ID3D11Buffer* buf, UINT offset) {
    DetourScope detour;
    record_dx11_draw(ctx);
    ForwardContextCall forward;
    (variant == 1 ? oProtectedDrawIndexedInstancedIndirect : oDrawIndexedInstancedIndirect)(ctx, buf, offset);
}

template<unsigned variant>
void STDMETHODCALLTYPE hkDrawInstancedIndirect(ID3D11DeviceContext* ctx, ID3D11Buffer* buf, UINT offset) {
    DetourScope detour;
    record_dx11_draw(ctx);
    ForwardContextCall forward;
    (variant == 1 ? oProtectedDrawInstancedIndirect : oDrawInstancedIndirect)(ctx, buf, offset);
}

template<unsigned variant>
void STDMETHODCALLTYPE hkExecuteCommandList(ID3D11DeviceContext* ctx, ID3D11CommandList* cmd_list, BOOL restore) {
    DetourScope detour;
    record_dx11_draw(ctx);
    ForwardContextCall forward;
    (variant == 1 ? oProtectedExecuteCommandList : oExecuteCommandList)(ctx, cmd_list, restore);
}

void track_dx11_dsv_bind(ID3D11DeviceContext* ctx, ID3D11DepthStencilView* dsv) {
    if (g_forwarding_context_call || unload_requested().load(std::memory_order_relaxed)) return;
    if (ctx == g_dx11_ctx_atomic.load(std::memory_order_relaxed)) {
        std::lock_guard lock(g_mutex);
        if (ctx != g_dx11.ctx.Get()) return;
        flush_dx11_pending_draws_locked();
        g_dx11.bound_depth = 0;
        g_dx11.bound_depth_w = 0;
        g_dx11.bound_depth_h = 0;
        if (!dsv || g_dx11.width == 0) return;
        for (uint32_t i = 0; i < g_dx11.dsv_cache_count; ++i) {
            if (g_dx11.dsv_cache[i].dsv == dsv) {
                if (!g_dx11.dsv_cache[i].plausible) return;
                g_dx11.bound_depth = g_dx11.dsv_cache[i].key;
                g_dx11.bound_depth_w = g_dx11.dsv_cache[i].width;
                g_dx11.bound_depth_h = g_dx11.dsv_cache[i].height;
                g_dx11.heuristic.record_bind(g_dx11.bound_depth, g_dx11.bound_depth_w, g_dx11.bound_depth_h,
                                             g_dx11.width, g_dx11.height);
                g_dx11.heuristic.set_region(g_dx11.bound_depth, g_dx11.render_region);
                return;
            }
        }
        ComPtr<ID3D11Resource> res;
        dsv->GetResource(res.GetAddressOf());
        ComPtr<ID3D11Texture2D> tex;
        if (res && SUCCEEDED(res.As(&tex))) {
            D3D11_TEXTURE2D_DESC td{};
            tex->GetDesc(&td);
            const uintptr_t key = reinterpret_cast<uintptr_t>(tex.Get());
            const bool plausible = DepthHeuristic::is_plausible_size(td.Width, td.Height, g_dx11.width, g_dx11.height);
            if (g_dx11.dsv_cache_count < std::size(g_dx11.dsv_cache)) {
                g_dx11.dsv_cache[g_dx11.dsv_cache_count++] = {dsv, key, td.Width, td.Height, plausible};
            }
            if (!plausible) return;
            g_dx11.bound_depth = key;
            g_dx11.bound_depth_w = td.Width;
            g_dx11.bound_depth_h = td.Height;
            g_dx11.known_depth_res[key] = tex;
            g_dx11.heuristic.record_bind(key, td.Width, td.Height, g_dx11.width, g_dx11.height);
            g_dx11.heuristic.set_region(key, g_dx11.render_region);
        }
        return;
    }
    // Deferred context fallback: filter out shadow/probe DSVs lock-free before touching g_mutex.
    const uint32_t sw = g_dx11_width.load(std::memory_order_acquire);
    const uint32_t sh = g_dx11_height.load(std::memory_order_acquire);
    if (dsv && sw > 0 && sh > 0 && g_dx11_ctx_atomic.load(std::memory_order_relaxed) != nullptr) {
        ComPtr<ID3D11Resource> res;
        dsv->GetResource(res.GetAddressOf());
        ComPtr<ID3D11Texture2D> tex;
        if (res && SUCCEEDED(res.As(&tex))) {
            D3D11_TEXTURE2D_DESC td{};
            tex->GetDesc(&td);
            if (!DepthHeuristic::is_plausible_size(td.Width, td.Height, sw, sh)) return;
            ComPtr<ID3D11Device> dev;
            ctx->GetDevice(dev.GetAddressOf());
            if (!dev) return;
            std::lock_guard lock(g_mutex);
            if (dev.Get() == g_dx11.device.Get() && g_dx11.width > 0 &&
                DepthHeuristic::is_plausible_size(td.Width, td.Height, g_dx11.width, g_dx11.height)) {
                const uintptr_t key = reinterpret_cast<uintptr_t>(tex.Get());
                g_dx11.known_depth_res[key] = tex;
                g_dx11.heuristic.record_bind(key, td.Width, td.Height, g_dx11.width, g_dx11.height);
            }
        }
    }
}

template<unsigned variant>
void STDMETHODCALLTYPE hkOMSetRenderTargets(ID3D11DeviceContext* ctx, UINT num_rtv,
                                          ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv) {
    DetourScope detour;
    track_dx11_dsv_bind(ctx, dsv);
    ForwardContextCall forward;
    auto original = variant == 2 ? oDeferredOMSetRenderTargets
                  : variant == 1 ? oProtectedOMSetRenderTargets
                                 : oOMSetRenderTargets;
    original(ctx, num_rtv, rtvs, dsv);
}

template<unsigned variant>
void STDMETHODCALLTYPE hkOMSetRenderTargetsAndUAVs(ID3D11DeviceContext* ctx, UINT num_rtv,
                                                   ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv,
                                                   UINT uav_start, UINT num_uav,
                                                   ID3D11UnorderedAccessView* const* uavs, const UINT* uav_init) {
    DetourScope detour;
    if (num_rtv != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL) {
        track_dx11_dsv_bind(ctx, dsv);
    }
    ForwardContextCall forward;
    auto original = variant == 2 ? oDeferredOMSetRenderTargetsAndUAVs
                  : variant == 1 ? oProtectedOMSetRenderTargetsAndUAVs
                                 : oOMSetRenderTargetsAndUAVs;
    original(ctx, num_rtv, rtvs, dsv, uav_start, num_uav, uavs, uav_init);
}

template<unsigned variant>
void STDMETHODCALLTYPE hkRSSetViewports(ID3D11DeviceContext* ctx, UINT count, const D3D11_VIEWPORT* viewports) {
    DetourScope detour;
    // Fast-path skip deferred-context worker threads AND unchanged immediate-context viewports BEFORE touching g_mutex.
    if (!g_forwarding_context_call && ctx == g_dx11_ctx_atomic.load(std::memory_order_relaxed) &&
        !unload_requested().load(std::memory_order_relaxed)) {
        const DepthRegion next = (count >= 1 && viewports)
            ? DepthRegion{viewports[0].TopLeftX, viewports[0].TopLeftY, viewports[0].Width, viewports[0].Height}
            : DepthRegion{};
        const uint32_t epoch = g_dx11_vp_epoch.load(std::memory_order_relaxed);
        thread_local uint32_t tl_epoch = 0;
        thread_local ID3D11DeviceContext* tl_ctx = nullptr;
        thread_local DepthRegion tl_vp{};
        if (tl_epoch != epoch || tl_ctx != ctx ||
            tl_vp.left != next.left || tl_vp.top != next.top ||
            tl_vp.width != next.width || tl_vp.height != next.height) {
            std::lock_guard lock(g_mutex);
            if (ctx == g_dx11.ctx.Get()) {
                g_dx11.render_region = next;
                if (g_dx11.bound_depth) g_dx11.heuristic.set_region(g_dx11.bound_depth, next);
                tl_epoch = epoch;
                tl_ctx = ctx;
                tl_vp = next;
            }
        }
    }
    ForwardContextCall forward;
    auto original = variant == 1 ? oProtectedRSSetViewports : oRSSetViewports;
    original(ctx, count, viewports);
}

template<unsigned variant>
void STDMETHODCALLTYPE hkClearDSV(ID3D11DeviceContext* ctx, ID3D11DepthStencilView* dsv,
                                UINT flags, FLOAT depth, UINT8 stencil) {
    DetourScope detour;
    const uint32_t sw = g_dx11_width.load(std::memory_order_relaxed);
    const uint32_t sh = g_dx11_height.load(std::memory_order_relaxed);
    if (!g_forwarding_context_call && ctx == g_dx11_ctx_atomic.load(std::memory_order_relaxed) &&
        !unload_requested().load(std::memory_order_relaxed) &&
        dsv && (flags & D3D11_CLEAR_DEPTH) && sw > 0 && sh > 0 &&
        g_config_view.get() && g_config_view.get()->depth_enabled) {
        ComPtr<ID3D11Resource> res;
        dsv->GetResource(res.GetAddressOf());
        ComPtr<ID3D11Texture2D> tex;
        if (res && SUCCEEDED(res.As(&tex))) {
            D3D11_TEXTURE2D_DESC td{};
            tex->GetDesc(&td);
            // Skip shadow/probe DSV clears lock-free without touching g_mutex or ranked_candidates().
            if (!DepthHeuristic::is_plausible_size(td.Width, td.Height, sw, sh)) {
                ForwardContextCall forward;
                (variant == 1 ? oProtectedClearDSV : oClearDSV)(ctx, dsv, flags, depth, stencil);
                return;
            }
            std::lock_guard lock(g_mutex);
            flush_dx11_pending_draws_locked();
            const uintptr_t key = reinterpret_cast<uintptr_t>(tex.Get());
            const auto ranked = g_dx11.heuristic.ranked_candidates();
            const uint64_t target_key = active_depth_key_for_clear(ranked, g_dx11.depth_sel);
            const SharedConfig* clr_cfg = g_config_view.get();
            const bool capture_active = clr_cfg && (clr_cfg->recording != 0 || clr_cfg->preview_enabled != 0);
            if (capture_active && target_key == key && g_dx11.heuristic.should_snapshot_before_clear(key, 1) && g_dx11.device) {
                if (g_dx11.clear_snap_tex) {
                    D3D11_TEXTURE2D_DESC snap{};
                    g_dx11.clear_snap_tex->GetDesc(&snap);
                    if (snap.Width != td.Width || snap.Height != td.Height || snap.Format != to_typeless_depth(td.Format) ||
                        snap.MipLevels != td.MipLevels || snap.ArraySize != td.ArraySize ||
                        snap.SampleDesc.Count != td.SampleDesc.Count || snap.SampleDesc.Quality != td.SampleDesc.Quality) {
                        g_dx11.clear_snap_tex.Reset();
                        g_dx11.clear_snap_valid_this_frame = false;
                    }
                }
                if (!g_dx11.clear_snap_tex) {
                    D3D11_TEXTURE2D_DESC std_desc = td;
                    std_desc.Format = to_typeless_depth(td.Format);
                    std_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                    std_desc.Usage = D3D11_USAGE_DEFAULT;
                    std_desc.CPUAccessFlags = 0;
                    std_desc.MiscFlags = 0;
                    g_dx11.device->CreateTexture2D(&std_desc, nullptr, g_dx11.clear_snap_tex.GetAddressOf());
                }
                if (g_dx11.clear_snap_tex) {
                    const int64_t tc0 = qpc_now();
                    ctx->CopyResource(g_dx11.clear_snap_tex.Get(), tex.Get());
                    g_dx11.perf.clear_ticks += qpc_now() - tc0;
                    g_dx11.clear_snap_key = key;
                    g_dx11.clear_snap_valid_this_frame = true;
                }
            }
            g_dx11.heuristic.record_clear(key, td.Width, td.Height, g_dx11.width, g_dx11.height, depth);
        }
    }
    ForwardContextCall forward;
    auto original = variant == 1 ? oProtectedClearDSV : oClearDSV;
    original(ctx, dsv, flags, depth, stencil);
}

inline bool should_suppress_depth_discard(ID3D11DeviceContext1* ctx, ID3D11View* view, const char* op_name) {
    if (!view || g_forwarding_context_call ||
        static_cast<ID3D11DeviceContext*>(ctx) != g_dx11_ctx_atomic.load(std::memory_order_relaxed) ||
        unload_requested().load(std::memory_order_relaxed)) {
        return false;
    }
    const SharedConfig* cfg = g_config_view.get();
    if (!cfg || !cfg->depth_enabled || (!cfg->recording && !cfg->preview_enabled)) return false;
    ComPtr<ID3D11DepthStencilView> dsv;
    if (FAILED(view->QueryInterface(IID_PPV_ARGS(&dsv)))) return false;
    if (!g_dx11_logged_discard.exchange(true, std::memory_order_relaxed)) {
        log_push(g_config_view.get(), "DX11", "Suppressed %s on depth buffer during capture", op_name);
    }
    return true;
}

template<unsigned variant>
void STDMETHODCALLTYPE hkDiscardView(ID3D11DeviceContext1* ctx, ID3D11View* view) {
    DetourScope detour;
    if (should_suppress_depth_discard(ctx, view, "DiscardView")) return;
    ForwardContextCall forward;
    (variant == 1 ? oProtectedDiscardView : oDiscardView)(ctx, view);
}

template<unsigned variant>
void STDMETHODCALLTYPE hkDiscardView1(ID3D11DeviceContext1* ctx, ID3D11View* view,
                                      const D3D11_RECT* rects, UINT num_rects) {
    DetourScope detour;
    if (should_suppress_depth_discard(ctx, view, "DiscardView1")) return;
    ForwardContextCall forward;
    (variant == 1 ? oProtectedDiscardView1 : oDiscardView1)(ctx, view, rects, num_rects);
}

template<unsigned variant>
void STDMETHODCALLTYPE hkDiscardResource(ID3D11DeviceContext1* ctx, ID3D11Resource* res) {
    DetourScope detour;
    const SharedConfig* cfg = g_config_view.get();
    if (res && !g_forwarding_context_call &&
        static_cast<ID3D11DeviceContext*>(ctx) == g_dx11_ctx_atomic.load(std::memory_order_relaxed) &&
        !unload_requested().load(std::memory_order_relaxed) &&
        cfg && cfg->depth_enabled && (cfg->recording || cfg->preview_enabled)) {
        ComPtr<ID3D11Texture2D> tex;
        if (SUCCEEDED(res->QueryInterface(IID_PPV_ARGS(&tex)))) {
            D3D11_TEXTURE2D_DESC td{};
            tex->GetDesc(&td);
            if ((td.BindFlags & D3D11_BIND_DEPTH_STENCIL) != 0) {
                if (!g_dx11_logged_discard.exchange(true, std::memory_order_relaxed)) {
                    log_push(g_config_view.get(), "DX11", "Suppressed DiscardResource on depth buffer during capture");
                }
                return;
            }
        }
    }
    ForwardContextCall forward;
    (variant == 1 ? oProtectedDiscardResource : oDiscardResource)(ctx, res);
}

} // namespace

bool dxgi_swapchain_hooks_installed() {
    return g_dxgi_hooks_installed.load(std::memory_order_acquire);
}

bool install_dxgi_swapchain_hooks(void** swap_vt, bool has_swapchain1) {
    if (!swap_vt) return false;
    std::lock_guard lifecycle(hook_lifecycle_mutex());
    if (g_dxgi_hooks_installed.load(std::memory_order_acquire)) return true;
    MH_CreateHook(swap_vt[8], reinterpret_cast<void*>(hkPresent), reinterpret_cast<void**>(&oPresent));
    MH_CreateHook(swap_vt[13], reinterpret_cast<void*>(hkResizeBuffers), reinterpret_cast<void**>(&oResizeBuffers));
    if (has_swapchain1 && swap_vt[22]) {
        MH_CreateHook(swap_vt[22], reinterpret_cast<void*>(hkPresent1), reinterpret_cast<void**>(&oPresent1));
    }
    const bool ok = (MH_EnableHook(MH_ALL_HOOKS) == MH_OK);
    g_dxgi_hooks_installed.store(ok, std::memory_order_release);
    return ok;
}

bool install_dx11_hooks() {
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"DepthRecDummyDX11";
    RegisterClassExW(&wc);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW, 0, 0, 100, 100, nullptr, nullptr, wc.hInstance, nullptr);

    DXGI_SWAP_CHAIN_DESC scd{};
    scd.BufferCount = 1;
    scd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.OutputWindow = hwnd;
    scd.SampleDesc.Count = 1;
    scd.Windowed = TRUE;

    ComPtr<IDXGISwapChain> swap;
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL fl{};
    const HRESULT hr = D3D11CreateDeviceAndSwapChain(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
        &scd, swap.GetAddressOf(), dev.GetAddressOf(), &fl, ctx.GetAddressOf());

    if (hwnd) DestroyWindow(hwnd);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    if (FAILED(hr)) return false;

    ComPtr<IDXGISwapChain1> swap1;
    const bool has_swap1 = SUCCEEDED(swap.As(&swap1));
    void** swap_vt = has_swap1
        ? *reinterpret_cast<void***>(swap1.Get())
        : *reinterpret_cast<void***>(swap.Get());
    install_dxgi_swapchain_hooks(swap_vt, has_swap1);

    std::lock_guard lifecycle(hook_lifecycle_mutex());
    void** dev_vt = *reinterpret_cast<void***>(dev.Get());
    void** ctx_vt = *reinterpret_cast<void***>(ctx.Get());

    MH_CreateHook(dev_vt[5], reinterpret_cast<void*>(hkCreateTexture2D), reinterpret_cast<void**>(&oCreateTexture2D));
    MH_CreateHook(dev_vt[10], reinterpret_cast<void*>(hkCreateDSV), reinterpret_cast<void**>(&oCreateDSV));
    const auto draw_idx = ctx_vt[12];
    const auto draw = ctx_vt[13];
    const auto draw_idx_inst = ctx_vt[20];
    const auto draw_inst = ctx_vt[21];
    const auto bind = ctx_vt[33];
    const auto bind_uav = ctx_vt[34];
    g_hooked_bind[0] = bind;
    g_hooked_bind_uav[0] = bind_uav;
    const auto draw_idx_ind = ctx_vt[39];
    const auto draw_ind = ctx_vt[40];
    const auto viewport = ctx_vt[44];
    const auto clear = ctx_vt[53];
    const auto exec_cl = ctx_vt[58];
    MH_CreateHook(draw_idx, reinterpret_cast<void*>(hkDrawIndexed<0>), reinterpret_cast<void**>(&oDrawIndexed));
    MH_CreateHook(draw, reinterpret_cast<void*>(hkDraw<0>), reinterpret_cast<void**>(&oDraw));
    MH_CreateHook(draw_idx_inst, reinterpret_cast<void*>(hkDrawIndexedInstanced<0>), reinterpret_cast<void**>(&oDrawIndexedInstanced));
    MH_CreateHook(draw_inst, reinterpret_cast<void*>(hkDrawInstanced<0>), reinterpret_cast<void**>(&oDrawInstanced));
    MH_CreateHook(bind, reinterpret_cast<void*>(hkOMSetRenderTargets<0>), reinterpret_cast<void**>(&oOMSetRenderTargets));
    MH_CreateHook(bind_uav, reinterpret_cast<void*>(hkOMSetRenderTargetsAndUAVs<0>), reinterpret_cast<void**>(&oOMSetRenderTargetsAndUAVs));
    MH_CreateHook(draw_idx_ind, reinterpret_cast<void*>(hkDrawIndexedInstancedIndirect<0>), reinterpret_cast<void**>(&oDrawIndexedInstancedIndirect));
    MH_CreateHook(draw_ind, reinterpret_cast<void*>(hkDrawInstancedIndirect<0>), reinterpret_cast<void**>(&oDrawInstancedIndirect));
    MH_CreateHook(viewport, reinterpret_cast<void*>(hkRSSetViewports<0>), reinterpret_cast<void**>(&oRSSetViewports));
    MH_CreateHook(clear, reinterpret_cast<void*>(hkClearDSV<0>), reinterpret_cast<void**>(&oClearDSV));
    MH_CreateHook(exec_cl, reinterpret_cast<void*>(hkExecuteCommandList<0>), reinterpret_cast<void**>(&oExecuteCommandList));
    ComPtr<ID3D11DeviceContext1> ctx1;
    void* discard_res = nullptr;
    void* discard_view = nullptr;
    void* discard_view1 = nullptr;
    if (SUCCEEDED(ctx.As(&ctx1))) {
        void** ctx1_vt = *reinterpret_cast<void***>(ctx1.Get());
        discard_res = ctx1_vt[117];
        discard_view = ctx1_vt[118];
        discard_view1 = ctx1_vt[133];
        MH_CreateHook(discard_res, reinterpret_cast<void*>(hkDiscardResource<0>), reinterpret_cast<void**>(&oDiscardResource));
        MH_CreateHook(discard_view, reinterpret_cast<void*>(hkDiscardView<0>), reinterpret_cast<void**>(&oDiscardView));
        MH_CreateHook(discard_view1, reinterpret_cast<void*>(hkDiscardView1<0>), reinterpret_cast<void**>(&oDiscardView1));
    }
    ComPtr<ID3D11Multithread> threading;
    if (SUCCEEDED(ctx.As(&threading))) {
        // The runtime can replace these dispatch entries in place.
        const BOOL old = threading->SetMultithreadProtected(TRUE);
        const auto protected_vt = *reinterpret_cast<void***>(ctx.Get());
        if (protected_vt[12] != draw_idx) MH_CreateHook(protected_vt[12], reinterpret_cast<void*>(hkDrawIndexed<1>), reinterpret_cast<void**>(&oProtectedDrawIndexed));
        if (protected_vt[13] != draw) MH_CreateHook(protected_vt[13], reinterpret_cast<void*>(hkDraw<1>), reinterpret_cast<void**>(&oProtectedDraw));
        if (protected_vt[20] != draw_idx_inst) MH_CreateHook(protected_vt[20], reinterpret_cast<void*>(hkDrawIndexedInstanced<1>), reinterpret_cast<void**>(&oProtectedDrawIndexedInstanced));
        if (protected_vt[21] != draw_inst) MH_CreateHook(protected_vt[21], reinterpret_cast<void*>(hkDrawInstanced<1>), reinterpret_cast<void**>(&oProtectedDrawInstanced));
        if (protected_vt[33] != bind) {
            g_hooked_bind[1] = protected_vt[33];
            MH_CreateHook(protected_vt[33], reinterpret_cast<void*>(hkOMSetRenderTargets<1>), reinterpret_cast<void**>(&oProtectedOMSetRenderTargets));
        }
        if (protected_vt[34] != bind_uav) {
            g_hooked_bind_uav[1] = protected_vt[34];
            MH_CreateHook(protected_vt[34], reinterpret_cast<void*>(hkOMSetRenderTargetsAndUAVs<1>), reinterpret_cast<void**>(&oProtectedOMSetRenderTargetsAndUAVs));
        }
        if (protected_vt[39] != draw_idx_ind) MH_CreateHook(protected_vt[39], reinterpret_cast<void*>(hkDrawIndexedInstancedIndirect<1>), reinterpret_cast<void**>(&oProtectedDrawIndexedInstancedIndirect));
        if (protected_vt[40] != draw_ind) MH_CreateHook(protected_vt[40], reinterpret_cast<void*>(hkDrawInstancedIndirect<1>), reinterpret_cast<void**>(&oProtectedDrawInstancedIndirect));
        if (protected_vt[44] != viewport) MH_CreateHook(protected_vt[44], reinterpret_cast<void*>(hkRSSetViewports<1>), reinterpret_cast<void**>(&oProtectedRSSetViewports));
        if (protected_vt[53] != clear) MH_CreateHook(protected_vt[53], reinterpret_cast<void*>(hkClearDSV<1>), reinterpret_cast<void**>(&oProtectedClearDSV));
        if (protected_vt[58] != exec_cl) MH_CreateHook(protected_vt[58], reinterpret_cast<void*>(hkExecuteCommandList<1>), reinterpret_cast<void**>(&oProtectedExecuteCommandList));
        if (ctx1) {
            const auto protected_vt1 = *reinterpret_cast<void***>(ctx1.Get());
            if (protected_vt1[117] != discard_res) MH_CreateHook(protected_vt1[117], reinterpret_cast<void*>(hkDiscardResource<1>), reinterpret_cast<void**>(&oProtectedDiscardResource));
            if (protected_vt1[118] != discard_view) MH_CreateHook(protected_vt1[118], reinterpret_cast<void*>(hkDiscardView<1>), reinterpret_cast<void**>(&oProtectedDiscardView));
            if (protected_vt1[133] != discard_view1) MH_CreateHook(protected_vt1[133], reinterpret_cast<void*>(hkDiscardView1<1>), reinterpret_cast<void**>(&oProtectedDiscardView1));
        }
        threading->SetMultithreadProtected(old);
    }
    ComPtr<ID3D11DeviceContext> deferred_ctx;
    if (SUCCEEDED(dev->CreateDeferredContext(0, deferred_ctx.GetAddressOf())) && deferred_ctx) {
        void** def_vt = *reinterpret_cast<void***>(deferred_ctx.Get());
        if (def_vt[33] != bind) {
            g_hooked_bind[2] = def_vt[33];
            MH_CreateHook(def_vt[33], reinterpret_cast<void*>(hkOMSetRenderTargets<2>), reinterpret_cast<void**>(&oDeferredOMSetRenderTargets));
        }
        if (def_vt[34] != bind_uav) {
            g_hooked_bind_uav[2] = def_vt[34];
            MH_CreateHook(def_vt[34], reinterpret_cast<void*>(hkOMSetRenderTargetsAndUAVs<2>), reinterpret_cast<void**>(&oDeferredOMSetRenderTargetsAndUAVs));
        }
    }
    return MH_EnableHook(MH_ALL_HOOKS) == MH_OK;
}

bool dx11_cleanup_finished() {
    return !g_dx11_has_device.load(std::memory_order_acquire) ||
           g_dx11_cleanup_done.load(std::memory_order_acquire);
}

void remove_dx11_hooks() {
    std::lock_guard lock(g_mutex);
    g_dx11_ctx_atomic.store(nullptr, std::memory_order_release);
    g_dx11_pending_draws.store(0, std::memory_order_relaxed);
    g_dx11_width.store(0, std::memory_order_relaxed);
    g_dx11_height.store(0, std::memory_order_relaxed);
    g_dx11_vp_epoch.fetch_add(1, std::memory_order_relaxed);
    g_dx11_logged_discard.store(false, std::memory_order_relaxed);
    g_dx11_logged_dcs_fail.store(false, std::memory_order_relaxed);
    if (g_dx11_has_device.load(std::memory_order_acquire)) {
        const bool singlethreaded = g_dx11.device &&
            (g_dx11.device->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED) != 0;
        if (!singlethreaded) {
            release_size_dependent();
            g_dx11 = Dx11State{};
        }
        g_dx11_has_device.store(false, std::memory_order_release);
    }
    g_dx11_cleanup_done.store(false, std::memory_order_release);
    g_dxgi_hooks_installed.store(false, std::memory_order_release);
}

} // namespace dr
