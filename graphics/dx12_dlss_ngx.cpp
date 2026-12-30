// Compiled with MSVC and linked to the official NGX D3D12 import library.
#include "dx12_dlss_bridge.hpp"

#include <d3d12.h>
#include <dxgi1_4.h>
#include <nvsdk_ngx_helpers_d3d.h>
#include <nvsdk_ngx_helpers_dlssg_d3d.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>

namespace {
constexpr auto project_id = "a0f57b54-1daf-4934-90ae-c4035c19df04";
constexpr auto engine_version = "VCSNative DX12";

std::mutex g_ngx_mutex;
ID3D12Device *g_ngx_device{};
unsigned g_ngx_refcount{};

bool acquire_ngx_device(ID3D12Device *device, const wchar_t *directory) {
    if (!device) return false;
    std::lock_guard<std::mutex> lock(g_ngx_mutex);
    if (g_ngx_refcount > 0u) {
        if (g_ngx_device != device) {
            std::fprintf(stderr, "[DLSS DX12] NGX already active on another device\n");
            return false;
        }
        ++g_ngx_refcount;
        return true;
    }
    const auto result = NVSDK_NGX_D3D12_Init_with_ProjectID(
        project_id, NVSDK_NGX_ENGINE_TYPE_CUSTOM, engine_version,
        directory, device);
    if (NVSDK_NGX_FAILED(result)) {
        std::fprintf(stderr, "[DLSS DX12] init result=0x%08x\n", static_cast<unsigned>(result));
        return false;
    }
    g_ngx_device = device;
    g_ngx_refcount = 1u;
    return true;
}

void release_ngx_device(ID3D12Device *device, bool process_exiting) {
    if (!device) return;
    std::lock_guard<std::mutex> lock(g_ngx_mutex);
    if (g_ngx_device != device || g_ngx_refcount == 0u) return;
    --g_ngx_refcount;
    if (g_ngx_refcount == 0u) {
        g_ngx_device = nullptr;
        if (!process_exiting) NVSDK_NGX_D3D12_Shutdown1(device);
    }
}

std::string lower_copy(const char *text) {
    std::string out;
    if (!text) return out;
    for (const char *p = text; *p; ++p)
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(*p))));
    return out;
}

int select_dlss_preset(ID3D12Device *device, const char *&label, unsigned &device_id,
                       unsigned long long &dedicated_vram_mb) {
    device_id = 0u;
    dedicated_vram_mb = 0ull;
    const auto override_env = lower_copy(std::getenv("PSPRECOMP_DLSS_PRESET"));
    if (override_env == "k" || override_env == "transformer") {
        label = "K";
        return NVSDK_NGX_DLSS_Hint_Render_Preset_K;
    }
    if (override_env == "cnn" || override_env == "default" || override_env == "e") {
        label = "default";
        return NVSDK_NGX_DLSS_Hint_Render_Preset_Default;
    }

    IDXGIFactory4 *factory = nullptr;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) && factory) {
        IDXGIAdapter1 *adapter = nullptr;
        if (SUCCEEDED(factory->EnumAdapterByLuid(device->GetAdapterLuid(), IID_PPV_ARGS(&adapter))) && adapter) {
            DXGI_ADAPTER_DESC1 desc{};
            if (SUCCEEDED(adapter->GetDesc1(&desc))) {
                device_id = desc.DeviceId;
                dedicated_vram_mb = desc.DedicatedVideoMemory / (1024ull * 1024ull);
            }
            adapter->Release();
        }
        factory->Release();
    }
    // Let NGX choose its default on smaller adapters. The model behind
    // Default depends on the driver.
    if (device_id == 0u || device_id < 0x2680u ||
        dedicated_vram_mb < 7168ull) {
        label = "default";
        return NVSDK_NGX_DLSS_Hint_Render_Preset_Default;
    }
    label = "K";
    return NVSDK_NGX_DLSS_Hint_Render_Preset_K;
}

