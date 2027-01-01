#include "dx12_hook.h"
#include "dx11_hook.h"
#include "slot_ring.h"
#include "fps_overlay_font.h"

#include "depth_convert_cs.h"
#include "depth_convert_msaa_cs.h"
#include "fps_overlay_ps.h"
#include "fps_overlay_vs.h"

#include <MinHook.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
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

struct DsvEntry {
    ComPtr<ID3D12Resource> resource;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
};

// Original function pointers
using PFN_ExecuteCommandLists = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
using PFN_CreateDepthStencilView = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, const D3D12_DEPTH_STENCIL_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using PFN_CopyDescriptors = void(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*, D3D12_DESCRIPTOR_HEAP_TYPE);
using PFN_CopyDescriptorsSimple = void(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_DESCRIPTOR_HEAP_TYPE);
using PFN_RSSetViewports = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_VIEWPORT*);
using PFN_OMSetRenderTargets = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL, const D3D12_CPU_DESCRIPTOR_HANDLE*);
using PFN_ClearDepthStencilView = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CLEAR_FLAGS, FLOAT, UINT8, UINT, const D3D12_RECT*);
using PFN_ResourceBarrier = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_RESOURCE_BARRIER*);
using PFN_CmdClose = HRESULT(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*);
using PFN_DrawInstanced12 = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT, UINT);
using PFN_DrawIndexedInstanced12 = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT, INT, UINT);
using PFN_ExecuteIndirect12 = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12CommandSignature*, UINT, ID3D12Resource*, UINT64, ID3D12Resource*, UINT64);

PFN_ExecuteCommandLists oExecuteCommandLists = nullptr;
PFN_CreateDepthStencilView oCreateDepthStencilView = nullptr;
PFN_CopyDescriptors oCopyDescriptors = nullptr;
PFN_CopyDescriptorsSimple oCopyDescriptorsSimple = nullptr;
PFN_RSSetViewports oRSSetViewports = nullptr;
PFN_OMSetRenderTargets oOMSetRenderTargets = nullptr;
PFN_ClearDepthStencilView oClearDepthStencilView = nullptr;
PFN_ResourceBarrier oResourceBarrier = nullptr;
PFN_CmdClose oCmdClose = nullptr;
PFN_DrawInstanced12 oDrawInstanced12 = nullptr;
PFN_DrawIndexedInstanced12 oDrawIndexedInstanced12 = nullptr;
PFN_ExecuteIndirect12 oExecuteIndirect12 = nullptr;

struct BoundDepthInfo {
    uintptr_t key = 0;
    uint32_t width = 0;
    uint32_t height = 0;
};

thread_local bool g_in_dx12_internal = false;
thread_local ID3D12GraphicsCommandList* g_tl_draw_cmd = nullptr;
thread_local uint32_t g_tl_draw_count = 0;

struct PendingBarrier {
    ID3D12Resource* res = nullptr;
    D3D12_RESOURCE_STATES state_after = D3D12_RESOURCE_STATE_COMMON;
    uint32_t width = 0;
    uint32_t height = 0;
    bool is_depth_write = false;
};

struct PendingDepthOp {
    uintptr_t key = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t count = 0; // 0 = bind-only or clear; >0 = draw count
    bool is_clear = false;
    bool snapped = false;
    DepthRegion region{};
    float clear_depth = std::numeric_limits<float>::quiet_NaN();
};

// Lock order: g_mutex -> g_track_mutex (never reverse).
// All tracking maps below and g_dx12.heuristic are guarded exclusively by g_track_mutex.
std::recursive_mutex g_mutex;
std::mutex g_track_mutex;
std::atomic<uint32_t> g_atomic_width{0};
std::atomic<uint32_t> g_atomic_height{0};
// Intentionally heap-allocated so CRT static destructors never call ComPtr::Release()
// into torn-down D3D12/driver heaps during ExitProcess (LdrShutdownProcess).
// Explicit detach still releases every ComPtr cleanly in remove_dx12_hooks().
auto& g_dsv_map = *new std::unordered_map<SIZE_T, DsvEntry>();
auto& g_res_state = *new std::unordered_map<ID3D12Resource*, D3D12_RESOURCE_STATES>();
auto& g_known_depth_res = *new std::unordered_map<uintptr_t, ComPtr<ID3D12Resource>>();
auto& g_cmdlist_barriers = *new std::unordered_map<ID3D12CommandList*, std::vector<PendingBarrier>>();
auto& g_cmdlist_depth_ops = *new std::unordered_map<ID3D12CommandList*, std::vector<PendingDepthOp>>();
auto& g_cmdlist_viewports = *new std::unordered_map<ID3D12GraphicsCommandList*, DepthRegion>();
auto& g_cmdlist_bound_depth = *new std::unordered_map<ID3D12GraphicsCommandList*, BoundDepthInfo>();

struct Dx12State {
    IDXGISwapChain* owner = nullptr;
    bool initialized = false;
    uint32_t width = 0;
    uint32_t height = 0;
    DXGI_FORMAT bb_format = DXGI_FORMAT_UNKNOWN;
    uint64_t frame_idx = 0;
    int64_t qpc_freq = 0;
    int64_t last_qpc = 0;
    double smoothed_fps = 0.0;
    DepthSelection depth_sel;

    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> cmd_queue;
    ComPtr<ID3D12CommandAllocator> cmd_alloc[kStagingSlots];
    ComPtr<ID3D12GraphicsCommandList> cmd_list;
    ComPtr<ID3D12Fence> fence;
    HANDLE fence_event = nullptr;
    uint64_t next_fence_val = 1;
    uint64_t slot_fence_val[kStagingSlots]{};

    // Compute pipeline (depth conversion)
    ComPtr<ID3D12RootSignature> cs_root_sig;
    ComPtr<ID3D12PipelineState> cs_pso;
    ComPtr<ID3D12PipelineState> cs_pso_msaa;
    ComPtr<ID3D12DescriptorHeap> cs_heap; // 4 descriptors per slot: t0, t1, u0, u1
    uint32_t srv_uav_inc = 0;

    ComPtr<ID3D12Resource> out_gray_tex;
    ComPtr<ID3D12Resource> out_rgba_tex;

    // Copy targets for depth & post-clear depth per slot (avoids DENY_SHADER_RESOURCE / in-flight races)
    ComPtr<ID3D12Resource> srv_copy_tex[kStagingSlots];
    uint32_t srv_copy_w[kStagingSlots]{};
    uint32_t srv_copy_h[kStagingSlots]{};
    uint32_t srv_copy_samples[kStagingSlots]{};
    DXGI_FORMAT srv_copy_fmt[kStagingSlots]{};
    ComPtr<ID3D12Resource> post_copy_tex[kStagingSlots];
    uint32_t post_copy_w[kStagingSlots]{};
    uint32_t post_copy_h[kStagingSlots]{};
    uint32_t post_copy_samples[kStagingSlots]{};
    DXGI_FORMAT post_copy_fmt[kStagingSlots]{};

    // Copy-before-clear snapshot
    ComPtr<ID3D12Resource> clear_snap_tex;
    uintptr_t clear_snap_key = 0;
    bool clear_snap_valid_this_frame = false;
    float observed_clear_depth = std::numeric_limits<float>::quiet_NaN();

    // 3-slot readback ring
    ComPtr<ID3D12Resource> color_readback[kStagingSlots];
    uint32_t color_row_pitch = 0;
    ComPtr<ID3D12Resource> depth_readback[kStagingSlots];
    uint32_t depth_readback_bpp[kStagingSlots]{};
    uint32_t depth_row_pitch[kStagingSlots]{};
    CaptureSlotTracker<kStagingSlots> slots;
    CaptureCadence cadence;

    // FPS overlay graphics pipeline (per-slot font resources so uploads never stall on other in-flight slots)
    ComPtr<ID3D12RootSignature> gfx_root_sig;
    ComPtr<ID3D12PipelineState> gfx_pso;
    DXGI_FORMAT gfx_pso_format = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D12DescriptorHeap> gfx_srv_heap; // kStagingSlots descriptors: one t0 (font) per slot
    ComPtr<ID3D12DescriptorHeap> rtv_heap;     // 1 descriptor: backbuffer RTV
    ComPtr<ID3D12Resource> font_tex[kStagingSlots];
    ComPtr<ID3D12Resource> font_upload_buf[kStagingSlots];
    uint32_t font_w[kStagingSlots]{};
    uint32_t font_h[kStagingSlots]{};
    uint32_t font_row_pitch[kStagingSlots]{};
    uint64_t font_ver[kStagingSlots]{};
    uint64_t overlay_ver = 0;
    OverlayBitmapCache overlay_cache;

    // Deferred release queue per slot (freed once slot_fence_val[s] completes on the GPU).
    std::vector<ComPtr<ID3D12Resource>> retired[kStagingSlots];
    uint32_t last_submitted_slot = 0;

    DepthHeuristic heuristic;
};

Dx12State& g_dx12 = *new Dx12State();

void wait_fence_value(uint64_t val) {
    if (!g_dx12.fence || !g_dx12.fence_event || val == 0) return;
    if (g_dx12.fence->GetCompletedValue() < val) {
        g_dx12.fence->SetEventOnCompletion(val, g_dx12.fence_event);
        WaitForSingleObject(g_dx12.fence_event, INFINITE);
    }
}

void wait_gpu_idle() {
    if (!g_dx12.cmd_queue || !g_dx12.fence) return;
    const uint64_t val = g_dx12.next_fence_val++;
    if (SUCCEEDED(g_dx12.cmd_queue->Signal(g_dx12.fence.Get(), val))) {
        wait_fence_value(val);
    }
}

