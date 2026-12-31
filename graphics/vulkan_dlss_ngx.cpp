// Built with MSVC because the NVIDIA NGX parameter interface uses its C++ ABI.
#include "vulkan_dlss.hpp"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <string>
#include <nvsdk_ngx_helpers_vk.h>

namespace {
constexpr const char *project_id = "a0f57b54-1daf-4934-90ae-c4035c19df04";
constexpr const char *version = "VCSNative Vulkan";

std::mutex g_ngx_mutex;
VkDevice g_ngx_device{};
unsigned g_ngx_refcount{};

bool acquire_ngx_device(VkInstance instance, VkPhysicalDevice physical, VkDevice device,
                        PFN_vkGetInstanceProcAddr get_instance,
                        PFN_vkGetDeviceProcAddr get_device, const wchar_t *directory) {
    if (!device) return false;
    std::lock_guard<std::mutex> lock(g_ngx_mutex);
    if (g_ngx_refcount > 0u) {
        if (g_ngx_device != device) {
            std::fprintf(stderr, "[DLSS Vulkan] NGX already active on another device\n");
            return false;
        }
        ++g_ngx_refcount;
        return true;
    }
    const auto result = NVSDK_NGX_VULKAN_Init_with_ProjectID(
        project_id, NVSDK_NGX_ENGINE_TYPE_CUSTOM, version, directory, instance, physical,
        device, get_instance, get_device);
    if (NVSDK_NGX_FAILED(result)) {
        std::fprintf(stderr, "[DLSS] NGX init result=0x%08x\n", static_cast<unsigned>(result));
        return false;
    }
    g_ngx_device = device;
    g_ngx_refcount = 1u;
    return true;
}

void release_ngx_device(VkDevice device, bool process_exiting) {
    if (!device) return;
    std::lock_guard<std::mutex> lock(g_ngx_mutex);
    if (g_ngx_device != device || g_ngx_refcount == 0u) return;
    --g_ngx_refcount;
    if (g_ngx_refcount == 0u) {
        g_ngx_device = nullptr;
        if (!process_exiting) NVSDK_NGX_VULKAN_Shutdown1(device);
    }
}

std::string lower_copy(const char *text) {
    std::string out;
    if (!text) return out;
    for (const char *p = text; *p; ++p)
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(*p))));
    return out;
}

int select_dlss_preset(VkInstance instance, VkPhysicalDevice physical,
                       PFN_vkGetInstanceProcAddr get_instance, const char *&label,
                       unsigned &device_id, unsigned long long &dedicated_vram_mb) {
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
    if (instance && physical && get_instance) {
        const auto get_props = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
            get_instance(instance, "vkGetPhysicalDeviceProperties"));
        const auto get_mem = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
            get_instance(instance, "vkGetPhysicalDeviceMemoryProperties"));
        if (get_props) {
            VkPhysicalDeviceProperties props{};
            get_props(physical, &props);
            device_id = props.deviceID;
        }
        if (get_mem) {
            VkPhysicalDeviceMemoryProperties mem{};
            get_mem(physical, &mem);
            for (std::uint32_t i = 0; i < mem.memoryHeapCount; ++i) {
                if (mem.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
                    dedicated_vram_mb += mem.memoryHeaps[i].size / (1024ull * 1024ull);
            }
        }
    }
    if (device_id == 0u || device_id < 0x2680u || dedicated_vram_mb < 7168ull) {
        label = "default";
        return NVSDK_NGX_DLSS_Hint_Render_Preset_Default;
    }
    label = "K";
    return NVSDK_NGX_DLSS_Hint_Render_Preset_K;
}

struct NgxContext {
    VkDevice device{};
    NVSDK_NGX_Parameter *params{};
    NVSDK_NGX_Handle *feature{};
    unsigned render_width{};
    unsigned render_height{};
    unsigned output_width{};
    unsigned output_height{};
    int quality_preset{};
    int render_preset{NVSDK_NGX_DLSS_Hint_Render_Preset_Default};
    const char *preset_label{"default"};
    unsigned device_id{};
    unsigned long long vram_mb{};
    bool process_exiting{};

    void release_feature() {
        if (feature) {
            NVSDK_NGX_VULKAN_ReleaseFeature(feature);
            feature = nullptr;
        }
    }

    ~NgxContext() {
        release_feature();
        if (params && !process_exiting) NVSDK_NGX_VULKAN_DestroyParameters(params);
        if (device) release_ngx_device(device, process_exiting);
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
    if (!acquire_ngx_device(instance, physical, device, get_instance, get_device, directory))
        return nullptr;
    auto context = std::make_unique<NgxContext>();
    context->device = device;
    if (NVSDK_NGX_FAILED(NVSDK_NGX_VULKAN_GetCapabilityParameters(&context->params))) return nullptr;
    int available = 0;
    if (NVSDK_NGX_FAILED(NVSDK_NGX_Parameter_GetI(context->params, NVSDK_NGX_Parameter_SuperSampling_Available,
                                                &available)) || !available) return nullptr;
    context->render_preset = select_dlss_preset(instance, physical, get_instance,
                                                context->preset_label, context->device_id, context->vram_mb);
    return context.release();
}

extern "C" __declspec(dllexport) void VcsNgxReleaseFeature(void *state) {
    if (!state) return;
    static_cast<NgxContext *>(state)->release_feature();
}

extern "C" __declspec(dllexport) bool VcsNgxEvaluate(void *state, VkCommandBuffer command,
    const vcs::VulkanDlssImage *color, const vcs::VulkanDlssImage *depth, const vcs::VulkanDlssImage *motion,
    const vcs::VulkanDlssImage *bias, const vcs::VulkanDlssImage *out, float x, float y, bool reset, int preset) {
    auto &context = *static_cast<NgxContext *>(state);
    const bool config_changed = context.feature && (
        context.render_width != color->width || context.render_height != color->height ||
        context.output_width != out->width || context.output_height != out->height ||
        context.quality_preset != preset);
    if (config_changed) context.release_feature();
    if (!context.feature) {
        const int desired_preset = context.render_preset;
        NVSDK_NGX_Parameter_SetI(context.params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, desired_preset);
        NVSDK_NGX_Parameter_SetI(context.params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality, desired_preset);
        NVSDK_NGX_Parameter_SetI(context.params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced, desired_preset);
        NVSDK_NGX_Parameter_SetI(context.params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance, desired_preset);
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
        context.render_width = color->width;
        context.render_height = color->height;
        context.output_width = out->width;
        context.output_height = out->height;
        context.quality_preset = preset;
        std::fprintf(stderr,
            "[DLSS Vulkan] created feature in=%ux%u out=%ux%u quality=%d preset=%s device=0x%04x vram=%lluMB\n",
            context.render_width, context.render_height, context.output_width, context.output_height,
            context.quality_preset, context.preset_label, context.device_id, context.vram_mb);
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

extern "C" __declspec(dllexport) void VcsNgxShutdownForExit(void *state) {
    auto *context = static_cast<NgxContext *>(state);
    if (context) context->process_exiting = true;
    delete context;
}