NVSDK_NGX_FeatureDiscoveryInfo make_discovery_info(NVSDK_NGX_Feature feature_id,
                                                   const wchar_t *directory) {
    NVSDK_NGX_FeatureDiscoveryInfo info{};
    info.SDKVersion = NVSDK_NGX_Version_API;
    info.FeatureID = feature_id;
    info.Identifier.IdentifierType = NVSDK_NGX_Application_Identifier_Type_Project_Id;
    info.Identifier.v.ProjectDesc = {project_id, NVSDK_NGX_ENGINE_TYPE_CUSTOM, engine_version};
    info.ApplicationDataPath = directory;
    return info;
}

struct DlssSrContext {
    ID3D12Device *device{};
    NVSDK_NGX_Parameter *parameters{};
    NVSDK_NGX_Handle *feature{};
    unsigned in_width{};
    unsigned in_height{};
    unsigned out_width{};
    unsigned out_height{};
    unsigned quality{};
    int render_preset{};
    const char *preset_label{"default"};
    unsigned device_id{};
    unsigned long long vram_mb{};
    bool process_exiting{};

    void release_feature() {
        if (feature) {
            NVSDK_NGX_D3D12_ReleaseFeature(feature);
            feature = nullptr;
        }
        in_width = in_height = out_width = out_height = quality = 0u;
    }

    ~DlssSrContext() {
        const bool trace = std::getenv("PSPRECOMP_SHUTDOWN_DIAG") != nullptr;
        release_feature();
        if (trace) std::fprintf(stderr, "[DLSS DX12] feature released\n");
        if (parameters) NVSDK_NGX_D3D12_DestroyParameters(parameters);
        if (trace) std::fprintf(stderr, "[DLSS DX12] parameters released\n");
        if (device) release_ngx_device(device, process_exiting);
    }
};

struct DlssFgContext {
    ID3D12Device *device{};
    NVSDK_NGX_Parameter *parameters{};
    NVSDK_NGX_Handle *feature{};
    unsigned swap_width{};
    unsigned swap_height{};
    unsigned render_width{};
    unsigned render_height{};
    unsigned backbuffer_format{};
    bool process_exiting{};

    void release_feature() {
        if (feature) {
            NVSDK_NGX_D3D12_ReleaseFeature(feature);
            feature = nullptr;
        }
        swap_width = swap_height = render_width = render_height = backbuffer_format = 0u;
    }

    ~DlssFgContext() {
        const bool trace = std::getenv("PSPRECOMP_SHUTDOWN_DIAG") != nullptr;
        release_feature();
        if (trace) std::fprintf(stderr, "[DLSS-FG DX12] feature released\n");
        if (parameters) NVSDK_NGX_D3D12_DestroyParameters(parameters);
        if (trace) std::fprintf(stderr, "[DLSS-FG DX12] parameters released\n");
        if (device) release_ngx_device(device, process_exiting);
    }
};
} // namespace

extern "C" __declspec(dllexport) bool VcsDx12DlssSupported(IDXGIAdapter *adapter,
                                                           const wchar_t *directory) {
    const auto info = make_discovery_info(NVSDK_NGX_Feature_SuperSampling, directory);
    NVSDK_NGX_FeatureRequirement requirements{};
    return NVSDK_NGX_SUCCEED(NVSDK_NGX_D3D12_GetFeatureRequirements(adapter, &info, &requirements)) &&
        requirements.FeatureSupported == NVSDK_NGX_FeatureSupportResult_Supported;
}

