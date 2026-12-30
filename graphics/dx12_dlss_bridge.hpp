#pragma once

struct ID3D12Device;
struct ID3D12GraphicsCommandList;
struct ID3D12Resource;
struct IDXGIAdapter;

namespace vcs {
struct Dx12DlssFrame {
    ID3D12Resource *color;
    ID3D12Resource *depth;
    ID3D12Resource *motion;
    ID3D12Resource *output;
    unsigned width;
    unsigned height;
    unsigned output_width;
    unsigned output_height;
    float jitter_x;
    float jitter_y;
    unsigned quality;
    bool reset;
};

using Dx12DlssSupported = bool (*)(IDXGIAdapter *, const wchar_t *);
using Dx12DlssInitialize = void *(*)(ID3D12Device *, const wchar_t *);
using Dx12DlssEvaluate = bool (*)(void *, ID3D12GraphicsCommandList *, const Dx12DlssFrame *);
using Dx12DlssReleaseFeature = void (*)(void *);
using Dx12DlssShutdown = void (*)(void *);

struct Dx12DlssFgFrame {
    ID3D12Resource *backbuffer;
    ID3D12Resource *hudless;
    ID3D12Resource *depth;
    ID3D12Resource *motion;
    ID3D12Resource *output_interpolated;
    ID3D12Resource *output_disable_flag;
    unsigned swap_width;
    unsigned swap_height;
    unsigned render_width;
    unsigned render_height;
    unsigned backbuffer_format;
    unsigned subrect_x;
    unsigned subrect_y;
    unsigned subrect_w;
    unsigned subrect_h;
    float camera_view_to_clip[16];
    float clip_to_camera_view[16];
    float clip_to_prev_clip[16];
    float prev_clip_to_clip[16];
    float jitter_x;
    float jitter_y;
    float mvec_scale_x;
    float mvec_scale_y;
    float camera_pos[3];
    float camera_up[3];
    float camera_right[3];
    float camera_fwd[3];
    float camera_near;
    float camera_far;
    float camera_fov;
    float camera_aspect;
    unsigned long long frame_id;
    bool reset;
};

using Dx12DlssFgSupported = bool (*)(IDXGIAdapter *, const wchar_t *, int *out_support_result);
using Dx12DlssFgInitialize = void *(*)(ID3D12Device *, const wchar_t *);
using Dx12DlssFgEvaluate = bool (*)(void *, ID3D12GraphicsCommandList *, const Dx12DlssFgFrame *);
using Dx12DlssFgShutdown = void (*)(void *);
} // namespace vcs