void release_size_dependent() {
    g_dx12.slots.reset_all();
    for (uint32_t i = 0; i < kStagingSlots; ++i) {
        g_dx12.color_readback[i].Reset();
        g_dx12.depth_readback[i].Reset();
        g_dx12.slot_fence_val[i] = 0;
        g_dx12.depth_readback_bpp[i] = 0;
        g_dx12.depth_row_pitch[i] = 0;
        g_dx12.srv_copy_tex[i].Reset();
        g_dx12.srv_copy_w[i] = 0;
        g_dx12.srv_copy_h[i] = 0;
        g_dx12.srv_copy_samples[i] = 0;
        g_dx12.srv_copy_fmt[i] = DXGI_FORMAT_UNKNOWN;
        g_dx12.post_copy_tex[i].Reset();
        g_dx12.post_copy_w[i] = 0;
        g_dx12.post_copy_h[i] = 0;
        g_dx12.post_copy_samples[i] = 0;
        g_dx12.post_copy_fmt[i] = DXGI_FORMAT_UNKNOWN;
        g_dx12.retired[i].clear();
    }
    g_dx12.out_gray_tex.Reset();
    g_dx12.out_rgba_tex.Reset();
    g_dx12.clear_snap_tex.Reset();
    g_dx12.width = 0;
    g_dx12.height = 0;
    g_atomic_width.store(0, std::memory_order_release);
    g_atomic_height.store(0, std::memory_order_release);
    g_dx12.bb_format = DXGI_FORMAT_UNKNOWN;
}

D3D12_RESOURCE_BARRIER make_transition(ID3D12Resource* res, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = res;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    return b;
}

ComPtr<ID3D12Resource> create_default_tex(ID3D12Device* dev, uint32_t w, uint32_t h, DXGI_FORMAT fmt,
                                          D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES init_state,
                                          UINT samples = 1) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = w;
    rd.Height = h;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = fmt;
    rd.SampleDesc.Count = samples;
    rd.Flags = flags;
    ComPtr<ID3D12Resource> res;
    dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, init_state, nullptr, IID_PPV_ARGS(&res));
    return res;
}

ComPtr<ID3D12Resource> create_buffer(ID3D12Device* dev, uint64_t bytes, D3D12_HEAP_TYPE heap_type, D3D12_RESOURCE_STATES init_state) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = heap_type;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = bytes;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> res;
    dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, init_state, nullptr, IID_PPV_ARGS(&res));
    return res;
}

bool create_root_sigs_and_psos(DXGI_FORMAT bb_fmt) {
    auto* dev = g_dx12.device.Get();
    if (!g_dx12.cs_root_sig) {
        D3D12_DESCRIPTOR_RANGE srv_range{};
        srv_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srv_range.NumDescriptors = 2;
        srv_range.BaseShaderRegister = 0;

        D3D12_DESCRIPTOR_RANGE uav_range{};
        uav_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        uav_range.NumDescriptors = 2;
        uav_range.BaseShaderRegister = 0;

        D3D12_ROOT_PARAMETER params[3]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.ShaderRegister = 0;
        params[0].Constants.Num32BitValues = sizeof(DepthConvertParams) / 4;

        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable.NumDescriptorRanges = 1;
        params[1].DescriptorTable.pDescriptorRanges = &srv_range;

        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[2].DescriptorTable.NumDescriptorRanges = 1;
        params[2].DescriptorTable.pDescriptorRanges = &uav_range;

        D3D12_ROOT_SIGNATURE_DESC rsd{};
        rsd.NumParameters = 3;
        rsd.pParameters = params;
        ComPtr<ID3DBlob> sig, err;
        if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err))) return false;
        if (FAILED(dev->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&g_dx12.cs_root_sig)))) return false;

        D3D12_COMPUTE_PIPELINE_STATE_DESC cpd{};
        cpd.pRootSignature = g_dx12.cs_root_sig.Get();
        cpd.CS = {g_depth_convert_cs, sizeof(g_depth_convert_cs)};
        if (FAILED(dev->CreateComputePipelineState(&cpd, IID_PPV_ARGS(&g_dx12.cs_pso)))) return false;

        cpd.CS = {g_depth_convert_msaa_cs, sizeof(g_depth_convert_msaa_cs)};
        if (FAILED(dev->CreateComputePipelineState(&cpd, IID_PPV_ARGS(&g_dx12.cs_pso_msaa)))) return false;
    }

    if (!g_dx12.gfx_root_sig) {
        D3D12_DESCRIPTOR_RANGE srv_range{};
        srv_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srv_range.NumDescriptors = 1;
        srv_range.BaseShaderRegister = 0;

        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.ShaderRegister = 0;
        params[0].Constants.Num32BitValues = 4;
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;

        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable.NumDescriptorRanges = 1;
        params[1].DescriptorTable.pDescriptorRanges = &srv_range;
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_STATIC_SAMPLER_DESC samp{};
        samp.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
        samp.AddressU = samp.AddressV = samp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samp.ShaderRegister = 0;
        samp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_ROOT_SIGNATURE_DESC rsd{};
        rsd.NumParameters = 2;
        rsd.pParameters = params;
        rsd.NumStaticSamplers = 1;
        rsd.pStaticSamplers = &samp;
        ComPtr<ID3DBlob> sig, err;
        if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err))) return false;
        if (FAILED(dev->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&g_dx12.gfx_root_sig)))) return false;
    }

    if (!g_dx12.gfx_pso || g_dx12.gfx_pso_format != bb_fmt) {
        g_dx12.gfx_pso.Reset();
        D3D12_GRAPHICS_PIPELINE_STATE_DESC gpd{};
        gpd.pRootSignature = g_dx12.gfx_root_sig.Get();
        gpd.VS = {g_fps_overlay_vs, sizeof(g_fps_overlay_vs)};
        gpd.PS = {g_fps_overlay_ps, sizeof(g_fps_overlay_ps)};
        gpd.BlendState.RenderTarget[0].BlendEnable = TRUE;
        gpd.BlendState.RenderTarget[0].SrcBlend = D3D12_BLEND_SRC_ALPHA;
        gpd.BlendState.RenderTarget[0].DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
        gpd.BlendState.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
        gpd.BlendState.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ONE;
        gpd.BlendState.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_ZERO;
        gpd.BlendState.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
        gpd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        gpd.SampleMask = UINT_MAX;
        gpd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        gpd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        gpd.DepthStencilState.DepthEnable = FALSE;
        gpd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        gpd.NumRenderTargets = 1;
        gpd.RTVFormats[0] = bb_fmt;
        gpd.SampleDesc.Count = 1;
        if (SUCCEEDED(dev->CreateGraphicsPipelineState(&gpd, IID_PPV_ARGS(&g_dx12.gfx_pso)))) {
            g_dx12.gfx_pso_format = bb_fmt;
        }
    }
    return g_dx12.cs_pso && g_dx12.gfx_pso;
}