extern "C" __declspec(dllexport) void *VcsDx12DlssInitialize(ID3D12Device *device,
                                                            const wchar_t *directory) {
    if (!acquire_ngx_device(device, directory)) return nullptr;
    auto context = std::make_unique<DlssSrContext>();
    context->device = device;
    if (NVSDK_NGX_FAILED(NVSDK_NGX_D3D12_GetCapabilityParameters(&context->parameters))) return nullptr;
    int available = 0;
    if (NVSDK_NGX_FAILED(NVSDK_NGX_Parameter_GetI(context->parameters,
            NVSDK_NGX_Parameter_SuperSampling_Available, &available)) || !available) return nullptr;
    // The adapter and launch override are fixed for the lifetime of this device.
    // Keep DXGI factory creation and adapter enumeration out of frame submission.
    context->render_preset = select_dlss_preset(device, context->preset_label,
                                               context->device_id, context->vram_mb);
    return context.release();
}

extern "C" __declspec(dllexport) void VcsDx12DlssReleaseFeature(void *state) {
    if (!state) return;
    static_cast<DlssSrContext *>(state)->release_feature();
}

extern "C" __declspec(dllexport) bool VcsDx12DlssEvaluate(
    void *state, ID3D12GraphicsCommandList *command, const vcs::Dx12DlssFrame *frame) {
    auto &context = *static_cast<DlssSrContext *>(state);
    bool reset = frame->reset;
    const bool config_changed = context.feature && (
        context.in_width != frame->width ||
        context.in_height != frame->height ||
        context.out_width != frame->output_width ||
        context.out_height != frame->output_height ||
        context.quality != frame->quality);
    if (config_changed) context.release_feature();
    if (!context.feature) {
        NVSDK_NGX_DLSS_Create_Params create{};
        const int desired_preset = context.render_preset;
        create.Feature.InWidth = frame->width;
        create.Feature.InHeight = frame->height;
        create.Feature.InTargetWidth = frame->output_width;
        create.Feature.InTargetHeight = frame->output_height;
        create.Feature.InPerfQualityValue = frame->quality == 1u ? NVSDK_NGX_PerfQuality_Value_Balanced :
            frame->quality == 3u ? NVSDK_NGX_PerfQuality_Value_DLAA : NVSDK_NGX_PerfQuality_Value_MaxQuality;
        create.InFeatureCreateFlags = NVSDK_NGX_DLSS_Feature_Flags_DepthInverted |
                                      NVSDK_NGX_DLSS_Feature_Flags_MVLowRes;
        NVSDK_NGX_Parameter_SetI(context.parameters, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, desired_preset);
        NVSDK_NGX_Parameter_SetI(context.parameters, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality, desired_preset);
        NVSDK_NGX_Parameter_SetI(context.parameters, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced, desired_preset);
        NVSDK_NGX_Parameter_SetI(context.parameters, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance, desired_preset);
        const auto result = NGX_D3D12_CREATE_DLSS_EXT(command, 1, 1, &context.feature,
                                                      context.parameters, &create);
        if (NVSDK_NGX_FAILED(result)) {
            std::fprintf(stderr, "[DLSS DX12] create result=0x%08x\n", static_cast<unsigned>(result));
            return false;
        }
        context.in_width = frame->width;
        context.in_height = frame->height;
        context.out_width = frame->output_width;
        context.out_height = frame->output_height;
        context.quality = frame->quality;
        std::fprintf(stderr,
            "[DLSS DX12] created feature in=%ux%u out=%ux%u quality=%u preset=%s device=0x%04x vram=%lluMB\n",
            frame->width, frame->height, frame->output_width, frame->output_height,
            frame->quality, context.preset_label, context.device_id, context.vram_mb);
        reset = true;
    }
    NVSDK_NGX_D3D12_DLSS_Eval_Params eval{};
    eval.Feature.pInColor = frame->color;
    eval.Feature.pInOutput = frame->output;
    eval.pInDepth = frame->depth;
    eval.pInMotionVectors = frame->motion;
    eval.InJitterOffsetX = frame->jitter_x;
    eval.InJitterOffsetY = frame->jitter_y;
    eval.InRenderSubrectDimensions = {frame->width, frame->height};
    eval.InReset = reset ? 1 : 0;
    const auto result = NGX_D3D12_EVALUATE_DLSS_EXT(command, context.feature, context.parameters, &eval);
    if (NVSDK_NGX_FAILED(result))
        std::fprintf(stderr, "[DLSS DX12] evaluate result=0x%08x\n", static_cast<unsigned>(result));
    return NVSDK_NGX_SUCCEED(result);
}

