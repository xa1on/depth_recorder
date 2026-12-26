#pragma once
#include <dxgi1_2.h>
#include <wrl/client.h>

namespace dr {

// Supports both HWND swapchains and DirectComposition swapchains (Chrome/Edge/Electron/WebView2)
// where IDXGISwapChain::GetDesc fails with DXGI_ERROR_INVALID_CALL.
inline bool get_swapchain_desc(IDXGISwapChain* swap, DXGI_SWAP_CHAIN_DESC& out) {
    out = {};
    if (!swap) return false;
    if (SUCCEEDED(swap->GetDesc(&out))) return true;
    Microsoft::WRL::ComPtr<IDXGISwapChain1> sc1;
    DXGI_SWAP_CHAIN_DESC1 d1{};
    if (FAILED(swap->QueryInterface(IID_PPV_ARGS(&sc1))) || FAILED(sc1->GetDesc1(&d1))) return false;
    out.BufferDesc.Width = d1.Width;
    out.BufferDesc.Height = d1.Height;
    out.BufferDesc.Format = d1.Format;
    out.SampleDesc = d1.SampleDesc;
    out.BufferUsage = d1.BufferUsage;
    out.BufferCount = d1.BufferCount;
    out.OutputWindow = nullptr;
    out.Windowed = TRUE;
    out.SwapEffect = d1.SwapEffect;
    out.Flags = d1.Flags;
    return true;
}

bool install_dx12_hooks();
void remove_dx12_hooks();
void dx12_on_present(IDXGISwapChain* swap);
void dx12_on_resize(IDXGISwapChain* swap);
} // namespace dr