bool ensure_pipeline(IDXGISwapChain* swap) {
    DXGI_SWAP_CHAIN_DESC scd{};
    if (!get_swapchain_desc(swap, scd)) return false;
    const uint32_t w = scd.BufferDesc.Width;
    const uint32_t h = scd.BufferDesc.Height;
    if (w == 0 || h == 0) return false;
    const DXGI_FORMAT bb_fmt = strip_srgb(scd.BufferDesc.Format);

    if (!g_dx12.device) {
        if (FAILED(swap->GetDevice(IID_PPV_ARGS(&g_dx12.device)))) return false;
        g_dx12.qpc_freq = qpc_frequency();
        g_dx12.srv_uav_inc = g_dx12.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

        for (uint32_t i = 0; i < kStagingSlots; ++i) {
            if (FAILED(g_dx12.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_dx12.cmd_alloc[i])))) return false;
        }
        if (FAILED(g_dx12.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_dx12.cmd_alloc[0].Get(), nullptr, IID_PPV_ARGS(&g_dx12.cmd_list)))) return false;
        g_dx12.cmd_list->Close();

        if (FAILED(g_dx12.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_dx12.fence)))) return false;
        g_dx12.fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);

        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.NumDescriptors = kStagingSlots * 4;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(g_dx12.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_dx12.cs_heap)))) return false;

        hd.NumDescriptors = kStagingSlots;
        if (FAILED(g_dx12.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_dx12.gfx_srv_heap)))) return false;

        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        hd.NumDescriptors = 1;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        if (FAILED(g_dx12.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_dx12.rtv_heap)))) return false;

        g_dx12.initialized = true;
    }

    if (!create_root_sigs_and_psos(bb_fmt)) return false;

    if (g_dx12.width != w || g_dx12.height != h || g_dx12.bb_format != bb_fmt) {
        for (const uint64_t fence : g_dx12.slot_fence_val) {
            if (g_dx12.fence->GetCompletedValue() < fence) return false;
        }
        release_size_dependent();
        g_dx12.width = w;
        g_dx12.height = h;
        g_atomic_width.store(w, std::memory_order_release);
        g_atomic_height.store(h, std::memory_order_release);
        g_dx12.bb_format = bb_fmt;

        g_dx12.out_gray_tex = create_default_tex(g_dx12.device.Get(), w, h, DXGI_FORMAT_R8_UNORM,
                                                 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        g_dx12.out_rgba_tex = create_default_tex(g_dx12.device.Get(), w, h, DXGI_FORMAT_R8G8B8A8_UNORM,
                                                 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

        const auto base_cpu = g_dx12.cs_heap->GetCPUDescriptorHandleForHeapStart();
        for (uint32_t s = 0; s < kStagingSlots; ++s) {
            if (g_dx12.out_gray_tex) {
                D3D12_UNORDERED_ACCESS_VIEW_DESC uavd{};
                uavd.Format = DXGI_FORMAT_R8_UNORM;
                uavd.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
                D3D12_CPU_DESCRIPTOR_HANDLE h_uav{base_cpu.ptr + (s * 4 + 2) * g_dx12.srv_uav_inc};
                g_dx12.device->CreateUnorderedAccessView(g_dx12.out_gray_tex.Get(), nullptr, &uavd, h_uav);
            }
            if (g_dx12.out_rgba_tex) {
                D3D12_UNORDERED_ACCESS_VIEW_DESC uavd{};
                uavd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                uavd.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
                D3D12_CPU_DESCRIPTOR_HANDLE h_uav{base_cpu.ptr + (s * 4 + 3) * g_dx12.srv_uav_inc};
                g_dx12.device->CreateUnorderedAccessView(g_dx12.out_rgba_tex.Get(), nullptr, &uavd, h_uav);
            }
        }

        D3D12_RESOURCE_DESC bbd{};
        bbd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        bbd.Width = w;
        bbd.Height = h;
        bbd.DepthOrArraySize = 1;
        bbd.MipLevels = 1;
        bbd.Format = bb_fmt;
        bbd.SampleDesc.Count = 1;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        UINT64 total_bytes = 0;
        g_dx12.device->GetCopyableFootprints(&bbd, 0, 1, 0, &fp, nullptr, nullptr, &total_bytes);
        g_dx12.color_row_pitch = fp.Footprint.RowPitch;
        for (uint32_t i = 0; i < kStagingSlots; ++i) {
            g_dx12.color_readback[i] = create_buffer(g_dx12.device.Get(), total_bytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
        }
    }
    return true;
}

void ensure_depth_readback(uint32_t slot, uint32_t bpp) {
    if (g_dx12.depth_readback[slot] && g_dx12.depth_readback_bpp[slot] == bpp) return;
    g_dx12.depth_readback[slot].Reset();
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = g_dx12.width;
    rd.Height = g_dx12.height;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = (bpp == 1) ? DXGI_FORMAT_R8_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
    rd.SampleDesc.Count = 1;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT64 total_bytes = 0;
    g_dx12.device->GetCopyableFootprints(&rd, 0, 1, 0, &fp, nullptr, nullptr, &total_bytes);
    g_dx12.depth_readback[slot] = create_buffer(g_dx12.device.Get(), total_bytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    g_dx12.depth_readback_bpp[slot] = bpp;
    g_dx12.depth_row_pitch[slot] = fp.Footprint.RowPitch;
}

bool copy_readback_tight_to(ID3D12Resource* buf, uint32_t w, uint32_t h, uint32_t bpp, uint32_t row_pitch,
                            uint8_t* dst, bool unpack_hdr = false) {
    void* mapped = nullptr;
    if (FAILED(buf->Map(0, nullptr, &mapped)) || !mapped) return false;
    const uint32_t row_bytes = w * bpp;
    const size_t total = static_cast<size_t>(row_bytes) * h;
    if (!unpack_hdr && row_pitch == row_bytes) {
        memcpy_streaming(dst, static_cast<const uint8_t*>(mapped), total);
    } else {
        const auto* src = static_cast<const uint8_t*>(mapped);
        for (uint32_t y = 0; y < h; ++y) {
            if (unpack_hdr) unpack_r10g10b10a2_to_bgra(src + static_cast<size_t>(y) * row_pitch,
                                                      dst + static_cast<size_t>(y) * row_bytes, w, false);
            else memcpy_streaming(dst + static_cast<size_t>(y) * row_bytes,
                                  src + static_cast<size_t>(y) * row_pitch, row_bytes);
        }
    }
    D3D12_RANGE empty{0, 0};
    buf->Unmap(0, &empty);
    return true;
}

void copy_tex_to_readback(ID3D12GraphicsCommandList* cl, ID3D12Resource* src_tex, ID3D12Resource* dst_buf,
                          uint32_t w, uint32_t h, DXGI_FORMAT fmt, uint32_t row_pitch) {
    D3D12_TEXTURE_COPY_LOCATION src_loc{};
    src_loc.pResource = src_tex;
    src_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;

    D3D12_TEXTURE_COPY_LOCATION dst_loc{};
    dst_loc.pResource = dst_buf;
    dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst_loc.PlacedFootprint.Footprint.Format = fmt;
    dst_loc.PlacedFootprint.Footprint.Width = w;
    dst_loc.PlacedFootprint.Footprint.Height = h;
    dst_loc.PlacedFootprint.Footprint.Depth = 1;
    dst_loc.PlacedFootprint.Footprint.RowPitch = row_pitch;

    cl->CopyTextureRegion(&dst_loc, 0, 0, 0, &src_loc, nullptr);
}

void record_capture_commands(ID3D12GraphicsCommandList* cl, ID3D12Resource* backbuf, uint32_t write_slot,
                             SharedConfig* cfg, int64_t now_qpc, bool preview_only, LONG generation) {
    const bool want_depth = (cfg && cfg->depth_enabled != 0);
    const uint32_t mode = cfg ? static_cast<uint32_t>(cfg->depth_mode) : static_cast<uint32_t>(DepthMode::Rgb24Lossless);
    bool captured_depth = false;
    uint32_t depth_src_w = 0, depth_src_h = 0, depth_src_fmt = 0;
    uint32_t capture_flags = kCaptureFlagNone;
    if (g_dx12.bb_format == DXGI_FORMAT_R10G10B10A2_UNORM || g_dx12.bb_format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
        capture_flags |= kCaptureFlagHdrSwapchain;
    }

    std::vector<DepthCandidate> ranked;
    {
        std::lock_guard tlock(g_track_mutex);
        ranked = g_dx12.heuristic.ranked_candidates();
    }
    DepthCandidate cand{};
    const bool has_cand = select_depth_candidate(ranked, cfg, g_dx12.depth_sel, cand);

    if (want_depth && has_cand && g_dx12.cs_pso) {
        g_dx12.observed_clear_depth = cand.last_clear_depth;
        write_observed_clear_depth(cfg, cand.last_clear_depth);
        ComPtr<ID3D12Resource> src_tex_ref;
        {
            std::lock_guard tlock(g_track_mutex);
            auto it = g_known_depth_res.find(cand.key);
            if (it != g_known_depth_res.end()) src_tex_ref = it->second;
        }
        ID3D12Resource* src_tex = src_tex_ref.Get();
        bool using_snap = false;
        bool prefer_snap = false;
        {
            std::lock_guard tlock(g_track_mutex);
            if (g_dx12.clear_snap_valid_this_frame && g_dx12.clear_snap_key == cand.key && g_dx12.clear_snap_tex) {
                prefer_snap = g_dx12.heuristic.prefer_clear_snap(cand.key);
            }
        }
        if (prefer_snap) {
            src_tex = g_dx12.clear_snap_tex.Get();
            using_snap = true;
        }

        if (src_tex) {
            const D3D12_RESOURCE_DESC td = src_tex->GetDesc();
            depth_src_w = static_cast<uint32_t>(td.Width);
            depth_src_h = td.Height;
            depth_src_fmt = static_cast<uint32_t>(td.Format);
            if (using_snap) capture_flags |= kCaptureFlagClearSnapUsed;
            if (td.SampleDesc.Count > 1) capture_flags |= kCaptureFlagMsaaDepth;
            if (depth_src_w != g_dx12.width || depth_src_h != g_dx12.height) capture_flags |= kCaptureFlagResMismatch;
            const DXGI_FORMAT srv_fmt = to_srv_depth_format(td.Format);
            const bool multisampled = td.SampleDesc.Count > 1;
            ID3D12PipelineState* pso = (multisampled && g_dx12.cs_pso_msaa) ? g_dx12.cs_pso_msaa.Get() : g_dx12.cs_pso.Get();
            if (srv_fmt != DXGI_FORMAT_UNKNOWN && pso) {
                auto& slot_copy = g_dx12.srv_copy_tex[write_slot];
                if (!slot_copy || g_dx12.srv_copy_w[write_slot] != static_cast<uint32_t>(td.Width) ||
                    g_dx12.srv_copy_h[write_slot] != td.Height || g_dx12.srv_copy_samples[write_slot] != td.SampleDesc.Count ||
                    g_dx12.srv_copy_fmt[write_slot] != td.Format) {
                    slot_copy = create_default_tex(
                        g_dx12.device.Get(), static_cast<uint32_t>(td.Width), td.Height,
                        to_typeless_depth(td.Format), D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST,
                        td.SampleDesc.Count);
                    if (slot_copy) {
                        g_dx12.srv_copy_w[write_slot] = static_cast<uint32_t>(td.Width);
                        g_dx12.srv_copy_h[write_slot] = td.Height;
                        g_dx12.srv_copy_samples[write_slot] = td.SampleDesc.Count;
                        g_dx12.srv_copy_fmt[write_slot] = td.Format;
                    }
                } else {
                    D3D12_RESOURCE_BARRIER b2 = make_transition(slot_copy.Get(),
                                                                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                                                D3D12_RESOURCE_STATE_COPY_DEST);
                    cl->ResourceBarrier(1, &b2);
                }

                if (slot_copy) {
                    D3D12_RESOURCE_STATES src_orig_state = D3D12_RESOURCE_STATE_DEPTH_WRITE;
                    if (using_snap) {
                        src_orig_state = D3D12_RESOURCE_STATE_COPY_DEST;
                    } else {
                        std::lock_guard tlock(g_track_mutex);
                        auto it_s = g_res_state.find(src_tex);
                        if (it_s != g_res_state.end()) src_orig_state = it_s->second;
                    }
                    if (!using_snap) {
                        if (src_orig_state != D3D12_RESOURCE_STATE_COPY_SOURCE) {
                            D3D12_RESOURCE_BARRIER b_src = make_transition(src_tex, src_orig_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
                            cl->ResourceBarrier(1, &b_src);
                        }
                    } else {
                        D3D12_RESOURCE_BARRIER b_src = make_transition(src_tex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
                        cl->ResourceBarrier(1, &b_src);
                    }

                    D3D12_TEXTURE_COPY_LOCATION copy_dst{};
                    copy_dst.pResource = slot_copy.Get();
                    copy_dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    copy_dst.SubresourceIndex = 0;

                    D3D12_TEXTURE_COPY_LOCATION copy_src{};
                    copy_src.pResource = src_tex;
                    copy_src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    copy_src.SubresourceIndex = 0;

                    cl->CopyTextureRegion(&copy_dst, 0, 0, 0, &copy_src, nullptr);

                    if (!using_snap && src_orig_state != D3D12_RESOURCE_STATE_COPY_SOURCE) {
                        D3D12_RESOURCE_BARRIER restore[2]{
                            make_transition(src_tex, D3D12_RESOURCE_STATE_COPY_SOURCE, src_orig_state),
                            make_transition(slot_copy.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
                        };
                        cl->ResourceBarrier(2, restore);
                    } else if (using_snap) {
                        D3D12_RESOURCE_BARRIER restore[2]{
                            make_transition(src_tex, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST),
                            make_transition(slot_copy.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
                        };
                        cl->ResourceBarrier(2, restore);
                    } else {
                        D3D12_RESOURCE_BARRIER b_srv = make_transition(slot_copy.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                        cl->ResourceBarrier(1, &b_srv);
                    }

                    const auto cpu_base = g_dx12.cs_heap->GetCPUDescriptorHandleForHeapStart();
                    D3D12_SHADER_RESOURCE_VIEW_DESC srvd{};
                    srvd.Format = srv_fmt;
                    srvd.ViewDimension = multisampled ? D3D12_SRV_DIMENSION_TEXTURE2DMS : D3D12_SRV_DIMENSION_TEXTURE2D;
                    srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                    if (!multisampled) srvd.Texture2D.MipLevels = 1;
                    g_dx12.device->CreateShaderResourceView(slot_copy.Get(), &srvd,
                                                            D3D12_CPU_DESCRIPTOR_HANDLE{cpu_base.ptr + (write_slot * 4) * g_dx12.srv_uav_inc});

                    bool composite_post = false;
                    uint32_t post_draws = 0;
                    {
                        std::lock_guard tlock(g_track_mutex);
                        post_draws = g_dx12.heuristic.draws_after_clear(cand.key);
                    }
                    ID3D12Resource* live_tex = src_tex_ref.Get();
                    if (using_snap && live_tex && post_draws > 0 && std::isfinite(g_dx12.observed_clear_depth)) {
                        const D3D12_RESOURCE_DESC ltd = live_tex->GetDesc();
                        const DXGI_FORMAT post_fmt = to_srv_depth_format(ltd.Format);
                        if (post_fmt != DXGI_FORMAT_UNKNOWN && ltd.Width == td.Width && ltd.Height == td.Height &&
                            ltd.SampleDesc.Count == td.SampleDesc.Count) {
                            auto& post_copy = g_dx12.post_copy_tex[write_slot];
                            if (!post_copy || g_dx12.post_copy_w[write_slot] != static_cast<uint32_t>(ltd.Width) ||
                                g_dx12.post_copy_h[write_slot] != ltd.Height || g_dx12.post_copy_samples[write_slot] != ltd.SampleDesc.Count ||
                                g_dx12.post_copy_fmt[write_slot] != ltd.Format) {
                                post_copy = create_default_tex(
                                    g_dx12.device.Get(), static_cast<uint32_t>(ltd.Width), ltd.Height,
                                    to_typeless_depth(ltd.Format), D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST,
                                    ltd.SampleDesc.Count);
                                if (post_copy) {
                                    g_dx12.post_copy_w[write_slot] = static_cast<uint32_t>(ltd.Width);
                                    g_dx12.post_copy_h[write_slot] = ltd.Height;
                                    g_dx12.post_copy_samples[write_slot] = ltd.SampleDesc.Count;
                                    g_dx12.post_copy_fmt[write_slot] = ltd.Format;
                                }
                            } else {
                                D3D12_RESOURCE_BARRIER bp = make_transition(post_copy.Get(),
                                                                            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                                                            D3D12_RESOURCE_STATE_COPY_DEST);
                                cl->ResourceBarrier(1, &bp);
                            }
                            if (post_copy) {
                                D3D12_RESOURCE_STATES live_state = D3D12_RESOURCE_STATE_DEPTH_WRITE;
                                {
                                    std::lock_guard tlock(g_track_mutex);
                                    if (auto it_s = g_res_state.find(live_tex); it_s != g_res_state.end()) live_state = it_s->second;
                                }
                                if (live_state != D3D12_RESOURCE_STATE_COPY_SOURCE) {
                                    D3D12_RESOURCE_BARRIER b_l = make_transition(live_tex, live_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
                                    cl->ResourceBarrier(1, &b_l);
                                }
                                D3D12_TEXTURE_COPY_LOCATION pdst{post_copy.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
                                D3D12_TEXTURE_COPY_LOCATION psrc{live_tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
                                cl->CopyTextureRegion(&pdst, 0, 0, 0, &psrc, nullptr);
                                if (live_state != D3D12_RESOURCE_STATE_COPY_SOURCE) {
                                    D3D12_RESOURCE_BARRIER brest[2]{
                                        make_transition(live_tex, D3D12_RESOURCE_STATE_COPY_SOURCE, live_state),
                                        make_transition(post_copy.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
                                    };
                                    cl->ResourceBarrier(2, brest);
                                } else {
                                    D3D12_RESOURCE_BARRIER bs = make_transition(post_copy.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                                    cl->ResourceBarrier(1, &bs);
                                }
                                D3D12_SHADER_RESOURCE_VIEW_DESC psrvd = srvd;
                                psrvd.Format = post_fmt;
                                g_dx12.device->CreateShaderResourceView(post_copy.Get(), &psrvd,
                                                                        D3D12_CPU_DESCRIPTOR_HANDLE{cpu_base.ptr + (write_slot * 4 + 1) * g_dx12.srv_uav_inc});
                                composite_post = true;
                            }
                        }
                    }
                    if (!composite_post) {
                        g_dx12.device->CreateShaderResourceView(slot_copy.Get(), &srvd,
                                                                D3D12_CPU_DESCRIPTOR_HANDLE{cpu_base.ptr + (write_slot * 4 + 1) * g_dx12.srv_uav_inc});
                    }

                    const auto p = make_depth_convert_params(g_dx12.width, g_dx12.height,
                                                             static_cast<uint32_t>(td.Width), td.Height, mode, cfg, &cand.region,
                                                             composite_post, g_dx12.observed_clear_depth);

                    ID3D12DescriptorHeap* heaps[] = {g_dx12.cs_heap.Get()};
                    cl->SetDescriptorHeaps(1, heaps);
                    cl->SetComputeRootSignature(g_dx12.cs_root_sig.Get());
                    cl->SetPipelineState(pso);
                    cl->SetComputeRoot32BitConstants(0, sizeof(p) / 4, &p, 0);
                    const auto gpu_base = g_dx12.cs_heap->GetGPUDescriptorHandleForHeapStart();
                    cl->SetComputeRootDescriptorTable(1, D3D12_GPU_DESCRIPTOR_HANDLE{gpu_base.ptr + (write_slot * 4) * g_dx12.srv_uav_inc});
                    cl->SetComputeRootDescriptorTable(2, D3D12_GPU_DESCRIPTOR_HANDLE{gpu_base.ptr + (write_slot * 4 + 2) * g_dx12.srv_uav_inc});
                    cl->Dispatch((g_dx12.width + 15) / 16, (g_dx12.height + 15) / 16, 1);

                    const uint32_t bpp = (mode == static_cast<uint32_t>(DepthMode::Gray8)) ? 1 : 4;
                    ensure_depth_readback(write_slot, bpp);
                    ID3D12Resource* out_tex = (bpp == 1) ? g_dx12.out_gray_tex.Get() : g_dx12.out_rgba_tex.Get();
                    const DXGI_FORMAT out_fmt = (bpp == 1) ? DXGI_FORMAT_R8_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
                    if (g_dx12.depth_readback[write_slot] && out_tex) {
                        D3D12_RESOURCE_BARRIER b_out = make_transition(out_tex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
                        cl->ResourceBarrier(1, &b_out);
                        copy_tex_to_readback(cl, out_tex, g_dx12.depth_readback[write_slot].Get(),
                                             g_dx12.width, g_dx12.height, out_fmt, g_dx12.depth_row_pitch[write_slot]);
                        b_out = make_transition(out_tex, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                        cl->ResourceBarrier(1, &b_out);
                        captured_depth = true;
                    }
                }
            }
        }
    }

    if (want_depth && !captured_depth) return;
    const bool capture_color = !preview_only || (cfg->preview_pair_generation != generation);
    if (capture_color) {
        // Copy backbuffer -> color_readback[write_slot]
        D3D12_RESOURCE_BARRIER b = make_transition(backbuf, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE);
        cl->ResourceBarrier(1, &b);
        copy_tex_to_readback(cl, backbuf, g_dx12.color_readback[write_slot].Get(),
                             g_dx12.width, g_dx12.height, g_dx12.bb_format, g_dx12.color_row_pitch);
        b = make_transition(backbuf, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
        cl->ResourceBarrier(1, &b);
    }

    const uint32_t depth_bpp = captured_depth ? ((mode == static_cast<uint32_t>(DepthMode::Gray8)) ? 1u : 4u) : 0u;
    g_dx12.slots.mark_queued(write_slot, now_qpc, generation, preview_only, mode, capture_color,
                             captured_depth, depth_bpp, g_dx12.bb_format == DXGI_FORMAT_R8G8B8A8_UNORM,
                             g_dx12.frame_idx, depth_src_w, depth_src_h, depth_src_fmt,
                             g_dx12.observed_clear_depth, capture_flags);
}

void record_overlay_commands(ID3D12GraphicsCommandList* cl, ID3D12Resource* backbuf, uint32_t write_slot,
                             double fps, double rec_fps, bool recording, RecordingActivity activity,
                             int64_t now_qpc, int64_t qpc_freq, OverlayCorner corner) {
    if (!g_dx12.gfx_pso) return;

    if (g_dx12.overlay_cache.update(fps, rec_fps, recording, activity, now_qpc, qpc_freq)) {
        ++g_dx12.overlay_ver;
    }
    const uint32_t bw = g_dx12.overlay_cache.bw;
    const uint32_t bh = g_dx12.overlay_cache.bh;
    if (bw == 0 || bh == 0) return;

    auto& f_tex = g_dx12.font_tex[write_slot];
    auto& f_up = g_dx12.font_upload_buf[write_slot];
    auto& f_w = g_dx12.font_w[write_slot];
    auto& f_h = g_dx12.font_h[write_slot];
    auto& f_pitch = g_dx12.font_row_pitch[write_slot];
    auto& f_ver = g_dx12.font_ver[write_slot];

    const auto srv_cpu_base = g_dx12.gfx_srv_heap->GetCPUDescriptorHandleForHeapStart();
    const D3D12_CPU_DESCRIPTOR_HANDLE slot_srv_cpu{srv_cpu_base.ptr + write_slot * g_dx12.srv_uav_inc};

    const bool recreated = (!f_tex || f_w != bw || f_h != bh);
    if (recreated) {
        f_tex = create_default_tex(g_dx12.device.Get(), bw, bh, DXGI_FORMAT_R8G8B8A8_UNORM,
                                   D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        if (!f_tex) return;

        D3D12_RESOURCE_DESC fd = f_tex->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        UINT64 total_bytes = 0;
        g_dx12.device->GetCopyableFootprints(&fd, 0, 1, 0, &fp, nullptr, nullptr, &total_bytes);
        f_pitch = fp.Footprint.RowPitch;
        f_up = create_buffer(g_dx12.device.Get(), total_bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        if (!f_up) { f_tex.Reset(); return; }

        D3D12_SHADER_RESOURCE_VIEW_DESC srvd{};
        srvd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srvd.Texture2D.MipLevels = 1;
        g_dx12.device->CreateShaderResourceView(f_tex.Get(), &srvd, slot_srv_cpu);
        f_w = bw;
        f_h = bh;
    }

    if (recreated || f_ver != g_dx12.overlay_ver) {
        void* mapped = nullptr;
        D3D12_RANGE empty{0, 0};
        if (SUCCEEDED(f_up->Map(0, &empty, &mapped)) && mapped) {
            auto* dst = static_cast<uint8_t*>(mapped);
            for (uint32_t y = 0; y < bh; ++y) {
                std::memcpy(dst + static_cast<size_t>(y) * f_pitch,
                            g_dx12.overlay_cache.rgba.data() + static_cast<size_t>(y) * bw * 4, bw * 4);
            }
            f_up->Unmap(0, nullptr);
        }

        D3D12_RESOURCE_BARRIER b_font = make_transition(f_tex.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        cl->ResourceBarrier(1, &b_font);

        D3D12_TEXTURE_COPY_LOCATION src_loc{};
        src_loc.pResource = f_up.Get();
        src_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src_loc.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        src_loc.PlacedFootprint.Footprint.Width = bw;
        src_loc.PlacedFootprint.Footprint.Height = bh;
        src_loc.PlacedFootprint.Footprint.Depth = 1;
        src_loc.PlacedFootprint.Footprint.RowPitch = f_pitch;

        D3D12_TEXTURE_COPY_LOCATION dst_loc{};
        dst_loc.pResource = f_tex.Get();
        dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        cl->CopyTextureRegion(&dst_loc, 0, 0, 0, &src_loc, nullptr);

        b_font = make_transition(f_tex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        cl->ResourceBarrier(1, &b_font);
        f_ver = g_dx12.overlay_ver;
    }

    float ndc_rect[4]{};
    compute_overlay_ndc_rect(f_w, f_h, g_dx12.width, g_dx12.height, corner, ndc_rect);

    D3D12_RENDER_TARGET_VIEW_DESC rtvd{};
    rtvd.Format = g_dx12.bb_format;
    rtvd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    const auto rtv_h = g_dx12.rtv_heap->GetCPUDescriptorHandleForHeapStart();
    g_dx12.device->CreateRenderTargetView(backbuf, &rtvd, rtv_h);

    D3D12_RESOURCE_BARRIER b_rt = make_transition(backbuf, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
    cl->ResourceBarrier(1, &b_rt);

    D3D12_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(g_dx12.width), static_cast<float>(g_dx12.height), 0.0f, 1.0f};
    D3D12_RECT scissor{0, 0, static_cast<LONG>(g_dx12.width), static_cast<LONG>(g_dx12.height)};
    cl->RSSetViewports(1, &vp);
    cl->RSSetScissorRects(1, &scissor);
    cl->OMSetRenderTargets(1, &rtv_h, FALSE, nullptr);

    const auto srv_gpu_base = g_dx12.gfx_srv_heap->GetGPUDescriptorHandleForHeapStart();
    ID3D12DescriptorHeap* heaps[] = {g_dx12.gfx_srv_heap.Get()};
    cl->SetDescriptorHeaps(1, heaps);
    cl->SetGraphicsRootSignature(g_dx12.gfx_root_sig.Get());
    cl->SetPipelineState(g_dx12.gfx_pso.Get());
    cl->SetGraphicsRoot32BitConstants(0, 4, ndc_rect, 0);
    cl->SetGraphicsRootDescriptorTable(1, D3D12_GPU_DESCRIPTOR_HANDLE{srv_gpu_base.ptr + write_slot * g_dx12.srv_uav_inc});
    cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cl->DrawInstanced(6, 1, 0, 0);

    b_rt = make_transition(backbuf, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
    cl->ResourceBarrier(1, &b_rt);
}

bool flush_readback_slot(uint32_t read_slot, SharedConfig* cfg) {
    auto& meta = g_dx12.slots.slots[read_slot];
    if (!meta.pending) return false;
    if (g_dx12.fence->GetCompletedValue() < g_dx12.slot_fence_val[read_slot]) return false;

    const bool has_color = meta.has_color && g_dx12.color_readback[read_slot];
    const bool has_depth = meta.has_depth && g_dx12.depth_readback[read_slot];
    const bool unpack_hdr = (g_dx12.bb_format == DXGI_FORMAT_R10G10B10A2_UNORM);
    if (has_color && unpack_hdr) {
        meta.color_is_rgba = false;
    }
    return g_dx12.slots.try_publish_slot(
        read_slot, g_ipc_ring, cfg, g_dx12.frame_idx, g_dx12.qpc_freq, g_dx12.width, g_dx12.height,
        [&](uint8_t* dst) -> bool {
            return has_color && copy_readback_tight_to(g_dx12.color_readback[read_slot].Get(), g_dx12.width, g_dx12.height, 4,
                                                       g_dx12.color_row_pitch, dst, unpack_hdr);
        },
        [&](uint8_t* dst) -> bool {
            return has_depth && copy_readback_tight_to(g_dx12.depth_readback[read_slot].Get(), g_dx12.width, g_dx12.height,
                                                       g_dx12.depth_readback_bpp[read_slot],
                                                       g_dx12.depth_row_pitch[read_slot], dst);
        });
}

void STDMETHODCALLTYPE hkExecuteCommandLists(ID3D12CommandQueue* queue, UINT num, ID3D12CommandList* const* lists) {
    DetourScope detour;
    if (!unload_requested().load(std::memory_order_acquire) && queue && queue->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        {
            std::lock_guard lock(g_mutex);
            if (!g_dx12.cmd_queue) {
                ComPtr<ID3D12Device> qdev;
                if (SUCCEEDED(queue->GetDevice(IID_PPV_ARGS(&qdev)))) {
                    if (!g_dx12.device || qdev.Get() == g_dx12.device.Get()) {
                        g_dx12.cmd_queue = queue;
                    }
                }
            }
        }
        const uint32_t sw = g_atomic_width.load(std::memory_order_acquire);
        const uint32_t sh = g_atomic_height.load(std::memory_order_acquire);
        if (lists && num > 0 && sw > 0) {
            std::lock_guard tlock(g_track_mutex);
            for (UINT i = 0; i < num; ++i) {
                auto it = g_cmdlist_barriers.find(lists[i]);
                if (it != g_cmdlist_barriers.end()) {
                    for (const auto& pb : it->second) {
                        g_res_state[pb.res] = pb.state_after;
                        if (pb.is_depth_write) {
                            const uintptr_t key = reinterpret_cast<uintptr_t>(pb.res);
                            g_known_depth_res[key] = pb.res;
                            g_dx12.heuristic.record_bind(key, pb.width, pb.height, sw, sh);
                        }
                    }
                    it->second.clear();
                }
                auto dit = g_cmdlist_depth_ops.find(lists[i]);
                if (dit != g_cmdlist_depth_ops.end()) {
                    for (const auto& op : dit->second) {
                        if (op.is_clear) {
                            if (op.snapped && g_dx12.heuristic.should_snapshot_before_clear(op.key, 1)) {
                                g_dx12.clear_snap_key = op.key;
                                g_dx12.clear_snap_valid_this_frame = true;
                            }
                            g_dx12.heuristic.record_clear(op.key, op.width, op.height, sw, sh, op.clear_depth);
                        } else {
                            if (op.count > 0) {
                                g_dx12.heuristic.record_draws(op.key, op.count, op.width, op.height, sw, sh);
                            } else {
                                g_dx12.heuristic.record_bind(op.key, op.width, op.height, sw, sh);
                            }
                            if (op.region.width > 0.0f && op.region.height > 0.0f) {
                                g_dx12.heuristic.set_region(op.key, op.region);
                            }
                        }
                    }
                    dit->second.clear();
                }
            }
        }
    }
    oExecuteCommandLists(queue, num, lists);
}

void STDMETHODCALLTYPE hkCreateDepthStencilView(ID3D12Device* dev, ID3D12Resource* res,
                                                const D3D12_DEPTH_STENCIL_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    DetourScope detour;
    oCreateDepthStencilView(dev, res, desc, dest);
    if (!unload_requested().load(std::memory_order_acquire) && res && dest.ptr) {
        DXGI_FORMAT fmt = (desc && desc->Format != DXGI_FORMAT_UNKNOWN) ? desc->Format : res->GetDesc().Format;
        std::lock_guard tlock(g_track_mutex);
        g_dsv_map[dest.ptr] = {res, fmt};
        g_known_depth_res[reinterpret_cast<uintptr_t>(res)] = res;
    }
}

void STDMETHODCALLTYPE hkCopyDescriptors(ID3D12Device* dev, UINT num_dst_ranges, const D3D12_CPU_DESCRIPTOR_HANDLE* dst_starts,
                                         const UINT* dst_sizes, UINT num_src_ranges, const D3D12_CPU_DESCRIPTOR_HANDLE* src_starts,
                                         const UINT* src_sizes, D3D12_DESCRIPTOR_HEAP_TYPE type) {
    DetourScope detour;
    oCopyDescriptors(dev, num_dst_ranges, dst_starts, dst_sizes, num_src_ranges, src_starts, src_sizes, type);
    if (unload_requested().load(std::memory_order_acquire) || type != D3D12_DESCRIPTOR_HEAP_TYPE_DSV || !dst_starts || !src_starts) return;

    const UINT inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    std::lock_guard tlock(g_track_mutex);
    UINT di = 0, d_off = 0, si = 0, s_off = 0;
    while (di < num_dst_ranges && si < num_src_ranges) {
        const UINT d_len = dst_sizes ? dst_sizes[di] : 1;
        const UINT s_len = src_sizes ? src_sizes[si] : 1;
        if (d_off >= d_len) { di++; d_off = 0; continue; }
        if (s_off >= s_len) { si++; s_off = 0; continue; }
        const SIZE_T s_ptr = src_starts[si].ptr + static_cast<SIZE_T>(s_off) * inc;
        const SIZE_T d_ptr = dst_starts[di].ptr + static_cast<SIZE_T>(d_off) * inc;
        auto it = g_dsv_map.find(s_ptr);
        if (it != g_dsv_map.end()) g_dsv_map[d_ptr] = it->second;
        else g_dsv_map.erase(d_ptr);
        d_off++;
        s_off++;
    }
}

void STDMETHODCALLTYPE hkCopyDescriptorsSimple(ID3D12Device* dev, UINT num, D3D12_CPU_DESCRIPTOR_HANDLE dst,
                                               D3D12_CPU_DESCRIPTOR_HANDLE src, D3D12_DESCRIPTOR_HEAP_TYPE type) {
    DetourScope detour;
    oCopyDescriptorsSimple(dev, num, dst, src, type);
    if (unload_requested().load(std::memory_order_acquire) || type != D3D12_DESCRIPTOR_HEAP_TYPE_DSV) return;
    const UINT inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    std::lock_guard tlock(g_track_mutex);
    for (UINT i = 0; i < num; ++i) {
        const SIZE_T s_ptr = src.ptr + static_cast<SIZE_T>(i) * inc;
        const SIZE_T d_ptr = dst.ptr + static_cast<SIZE_T>(i) * inc;
        auto it = g_dsv_map.find(s_ptr);
        if (it != g_dsv_map.end()) g_dsv_map[d_ptr] = it->second;
        else g_dsv_map.erase(d_ptr);
    }
}

void STDMETHODCALLTYPE hkResourceBarrier(ID3D12GraphicsCommandList* cmd, UINT num_barriers, const D3D12_RESOURCE_BARRIER* barriers) {
    DetourScope detour;
    if (!unload_requested().load(std::memory_order_acquire) && barriers && num_barriers > 0 &&
        g_atomic_width.load(std::memory_order_acquire) > 0 && cmd && cmd->GetType() == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        std::lock_guard lock(g_track_mutex);
        auto& vec = g_cmdlist_barriers[cmd];
        for (UINT i = 0; i < num_barriers; ++i) {
            if (barriers[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION && barriers[i].Transition.pResource) {
                ID3D12Resource* res = barriers[i].Transition.pResource;
                const auto rd = res->GetDesc();
                if (rd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
                    (rd.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) &&
                    rd.DepthOrArraySize == 1) {
                    const bool is_dw = (barriers[i].Transition.StateBefore == D3D12_RESOURCE_STATE_DEPTH_WRITE ||
                                        barriers[i].Transition.StateAfter == D3D12_RESOURCE_STATE_DEPTH_WRITE);
                    vec.push_back({res, barriers[i].Transition.StateAfter,
                                   static_cast<uint32_t>(rd.Width), rd.Height, is_dw});
                }
            }
        }
    }
    oResourceBarrier(cmd, num_barriers, barriers);
}

void append_cmd_depth_op_locked(ID3D12GraphicsCommandList* cmd, uintptr_t key, uint32_t w, uint32_t h,
                                uint32_t count, const DepthRegion* region) {
    if (!cmd || !key) return;
    auto& ops = g_cmdlist_depth_ops[cmd];
    if (!ops.empty() && !ops.back().is_clear && ops.back().key == key) {
        ops.back().width = w;
        ops.back().height = h;
        ops.back().count += count;
        if (region && region->width > 0.0f && region->height > 0.0f) ops.back().region = *region;
        return;
    }
    PendingDepthOp op{key, w, h, count, false, false, {}};
    if (region && region->width > 0.0f && region->height > 0.0f) op.region = *region;
    ops.push_back(op);
}

void flush_tl_draws_locked() {
    if (g_tl_draw_count == 0 || !g_tl_draw_cmd) {
        g_tl_draw_count = 0;
        return;
    }
    const uint32_t sw = g_atomic_width.load(std::memory_order_acquire);
    const uint32_t count = g_tl_draw_count;
    ID3D12GraphicsCommandList* cmd = g_tl_draw_cmd;
    g_tl_draw_count = 0;
    if (sw > 0) {
        auto it = g_cmdlist_bound_depth.find(cmd);
        if (it != g_cmdlist_bound_depth.end() && it->second.key) {
            const DepthRegion* vp = nullptr;
            if (auto it_vp = g_cmdlist_viewports.find(cmd); it_vp != g_cmdlist_viewports.end()) vp = &it_vp->second;
            append_cmd_depth_op_locked(cmd, it->second.key, it->second.width, it->second.height, count, vp);
        }
    }
}

inline void record_dx12_draw(ID3D12GraphicsCommandList* cmd) {
    if (g_in_dx12_internal || unload_requested().load(std::memory_order_relaxed) || !cmd) return;
    if (g_tl_draw_cmd == cmd) {
        if (g_tl_draw_count < 100000) ++g_tl_draw_count;
    } else {
        if (g_tl_draw_count > 0) {
            std::lock_guard lock(g_track_mutex);
            flush_tl_draws_locked();
        }
        g_tl_draw_cmd = cmd;
        g_tl_draw_count = 1;
    }
}

HRESULT STDMETHODCALLTYPE hkCmdClose(ID3D12GraphicsCommandList* cmd) {
    DetourScope detour;
    if (!g_in_dx12_internal && !unload_requested().load(std::memory_order_acquire) && g_tl_draw_count > 0 && g_tl_draw_cmd == cmd) {
        std::lock_guard lock(g_track_mutex);
        flush_tl_draws_locked();
    }
    return oCmdClose(cmd);
}

void STDMETHODCALLTYPE hkDrawInstanced12(ID3D12GraphicsCommandList* cmd, UINT vc, UINT ic, UINT sv, UINT si) {
    DetourScope detour;
    record_dx12_draw(cmd);
    oDrawInstanced12(cmd, vc, ic, sv, si);
}

void STDMETHODCALLTYPE hkDrawIndexedInstanced12(ID3D12GraphicsCommandList* cmd, UINT ic_per, UINT ic, UINT si, INT bv, UINT sinst) {
    DetourScope detour;
    record_dx12_draw(cmd);
    oDrawIndexedInstanced12(cmd, ic_per, ic, si, bv, sinst);
}

void STDMETHODCALLTYPE hkExecuteIndirect12(ID3D12GraphicsCommandList* cmd, ID3D12CommandSignature* sig, UINT max_cnt,
                                           ID3D12Resource* arg_buf, UINT64 arg_off, ID3D12Resource* cnt_buf, UINT64 cnt_off) {
    DetourScope detour;
    record_dx12_draw(cmd);
    oExecuteIndirect12(cmd, sig, max_cnt, arg_buf, arg_off, cnt_buf, cnt_off);
}

void STDMETHODCALLTYPE hkRSSetViewports(ID3D12GraphicsCommandList* cmd, UINT count, const D3D12_VIEWPORT* viewports) {
    DetourScope detour;
    if (!g_in_dx12_internal && !unload_requested().load(std::memory_order_acquire) && cmd &&
        g_atomic_width.load(std::memory_order_acquire) > 0 && cmd->GetType() == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        std::lock_guard lock(g_track_mutex);
        const DepthRegion region = (count >= 1 && viewports)
            ? DepthRegion{viewports[0].TopLeftX, viewports[0].TopLeftY, viewports[0].Width, viewports[0].Height}
            : DepthRegion{};
        g_cmdlist_viewports[cmd] = region;
        auto it_d = g_cmdlist_bound_depth.find(cmd);
        if (it_d != g_cmdlist_bound_depth.end() && it_d->second.key) {
            auto it_ops = g_cmdlist_depth_ops.find(cmd);
            if (it_ops != g_cmdlist_depth_ops.end() && !it_ops->second.empty() &&
                !it_ops->second.back().is_clear && it_ops->second.back().key == it_d->second.key) {
                it_ops->second.back().region = region;
            }
        }
    }
    oRSSetViewports(cmd, count, viewports);
}

void STDMETHODCALLTYPE hkOMSetRenderTargets(ID3D12GraphicsCommandList* cmd, UINT num_rtvs,
                                          const D3D12_CPU_DESCRIPTOR_HANDLE* rtvs, BOOL single_handle,
                                          const D3D12_CPU_DESCRIPTOR_HANDLE* dsv) {
    DetourScope detour;
    if (!g_in_dx12_internal && !unload_requested().load(std::memory_order_acquire)) {
        const uint32_t sw = g_atomic_width.load(std::memory_order_acquire);
        const uint32_t sh = g_atomic_height.load(std::memory_order_acquire);
        if (dsv && dsv->ptr && sw > 0) {
            std::lock_guard lock(g_track_mutex);
            flush_tl_draws_locked();
            auto it = g_dsv_map.find(dsv->ptr);
            if (it != g_dsv_map.end() && it->second.resource) {
                const auto rd = it->second.resource->GetDesc();
                const uintptr_t key = reinterpret_cast<uintptr_t>(it->second.resource.Get());
                g_cmdlist_bound_depth[cmd] = {key, static_cast<uint32_t>(rd.Width), rd.Height};
                const DepthRegion* vp = nullptr;
                if (auto it_vp = g_cmdlist_viewports.find(cmd); it_vp != g_cmdlist_viewports.end()) vp = &it_vp->second;
                append_cmd_depth_op_locked(cmd, key, static_cast<uint32_t>(rd.Width), rd.Height, 0, vp);
            }
        } else if (cmd) {
            std::lock_guard lock(g_track_mutex);
            flush_tl_draws_locked();
            g_cmdlist_bound_depth.erase(cmd);
        }
    }
    oOMSetRenderTargets(cmd, num_rtvs, rtvs, single_handle, dsv);
}

void STDMETHODCALLTYPE hkClearDepthStencilView(ID3D12GraphicsCommandList* cmd, D3D12_CPU_DESCRIPTOR_HANDLE dsv,
                                               D3D12_CLEAR_FLAGS flags, FLOAT depth, UINT8 stencil,
                                               UINT num_rects, const D3D12_RECT* rects) {
    DetourScope detour;
    const uint32_t sw = g_atomic_width.load(std::memory_order_acquire);
    const uint32_t sh = g_atomic_height.load(std::memory_order_acquire);
    if (!g_in_dx12_internal && !unload_requested().load(std::memory_order_acquire) && (flags & D3D12_CLEAR_FLAG_DEPTH) && dsv.ptr && sw > 0) {
        std::lock_guard lock(g_mutex);
        ComPtr<ID3D12Resource> res_ref;
        bool should_snap = false;
        uint64_t target_key = 0;
        uint32_t res_w = 0, res_h = 0;
        {
            std::lock_guard tlock(g_track_mutex);
            flush_tl_draws_locked();
            auto it = g_dsv_map.find(dsv.ptr);
            if (it != g_dsv_map.end() && it->second.resource) {
                res_ref = it->second.resource;
                const auto rd = res_ref->GetDesc();
                res_w = static_cast<uint32_t>(rd.Width);
                res_h = rd.Height;
                const uintptr_t key = reinterpret_cast<uintptr_t>(res_ref.Get());
                const auto ranked = g_dx12.heuristic.ranked_candidates();
                target_key = active_depth_key_for_clear(ranked, g_dx12.depth_sel);
                bool cmd_has_draws_to_key = false;
                if (auto oit = g_cmdlist_depth_ops.find(cmd); oit != g_cmdlist_depth_ops.end()) {
                    for (auto rit = oit->second.rbegin(); rit != oit->second.rend(); ++rit) {
                        if (rit->key != key) continue;
                        if (rit->is_clear) break;
                        if (rit->count > 0) { cmd_has_draws_to_key = true; break; }
                    }
                }
                // Only snapshot when this command list already drew to key OR the previous executed frame
                // cleared key >=2 times. Prevents start-of-frame clears from snapshotting stale previous-frame
                // depth in multithreaded/pipelined DX12 engines.
                if (target_key == key && (cmd_has_draws_to_key || g_dx12.heuristic.has_multi_clear_history(key))) {
                    should_snap = true;
                }
            }
        }
        bool did_snap = false;
        if (res_ref && g_dx12.device && cmd->GetType() == D3D12_COMMAND_LIST_TYPE_DIRECT &&
            g_config_view.get() && g_config_view.get()->depth_enabled) {
            ID3D12Resource* res = res_ref.Get();
            const auto rd = res->GetDesc();
            SharedConfig* cfg = g_config_view.get();
            const bool capture_active = (cfg->recording != 0 || cfg->preview_enabled != 0);
            if (should_snap && capture_active) {
                const DXGI_FORMAT typeless = to_typeless_depth(rd.Format);
                if (g_dx12.clear_snap_tex) {
                    const auto snap = g_dx12.clear_snap_tex->GetDesc();
                    if (snap.Width != rd.Width || snap.Height != rd.Height || snap.Format != typeless ||
                        snap.SampleDesc.Count != rd.SampleDesc.Count) {
                        // Retire safely until the most recently submitted slot's fence completes.
                        g_dx12.retired[g_dx12.last_submitted_slot].push_back(std::move(g_dx12.clear_snap_tex));
                        std::lock_guard tlock(g_track_mutex);
                        g_dx12.clear_snap_valid_this_frame = false;
                    }
                }
                if (!g_dx12.clear_snap_tex) {
                    g_dx12.clear_snap_tex = create_default_tex(
                        g_dx12.device.Get(), static_cast<uint32_t>(rd.Width), rd.Height,
                        typeless, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST,
                        rd.SampleDesc.Count);
                }
                if (g_dx12.clear_snap_tex) {
                    // D3D12 requires res to be in DEPTH_WRITE state at ClearDepthStencilView.
                    D3D12_RESOURCE_BARRIER b1 = make_transition(res, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    oResourceBarrier(cmd, 1, &b1);
                    cmd->CopyResource(g_dx12.clear_snap_tex.Get(), res);
                    D3D12_RESOURCE_BARRIER b2 = make_transition(res, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_DEPTH_WRITE);
                    oResourceBarrier(cmd, 1, &b2);
                    did_snap = true;
                }
            }
        }
        if (res_ref) {
            std::lock_guard tlock(g_track_mutex);
            g_cmdlist_depth_ops[cmd].push_back({reinterpret_cast<uintptr_t>(res_ref.Get()), res_w, res_h, 0, true, did_snap, {}, depth});
        }
    }
    oClearDepthStencilView(cmd, dsv, flags, depth, stencil, num_rects, rects);
}

} // namespace

void dx12_on_present(IDXGISwapChain* swap) {
    if (unload_requested().load(std::memory_order_acquire)) return;
    std::lock_guard lock(g_mutex);
    ensure_ipc_connected(g_config_view, g_ipc_ring);
    SharedConfig* cfg = g_config_view.get();
    const LONG generation = cfg ? cfg->capture_generation : -1;
    DXGI_SWAP_CHAIN_DESC scd{};
    const bool desc_ok = get_swapchain_desc(swap, scd);
    if (cfg && (!desc_ok ||
        !register_and_is_selected_swapchain(cfg, reinterpret_cast<uint64_t>(swap),
                                            scd.BufferDesc.Width, scd.BufferDesc.Height, scd.OutputWindow))) {
        return;
    }
    if (g_dx12.owner && g_dx12.owner != swap) {
        wait_gpu_idle();
        release_size_dependent();
    }
    if (!ensure_pipeline(swap) || !g_dx12.cmd_queue) return;
    g_dx12.owner = swap;
    if (FAILED(g_dx12.device->GetDeviceRemovedReason())) return;

    int64_t now_qpc = 0;
    const double fps = tick_fps_and_telemetry(cfg, 4, g_dx12.last_qpc, g_dx12.qpc_freq,
                                              g_dx12.smoothed_fps, g_dx12.depth_sel, now_qpc);

    const bool ipc_active = (cfg && (cfg->recording != 0 || cfg->preview_enabled != 0) && g_ipc_ring.event_handle() != nullptr);
    if (ipc_active) {
        while (true) {
            const uint32_t read_slot = g_dx12.slots.pick_oldest_pending(generation);
            if (read_slot >= kStagingSlots) break;
            if (!flush_readback_slot(read_slot, cfg)) break;
        }
    } else {
        g_dx12.slots.reset_all();
    }

    const uint32_t free_slot = g_dx12.slots.acquire_free_slot();
    const uint32_t write_slot = (free_slot < kStagingSlots) ? free_slot : static_cast<uint32_t>(g_dx12.frame_idx % kStagingSlots);
    const bool slot_fence_ready = g_dx12.fence->GetCompletedValue() >= g_dx12.slot_fence_val[write_slot];
    if (slot_fence_ready && !g_dx12.retired[write_slot].empty()) {
        g_dx12.retired[write_slot].clear();
    }
    const auto decision = decide_capture(cfg, g_ipc_ring, free_slot < kStagingSlots && slot_fence_ready,
                                         now_qpc, g_dx12.qpc_freq, g_dx12.cadence);
    const bool can_capture = decision.capture_now();
    const bool can_overlay = (cfg && cfg->overlay_enabled != 0) &&
                             slot_fence_ready &&
                             (free_slot < kStagingSlots || !g_dx12.slots.slots[write_slot].pending);
    if (can_capture || can_overlay) {
        ComPtr<IDXGISwapChain3> swap3;
        ComPtr<ID3D12Resource> backbuf;
        UINT bb_idx = 0;
        if (SUCCEEDED(swap->QueryInterface(IID_PPV_ARGS(&swap3)))) {
            bb_idx = swap3->GetCurrentBackBufferIndex();
        }
        if (SUCCEEDED(swap->GetBuffer(bb_idx, IID_PPV_ARGS(&backbuf)))) {
            struct InternalScope {
                bool prev = g_in_dx12_internal;
                InternalScope() { g_in_dx12_internal = true; }
                ~InternalScope() { g_in_dx12_internal = prev; }
            } internal_scope;
            if (FAILED(g_dx12.cmd_alloc[write_slot]->Reset()) ||
                FAILED(g_dx12.cmd_list->Reset(g_dx12.cmd_alloc[write_slot].Get(), nullptr))) return;

            if (can_capture) {
                record_capture_commands(g_dx12.cmd_list.Get(), backbuf.Get(), write_slot, cfg, now_qpc, decision.is_preview, generation);
            }
            if (can_overlay) {
                const double rec_fps = cfg ? (static_cast<double>(cfg->actual_rec_fps_x10) / 10.0) : 0.0;
                record_overlay_commands(g_dx12.cmd_list.Get(), backbuf.Get(), write_slot, fps, rec_fps,
                                        cfg && cfg->recording != 0, recording_activity(cfg), now_qpc, g_dx12.qpc_freq,
                                        static_cast<OverlayCorner>(cfg->overlay_corner));
            }

            if (FAILED(g_dx12.cmd_list->Close())) {
                g_dx12.slots.slots[write_slot].pending = false;
                return;
            }
            ID3D12CommandList* lists[] = {g_dx12.cmd_list.Get()};
            oExecuteCommandLists(g_dx12.cmd_queue.Get(), 1, lists);
            const uint64_t fval = g_dx12.next_fence_val++;
            if (FAILED(g_dx12.cmd_queue->Signal(g_dx12.fence.Get(), fval))) {
                g_dx12.slots.slots[write_slot].pending = false;
                g_dx12.slot_fence_val[write_slot] = UINT64_MAX;
                return;
            }
            g_dx12.slot_fence_val[write_slot] = fval;
            g_dx12.last_submitted_slot = write_slot;
        }
    }

    g_dx12.frame_idx++;
    {
        std::lock_guard tlock(g_track_mutex);
        g_dx12.heuristic.end_frame_prune();
        if ((g_dx12.frame_idx % 120) == 0) {
            const auto active = g_dx12.heuristic.ranked_candidates();
            auto is_active_key = [&](uintptr_t k) {
                return std::any_of(active.begin(), active.end(), [&](const auto& c) { return c.key == k; });
            };
            if (g_known_depth_res.size() > 64) {
                std::erase_if(g_known_depth_res, [&](const auto& kv) { return !is_active_key(kv.first); });
            }
            if (g_dsv_map.size() > 256) {
                std::erase_if(g_dsv_map, [&](const auto& kv) {
                    return !is_active_key(reinterpret_cast<uintptr_t>(kv.second.resource.Get()));
                });
            }
            if (g_res_state.size() > 256) {
                std::erase_if(g_res_state, [&](const auto& kv) {
                    return !is_active_key(reinterpret_cast<uintptr_t>(kv.first));
                });
            }
            if (g_cmdlist_barriers.size() > 256) {
                // Only prune already-drained command lists; never drop pending barriers for worker threads.
                std::erase_if(g_cmdlist_barriers, [](const auto& kv) { return kv.second.empty(); });
            }
            if (g_cmdlist_depth_ops.size() > 256) {
                std::erase_if(g_cmdlist_depth_ops, [](const auto& kv) { return kv.second.empty(); });
            }
            if (g_cmdlist_viewports.size() > 256) g_cmdlist_viewports.clear();
            if (g_cmdlist_bound_depth.size() > 256) g_cmdlist_bound_depth.clear();
        }
        g_dx12.heuristic.begin_frame(g_dx12.frame_idx);
        g_dx12.clear_snap_valid_this_frame = false;
    }
}

void dx12_on_resize(IDXGISwapChain* swap) {
    std::lock_guard lock(g_mutex);
    if (g_dx12.owner != swap) return;
    wait_gpu_idle();
    release_size_dependent();
}

bool install_dx12_hooks() {
    ComPtr<ID3D12Device> dev;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> cmd_list;

    bool ok = SUCCEEDED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)));
    if (ok) {
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        ok = SUCCEEDED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))) &&
             SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) &&
             SUCCEEDED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&cmd_list)));
    }
    if (!ok) return false;

    // Ensure DXGI Present/Present1/ResizeBuffers are hooked even in pure-DX12 apps that never load d3d11.dll.
    if (!dxgi_swapchain_hooks_installed()) {
        WNDCLASSEXW wc{sizeof(wc)};
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"DepthRecDummyDX12";
        RegisterClassExW(&wc);
        HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW, 0, 0, 100, 100, nullptr, nullptr, wc.hInstance, nullptr);
        ComPtr<IDXGIFactory4> factory;
        ComPtr<IDXGISwapChain1> swap1;
        if (hwnd && SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
            DXGI_SWAP_CHAIN_DESC1 scd{};
            scd.Width = 100;
            scd.Height = 100;
            scd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            scd.SampleDesc.Count = 1;
            scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            scd.BufferCount = 2;
            scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            if (SUCCEEDED(factory->CreateSwapChainForHwnd(queue.Get(), hwnd, &scd, nullptr, nullptr, &swap1))) {
                void** swap_vt = *reinterpret_cast<void***>(swap1.Get());
                install_dxgi_swapchain_hooks(swap_vt, true);
            }
        }
        if (hwnd) DestroyWindow(hwnd);
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
    }

    std::lock_guard lifecycle(hook_lifecycle_mutex());
    void** queue_vt = *reinterpret_cast<void***>(queue.Get());
    void** dev_vt = *reinterpret_cast<void***>(dev.Get());
    void** cmd_vt = *reinterpret_cast<void***>(cmd_list.Get());

    MH_CreateHook(queue_vt[10], reinterpret_cast<void*>(hkExecuteCommandLists), reinterpret_cast<void**>(&oExecuteCommandLists));
    MH_CreateHook(dev_vt[21], reinterpret_cast<void*>(hkCreateDepthStencilView), reinterpret_cast<void**>(&oCreateDepthStencilView));
    MH_CreateHook(dev_vt[23], reinterpret_cast<void*>(hkCopyDescriptors), reinterpret_cast<void**>(&oCopyDescriptors));
    MH_CreateHook(dev_vt[24], reinterpret_cast<void*>(hkCopyDescriptorsSimple), reinterpret_cast<void**>(&oCopyDescriptorsSimple));
    MH_CreateHook(cmd_vt[9], reinterpret_cast<void*>(hkCmdClose), reinterpret_cast<void**>(&oCmdClose));
    MH_CreateHook(cmd_vt[12], reinterpret_cast<void*>(hkDrawInstanced12), reinterpret_cast<void**>(&oDrawInstanced12));
    MH_CreateHook(cmd_vt[13], reinterpret_cast<void*>(hkDrawIndexedInstanced12), reinterpret_cast<void**>(&oDrawIndexedInstanced12));
    MH_CreateHook(cmd_vt[21], reinterpret_cast<void*>(hkRSSetViewports), reinterpret_cast<void**>(&oRSSetViewports));
    MH_CreateHook(cmd_vt[26], reinterpret_cast<void*>(hkResourceBarrier), reinterpret_cast<void**>(&oResourceBarrier));
    MH_CreateHook(cmd_vt[46], reinterpret_cast<void*>(hkOMSetRenderTargets), reinterpret_cast<void**>(&oOMSetRenderTargets));
    MH_CreateHook(cmd_vt[47], reinterpret_cast<void*>(hkClearDepthStencilView), reinterpret_cast<void**>(&oClearDepthStencilView));
    MH_CreateHook(cmd_vt[59], reinterpret_cast<void*>(hkExecuteIndirect12), reinterpret_cast<void**>(&oExecuteIndirect12));
    return MH_EnableHook(MH_ALL_HOOKS) == MH_OK;
}

void remove_dx12_hooks() {
    std::lock_guard lock(g_mutex);
    wait_gpu_idle();
    release_size_dependent();
    if (g_dx12.fence_event) {
        CloseHandle(g_dx12.fence_event);
        g_dx12.fence_event = nullptr;
    }
    {
        std::lock_guard tlock(g_track_mutex);
        g_dsv_map.clear();
        g_known_depth_res.clear();
        g_res_state.clear();
        g_cmdlist_barriers.clear();
        g_cmdlist_depth_ops.clear();
        g_cmdlist_viewports.clear();
        g_cmdlist_bound_depth.clear();
    }
    g_dx12 = Dx12State{};
}

} // namespace dr
