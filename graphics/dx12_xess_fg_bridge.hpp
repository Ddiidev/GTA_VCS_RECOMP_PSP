#pragma once

#include <d3d12.h>
#include <dxgi1_6.h>

namespace vcs {

struct Dx12XeFgFrame {
    ID3D12Resource *color;
    ID3D12Resource *depth;
    ID3D12Resource *motion;
    ID3D12Resource *backbuffer;
    unsigned x;
    unsigned y;
    unsigned width;
    unsigned height;
    float view[16];
    float projection[16];
    float jitter_x;
    float jitter_y;
    float render_time_ms;
    bool reset;
};

struct Dx12XeFgPresentStatus {
    unsigned presented;
    int result;
    bool enabled;
};

using Dx12XeFgOpen = void *(*)(ID3D12Device *);
using Dx12XeFgCreateSwapchain = bool (*)(void *, HWND, const DXGI_SWAP_CHAIN_DESC1 *,
                                        ID3D12CommandQueue *, IDXGIFactory2 *, IDXGISwapChain3 **);
using Dx12XeFgBegin = void (*)(void *);
using Dx12XeFgTag = bool (*)(void *, ID3D12GraphicsCommandList *, const Dx12XeFgFrame *);
using Dx12XeFgBeforePresent = bool (*)(void *, bool);
using Dx12XeFgAfterPresent = Dx12XeFgPresentStatus (*)(void *);
using Dx12XeFgClose = void (*)(void *);

} // namespace vcs
