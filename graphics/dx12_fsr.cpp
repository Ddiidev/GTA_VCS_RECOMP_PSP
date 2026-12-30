#include "dx12_fsr.hpp"

#include <cstdint>
#include <utility>

#if VCS_HAS_DX12_FSR_SDK
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <api/include/dx12/ffx_api_dx12.h>
#include <upscalers/include/ffx_upscale.h>
#endif

namespace vcs {

#if VCS_HAS_DX12_FSR_SDK
struct Dx12Fsr::Context {
    HMODULE loader{};
    PfnFfxCreateContext create{};
    PfnFfxDestroyContext destroy{};
    PfnFfxDispatch dispatch{};
    PfnFfxQuery query{};
    ffxContext effect{};
    const char *version{"FSR temporal"};

    ~Context() {
        if (effect) destroy(&effect, nullptr);
        if (loader) FreeLibrary(loader);
    }
};
#else
struct Dx12Fsr::Context {};
#endif

Dx12Fsr::Dx12Fsr() = default;
Dx12Fsr::~Dx12Fsr() = default;
Dx12Fsr::Dx12Fsr(Dx12Fsr &&) noexcept = default;
Dx12Fsr &Dx12Fsr::operator=(Dx12Fsr &&) noexcept = default;

bool Dx12Fsr::load(ID3D12Device *device) {
#if VCS_HAS_DX12_FSR_SDK
    auto context = std::make_unique<Context>();
    context->loader = LoadLibraryExW(L"amd_fidelityfx_loader_dx12.dll", nullptr,
        LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!context->loader) return false;
    const auto entry = [&](const char *name) { return GetProcAddress(context->loader, name); };
    context->create = reinterpret_cast<PfnFfxCreateContext>(entry("ffxCreateContext"));
    context->destroy = reinterpret_cast<PfnFfxDestroyContext>(entry("ffxDestroyContext"));
    context->dispatch = reinterpret_cast<PfnFfxDispatch>(entry("ffxDispatch"));
    context->query = reinterpret_cast<PfnFfxQuery>(entry("ffxQuery"));
    if (!context->create || !context->destroy || !context->dispatch || !context->query) return false;

    std::uint64_t count = 0;
    ffxQueryDescGetVersions versions{{FFX_API_QUERY_DESC_TYPE_GET_VERSIONS, nullptr},
        FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE, device, &count};
    if (context->query(nullptr, &versions.header) != FFX_API_RETURN_OK || count == 0) return false;
    context_ = std::move(context);
    return true;
#else
    (void)device;
    return false;
#endif
}

bool Dx12Fsr::initialize(ID3D12Device *device, unsigned width, unsigned height,
                         unsigned output_width, unsigned output_height, std::string &error) {
#if VCS_HAS_DX12_FSR_SDK
    if (!context_) return false;
    if (context_->effect) {
        context_->destroy(&context_->effect, nullptr);
        context_->effect = nullptr;
    }
    ffxCreateBackendDX12Desc backend{{FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12, nullptr}, device};
    ffxCreateContextDescUpscaleVersion api_version{
        {FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION, &backend.header}, FFX_UPSCALER_VERSION};
    ffxCreateContextDescUpscale create{{FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE, &api_version.header},
        FFX_UPSCALE_ENABLE_DEPTH_INVERTED | FFX_UPSCALE_ENABLE_AUTO_EXPOSURE,
        {width, height}, {output_width, output_height}, nullptr};
    const auto result = context_->create(&context_->effect, &create.header, nullptr);
    if (result != FFX_API_RETURN_OK) {
        error = "FSR context creation failed (" + std::to_string(result) + ")";
        return false;
    }
    ffxQueryGetProviderVersion provider{{FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION, nullptr}};
    if (context_->query(&context_->effect, &provider.header) == FFX_API_RETURN_OK && provider.versionName)
        context_->version = provider.versionName;
    return true;
#else
    (void)device; (void)width; (void)height; (void)output_width; (void)output_height;
    error = "AMD FSR SDK unavailable";
    return false;
#endif
}

bool Dx12Fsr::evaluate(ID3D12GraphicsCommandList *command, const Dx12FsrFrame &frame,
                       std::string &error) {
#if VCS_HAS_DX12_FSR_SDK
    ffxDispatchDescUpscale dispatch{{FFX_API_DISPATCH_DESC_TYPE_UPSCALE, nullptr}};
    dispatch.commandList = command;
    dispatch.color = ffxApiGetResourceDX12(frame.color);
    dispatch.depth = ffxApiGetResourceDX12(frame.depth);
    dispatch.motionVectors = ffxApiGetResourceDX12(frame.motion);
    dispatch.output = ffxApiGetResourceDX12(frame.output, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
    dispatch.jitterOffset = {frame.jitter_x, frame.jitter_y};
    dispatch.motionVectorScale = {1.0f, 1.0f};
    dispatch.renderSize = {frame.width, frame.height};
    dispatch.upscaleSize = {frame.output_width, frame.output_height};
    dispatch.frameTimeDelta = frame.milliseconds;
    dispatch.preExposure = 1.0f;
    dispatch.reset = frame.reset;
    dispatch.cameraNear = frame.near_plane;
    dispatch.cameraFar = frame.far_plane;
    dispatch.cameraFovAngleVertical = frame.vertical_fov;
    dispatch.viewSpaceToMetersFactor = 1.0f;
    const auto result = context_->dispatch(&context_->effect, &dispatch.header);
    if (result != FFX_API_RETURN_OK)
        error = "FSR dispatch failed (" + std::to_string(result) + ")";
    return result == FFX_API_RETURN_OK;
#else
    (void)command; (void)frame;
    error = "AMD FSR SDK unavailable";
    return false;
#endif
}

const char *Dx12Fsr::version() const noexcept {
#if VCS_HAS_DX12_FSR_SDK
    if (context_) return context_->version;
#endif
    return "FSR temporal";
}

} // namespace vcs