extern "C" __declspec(dllexport) void VcsDx12DlssShutdown(void *state) {
    delete static_cast<DlssSrContext *>(state);
}

extern "C" __declspec(dllexport) void VcsDx12DlssCloseProcess(void *state) {
    auto *context = static_cast<DlssSrContext *>(state);
    if (context) context->process_exiting = true;
    delete context;
}

extern "C" __declspec(dllexport) bool VcsDx12DlssFgSupported(IDXGIAdapter *adapter,
                                                             const wchar_t *directory,
                                                             int *out_support_result) {
    const auto info = make_discovery_info(NVSDK_NGX_Feature_FrameGeneration, directory);
    NVSDK_NGX_FeatureRequirement requirements{};
    const auto res = NVSDK_NGX_D3D12_GetFeatureRequirements(adapter, &info, &requirements);
    const int support = NVSDK_NGX_SUCCEED(res) ? static_cast<int>(requirements.FeatureSupported) : -1;
    if (out_support_result) *out_support_result = support;
    std::fprintf(stderr, "[DLSS-FG DX12] discovery result=0x%08x support=%d min_hw_arch=0x%x\n",
                 static_cast<unsigned>(res), support, requirements.MinHWArchitecture);
    return NVSDK_NGX_SUCCEED(res) &&
        requirements.FeatureSupported == NVSDK_NGX_FeatureSupportResult_Supported;
}

extern "C" __declspec(dllexport) void *VcsDx12DlssFgInitialize(ID3D12Device *device,
                                                              const wchar_t *directory) {
    if (!acquire_ngx_device(device, directory)) return nullptr;
    auto context = std::make_unique<DlssFgContext>();
    context->device = device;
    if (NVSDK_NGX_FAILED(NVSDK_NGX_D3D12_GetCapabilityParameters(&context->parameters))) return nullptr;
    int available = 0;
    if (NVSDK_NGX_FAILED(NVSDK_NGX_Parameter_GetI(context->parameters,
            NVSDK_NGX_Parameter_FrameGeneration_Available, &available)) || !available) {
        std::fprintf(stderr, "[DLSS-FG DX12] FrameGeneration.Available=%d\n", available);
        return nullptr;
    }
    return context.release();
}

