#include "vulkan_fsr.hpp"

#if VCS_HAS_FSR_SDK
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <api/include/vk/ffx_api_vk.h>
#include <upscalers/include/ffx_upscale.h>

#include <cstdio>
#endif

namespace vcs {

#if VCS_HAS_FSR_SDK
namespace {
FfxApiResource resource(const VulkanDlssImage &image, VkImageUsageFlags usage, std::uint32_t state) {
    VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = image.format;
    info.extent = {image.width, image.height, 1};
    info.mipLevels = info.arrayLayers = 1;
    info.usage = usage;
    return ffxApiGetResourceVK(image.image, ffxApiGetImageResourceDescriptionVK(image.image, info, 0), state);
}
} // namespace

struct VulkanFsr::Context {
    HMODULE loader{};
    PfnFfxCreateContext create{};
    PfnFfxDestroyContext destroy{};
    PfnFfxDispatch dispatch{};
    PfnFfxQuery query{};
    ffxContext effect{};
    const char *version{"temporal"};

    ~Context() {
        if (effect) destroy(&effect, nullptr);
        if (loader) FreeLibrary(loader);
    }
};
#else
struct VulkanFsr::Context {};
#endif

VulkanFsr::VulkanFsr() = default;
VulkanFsr::~VulkanFsr() = default;

bool VulkanFsr::initialize(VkPhysicalDevice physical, VkDevice device, bool requested,
                           std::uint32_t width, std::uint32_t height, std::uint32_t output_width,
                           std::uint32_t output_height) {
#if VCS_HAS_FSR_SDK
    auto context = std::make_unique<Context>();
    context->loader = LoadLibraryExW(L"amd_fidelityfx_loader_vk.dll", nullptr, LOAD_LIBRARY_SEARCH_APPLICATION_DIR);
    if (!context->loader) return false;
    const auto entry = [&](const char *name) { return GetProcAddress(context->loader, name); };
    context->create = reinterpret_cast<PfnFfxCreateContext>(entry("ffxCreateContext"));
    context->destroy = reinterpret_cast<PfnFfxDestroyContext>(entry("ffxDestroyContext"));
    context->dispatch = reinterpret_cast<PfnFfxDispatch>(entry("ffxDispatch"));
    context->query = reinterpret_cast<PfnFfxQuery>(entry("ffxQuery"));
    if (!context->create || !context->destroy || !context->dispatch || !context->query) return false;

    ffxCreateBackendVKDesc backend{{FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK, nullptr},
                                   {device, physical, vkGetDeviceProcAddr}};
    std::uint64_t version_count = 0;
    ffxQueryDescGetVersions versions{{FFX_API_QUERY_DESC_TYPE_GET_VERSIONS, nullptr},
                                    FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE, &backend.deviceContext,
                                    &version_count};
    if (context->query(nullptr, &versions.header) != FFX_API_RETURN_OK || !version_count) return false;
    if (!requested) return true;

    ffxCreateContextDescUpscaleVersion api_version{{FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION, &backend.header},
                                                  FFX_UPSCALER_VERSION};
    ffxCreateContextDescUpscale create{{FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE, &api_version.header},
                                      FFX_UPSCALE_ENABLE_DEPTH_INVERTED | FFX_UPSCALE_ENABLE_AUTO_EXPOSURE,
                                      {width, height}, {output_width, output_height}, nullptr};
    const auto created = context->create(&context->effect, &create.header, nullptr);
    if (created != FFX_API_RETURN_OK) {
        std::fprintf(stderr, "[FSR] context creation failed (%u)\n", created);
        return false;
    }
    ffxQueryGetProviderVersion provider{{FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION, nullptr}};
    if (context->query(&context->effect, &provider.header) == FFX_API_RETURN_OK && provider.versionName)
        context->version = provider.versionName;
    context_ = std::move(context);
    return true;
#else
    (void)physical; (void)device; (void)requested;
    (void)width; (void)height; (void)output_width; (void)output_height;
    return false;
#endif
}

bool VulkanFsr::evaluate(VkCommandBuffer command, const VulkanDlssImage &color, const VulkanDlssImage &depth,
                         const VulkanDlssImage &motion, const VulkanDlssImage &reactive, const VulkanDlssImage &output,
                         float jitter_x, float jitter_y, float milliseconds, float near_plane, float far_plane,
                         float vertical_fov, bool reset) {
#if VCS_HAS_FSR_SDK
    if (!context_) return false;
    ffxDispatchDescUpscale args{{FFX_API_DISPATCH_DESC_TYPE_UPSCALE, nullptr}};
    args.commandList = command;
    args.color = resource(color, VK_IMAGE_USAGE_SAMPLED_BIT, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    args.depth = resource(depth, VK_IMAGE_USAGE_SAMPLED_BIT, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    args.motionVectors = resource(motion, VK_IMAGE_USAGE_SAMPLED_BIT, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    args.reactive = resource(reactive, VK_IMAGE_USAGE_SAMPLED_BIT, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    args.output = resource(output, VK_IMAGE_USAGE_STORAGE_BIT, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
    args.jitterOffset = {jitter_x, jitter_y};
    args.motionVectorScale = {1.0f, 1.0f};
    args.renderSize = {color.width, color.height};
    args.upscaleSize = {output.width, output.height};
    args.frameTimeDelta = milliseconds;
    args.preExposure = 1.0f;
    args.reset = reset;
    args.cameraNear = near_plane;
    args.cameraFar = far_plane;
    args.cameraFovAngleVertical = vertical_fov;
    args.viewSpaceToMetersFactor = 1.0f;
    const auto result = context_->dispatch(&context_->effect, &args.header);
    if (result != FFX_API_RETURN_OK)
        std::fprintf(stderr, "[FSR] dispatch failed (%u)\n", result);
    return result == FFX_API_RETURN_OK;
#else
    (void)command; (void)color; (void)depth; (void)motion; (void)reactive; (void)output;
    (void)jitter_x; (void)jitter_y; (void)milliseconds; (void)near_plane; (void)far_plane;
    (void)vertical_fov; (void)reset;
    return false;
#endif
}

const char *VulkanFsr::version() const noexcept {
#if VCS_HAS_FSR_SDK
    if (context_) return context_->version;
#endif
    return "temporal";
}

} // namespace vcs
