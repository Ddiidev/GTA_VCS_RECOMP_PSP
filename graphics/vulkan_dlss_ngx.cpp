// Built with MSVC because the NVIDIA NGX parameter interface uses its C++ ABI.
#include "vulkan_dlss.hpp"

#include <cstdio>
#include <memory>
#include <nvsdk_ngx_helpers_vk.h>

namespace {
constexpr const char *project_id = "a0f57b54-1daf-4934-90ae-c4035c19df04";
constexpr const char *version = "VCSNative Vulkan";

struct NgxContext {
    VkDevice device{};
    NVSDK_NGX_Parameter *params{};
    NVSDK_NGX_Handle *feature{};
    ~NgxContext() {
        if (feature) NVSDK_NGX_VULKAN_ReleaseFeature(feature);
        if (params) NVSDK_NGX_VULKAN_DestroyParameters(params);
        if (device) NVSDK_NGX_VULKAN_Shutdown1(device);
    }
};

NVSDK_NGX_FeatureDiscoveryInfo discovery(const wchar_t *directory) {
    NVSDK_NGX_FeatureDiscoveryInfo info{};
    info.SDKVersion = NVSDK_NGX_Version_API;
    info.FeatureID = NVSDK_NGX_Feature_SuperSampling;
    info.Identifier.IdentifierType = NVSDK_NGX_Application_Identifier_Type_Project_Id;
    info.Identifier.v.ProjectDesc = {project_id, NVSDK_NGX_ENGINE_TYPE_CUSTOM, version};
    info.ApplicationDataPath = directory;
    return info;
}

NVSDK_NGX_Resource_VK image(const vcs::VulkanDlssImage &value, VkImageAspectFlags aspect, bool writable = false) {
    return NVSDK_NGX_Create_ImageView_Resource_VK(value.view, value.image, {aspect, 0, 1, 0, 1},
                                                  value.format, value.width, value.height, writable);
}
} // namespace

extern "C" __declspec(dllexport) bool VcsNgxSupported(VkInstance instance, VkPhysicalDevice physical,
    const wchar_t *directory) {
    const auto info = discovery(directory);
    NVSDK_NGX_FeatureRequirement requirements{};
    return NVSDK_NGX_SUCCEED(NVSDK_NGX_VULKAN_GetFeatureRequirements(instance, physical, &info, &requirements)) &&
           requirements.FeatureSupported == NVSDK_NGX_FeatureSupportResult_Supported;
}

extern "C" __declspec(dllexport) bool VcsNgxExtensions(VkInstance instance, VkPhysicalDevice physical,
    const wchar_t *directory, std::uint32_t *count, const VkExtensionProperties **properties) {
    VkExtensionProperties *extensions = nullptr;
    const auto info = discovery(directory);
    const auto result = instance ? NVSDK_NGX_VULKAN_GetFeatureDeviceExtensionRequirements(instance, physical,
        &info, count, &extensions) : NVSDK_NGX_VULKAN_GetFeatureInstanceExtensionRequirements(&info, count, &extensions);
    *properties = extensions;
    return NVSDK_NGX_SUCCEED(result);
}

extern "C" __declspec(dllexport) void *VcsNgxInitialize(VkInstance instance, VkPhysicalDevice physical,
    VkDevice device, PFN_vkGetInstanceProcAddr get_instance, PFN_vkGetDeviceProcAddr get_device,
    const wchar_t *directory) {
    if (!VcsNgxSupported(instance, physical, directory)) return nullptr;
    auto context = std::make_unique<NgxContext>();
    const auto result = NVSDK_NGX_VULKAN_Init_with_ProjectID(project_id, NVSDK_NGX_ENGINE_TYPE_CUSTOM,
        version, directory, instance, physical, device, get_instance, get_device);
    if (NVSDK_NGX_FAILED(result)) {
        std::fprintf(stderr, "[DLSS] NGX init result=0x%08x\n", static_cast<unsigned>(result));
        return nullptr;
    }
    context->device = device;
    if (NVSDK_NGX_FAILED(NVSDK_NGX_VULKAN_GetCapabilityParameters(&context->params))) return nullptr;
    int available = 0;
    if (NVSDK_NGX_FAILED(NVSDK_NGX_Parameter_GetI(context->params, NVSDK_NGX_Parameter_SuperSampling_Available,
                                                &available)) || !available) return nullptr;
    return context.release();
}

extern "C" __declspec(dllexport) bool VcsNgxEvaluate(void *state, VkCommandBuffer command,
    const vcs::VulkanDlssImage *color, const vcs::VulkanDlssImage *depth, const vcs::VulkanDlssImage *motion,
    const vcs::VulkanDlssImage *bias, const vcs::VulkanDlssImage *out, float x, float y, bool reset, int preset) {
    auto &context = *static_cast<NgxContext *>(state);
    if (!context.feature) {
        NVSDK_NGX_DLSS_Create_Params create{};
        create.Feature.InWidth = color->width;
        create.Feature.InHeight = color->height;
        create.Feature.InTargetWidth = out->width;
        create.Feature.InTargetHeight = out->height;
        create.Feature.InPerfQualityValue = preset == 1 ? NVSDK_NGX_PerfQuality_Value_Balanced :
            (preset == 3 ? NVSDK_NGX_PerfQuality_Value_DLAA : NVSDK_NGX_PerfQuality_Value_MaxQuality);
        create.InFeatureCreateFlags = NVSDK_NGX_DLSS_Feature_Flags_DepthInverted |
                                      NVSDK_NGX_DLSS_Feature_Flags_MVLowRes;
        const auto result = NGX_VULKAN_CREATE_DLSS_EXT1(context.device, command, 1, 1, &context.feature,
                                                       context.params, &create);
        if (NVSDK_NGX_FAILED(result)) {
            std::fprintf(stderr, "[DLSS] NGX create result=0x%08x\n", static_cast<unsigned>(result));
            return false;
        }
        reset = true;
    }
    auto color_image = image(*color, VK_IMAGE_ASPECT_COLOR_BIT);
    auto depth_image = image(*depth, VK_IMAGE_ASPECT_DEPTH_BIT);
    auto motion_image = image(*motion, VK_IMAGE_ASPECT_COLOR_BIT);
    auto bias_image = image(*bias, VK_IMAGE_ASPECT_COLOR_BIT);
    auto out_image = image(*out, VK_IMAGE_ASPECT_COLOR_BIT, true);
    NVSDK_NGX_VK_DLSS_Eval_Params eval{};
    eval.Feature.pInColor = &color_image;
    eval.Feature.pInOutput = &out_image;
    eval.pInDepth = &depth_image;
    eval.pInMotionVectors = &motion_image;
    eval.pInBiasCurrentColorMask = bias->image ? &bias_image : nullptr;
    eval.InJitterOffsetX = x;
    eval.InJitterOffsetY = y;
    eval.InRenderSubrectDimensions = {color->width, color->height};
    eval.InReset = reset ? 1 : 0;
    const auto result = NGX_VULKAN_EVALUATE_DLSS_EXT(command, context.feature, context.params, &eval);
    if (NVSDK_NGX_FAILED(result))
        std::fprintf(stderr, "[DLSS] NGX evaluate result=0x%08x\n", static_cast<unsigned>(result));
    return NVSDK_NGX_SUCCEED(result);
}

extern "C" __declspec(dllexport) void VcsNgxShutdown(void *state) {
    delete static_cast<NgxContext *>(state);
}