extern "C" __declspec(dllexport) bool VcsDx12DlssFgEvaluate(
    void *state, ID3D12GraphicsCommandList *command, const vcs::Dx12DlssFgFrame *frame) {
    auto &context = *static_cast<DlssFgContext *>(state);
    bool reset = frame->reset;
    const bool config_changed = context.feature && (
        context.swap_width != frame->swap_width ||
        context.swap_height != frame->swap_height ||
        context.render_width != frame->render_width ||
        context.render_height != frame->render_height ||
        context.backbuffer_format != frame->backbuffer_format);
    if (config_changed) context.release_feature();
    if (!context.feature) {
        NVSDK_NGX_DLSSG_Create_Params create{};
        create.Width = frame->swap_width;
        create.Height = frame->swap_height;
        create.NativeBackbufferFormat = frame->backbuffer_format;
        create.RenderWidth = frame->render_width;
        create.RenderHeight = frame->render_height;
        create.DynamicResolutionScaling = false;
        const auto result = NGX_D3D12_CREATE_DLSSG(command, 1, 1, &context.feature,
                                                   context.parameters, &create);
        if (NVSDK_NGX_FAILED(result)) {
            std::fprintf(stderr, "[DLSS-FG DX12] create result=0x%08x\n", static_cast<unsigned>(result));
            return false;
        }
        context.swap_width = frame->swap_width;
        context.swap_height = frame->swap_height;
        context.render_width = frame->render_width;
        context.render_height = frame->render_height;
        context.backbuffer_format = frame->backbuffer_format;
        reset = true;
    }
    NVSDK_NGX_Parameter_SetULL(context.parameters, NVSDK_NGX_DLSSG_Parameter_BackbufferFrameID, frame->frame_id);
    NVSDK_NGX_D3D12_DLSSG_Eval_Params eval{};
    eval.pBackbuffer = frame->backbuffer;
    eval.pHudless = frame->hudless;
    eval.pDepth = frame->depth;
    eval.pMVecs = frame->motion;
    eval.pOutputInterpFrame = frame->output_interpolated;
    eval.pOutputDisableInterpolation = frame->output_disable_flag;

    NVSDK_NGX_DLSSG_Opt_Eval_Params opt{};
    opt.multiFrameCount = 1u;
    opt.multiFrameIndex = 1u;
    std::memcpy(opt.cameraViewToClip, frame->camera_view_to_clip, sizeof(opt.cameraViewToClip));
    std::memcpy(opt.clipToCameraView, frame->clip_to_camera_view, sizeof(opt.clipToCameraView));
    std::memcpy(opt.clipToPrevClip, frame->clip_to_prev_clip, sizeof(opt.clipToPrevClip));
    std::memcpy(opt.prevClipToClip, frame->prev_clip_to_clip, sizeof(opt.prevClipToClip));
    opt.jitterOffset[0] = frame->jitter_x;
    opt.jitterOffset[1] = frame->jitter_y;
    opt.mvecScale[0] = frame->mvec_scale_x;
    opt.mvecScale[1] = frame->mvec_scale_y;
    std::memcpy(opt.cameraPos, frame->camera_pos, sizeof(opt.cameraPos));
    std::memcpy(opt.cameraUp, frame->camera_up, sizeof(opt.cameraUp));
    std::memcpy(opt.cameraRight, frame->camera_right, sizeof(opt.cameraRight));
    std::memcpy(opt.cameraFwd, frame->camera_fwd, sizeof(opt.cameraFwd));
    opt.cameraNear = frame->camera_near;
    opt.cameraFar = frame->camera_far;
    opt.cameraFOV = frame->camera_fov;
    opt.cameraAspectRatio = frame->camera_aspect;
    opt.colorBuffersHDR = false;
    opt.depthInverted = true;
    opt.cameraMotionIncluded = true;
    opt.reset = reset;
    opt.mvecsSubrectBase = {0, 0};
    opt.mvecsSubrectSize = {frame->render_width, frame->render_height};
    opt.depthSubrectBase = {0, 0};
    opt.depthSubrectSize = {frame->render_width, frame->render_height};
    opt.backbufferSubrectBase = {frame->subrect_x, frame->subrect_y};
    opt.backbufferSubrectSize = {frame->subrect_w, frame->subrect_h};
    opt.hudLessSubrectBase = {frame->subrect_x, frame->subrect_y};
    opt.hudLessSubrectSize = {frame->subrect_w, frame->subrect_h};
    opt.outputInterpSubrectBase = {frame->subrect_x, frame->subrect_y};
    opt.outputInterpSubrectSize = {frame->subrect_w, frame->subrect_h};
    const auto result = NGX_D3D12_EVALUATE_DLSSG(command, context.feature, context.parameters, &eval, &opt);
    if (NVSDK_NGX_FAILED(result))
        std::fprintf(stderr, "[DLSS-FG DX12] evaluate result=0x%08x\n", static_cast<unsigned>(result));
    return NVSDK_NGX_SUCCEED(result);
}

extern "C" __declspec(dllexport) void VcsDx12DlssFgShutdown(void *state) {
    delete static_cast<DlssFgContext *>(state);
}

extern "C" __declspec(dllexport) void VcsDx12DlssFgCloseProcess(void *state) {
    auto *context = static_cast<DlssFgContext *>(state);
    if (context) context->process_exiting = true;
    delete context;
}
