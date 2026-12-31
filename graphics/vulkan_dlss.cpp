#include "vulkan_dlss.hpp"

#if defined(_WIN32) && VCS_HAS_DLSS_SDK
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <filesystem>

namespace {
template <typename Function>
Function symbol(void *module, const char *name) {
    return reinterpret_cast<Function>(GetProcAddress(static_cast<HMODULE>(module), name));
}
} // namespace
#endif

namespace vcs {

VulkanDlss::~VulkanDlss() { shutdown(); }

bool VulkanDlss::open() {
#if defined(_WIN32) && VCS_HAS_DLSS_SDK
    if (!module_) {
        wchar_t executable[32768];
        const auto size = GetModuleFileNameW(nullptr, executable, 32768);
        if (!size || size >= 32768) return false;
        const auto directory = std::filesystem::path(executable).parent_path();
        directory_ = directory.native();
        module_ = LoadLibraryExW((directory / L"VcsDlssBridge.dll").c_str(), nullptr,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    }
    return module_ != nullptr;
#else
    return false;
#endif
}

bool VulkanDlss::extensions(VkInstance instance, VkPhysicalDevice physical, std::vector<std::string> &names) {
#if defined(_WIN32) && VCS_HAS_DLSS_SDK
    if (!open()) return false;
    using Query = bool (*)(VkInstance, VkPhysicalDevice, const wchar_t *, std::uint32_t *,
                           const VkExtensionProperties **);
    const auto query = symbol<Query>(module_, "VcsNgxExtensions");
    std::uint32_t count{};
    const VkExtensionProperties *properties{};
    if (!query || !query(instance, physical, directory_.c_str(), &count, &properties)) return false;
    for (std::uint32_t i = 0; i < count; ++i) names.emplace_back(properties[i].extensionName);
    return true;
#else
    (void)instance; (void)physical; (void)names;
    return false;
#endif
}

bool VulkanDlss::supported(VkInstance instance, VkPhysicalDevice physical) {
#if defined(_WIN32) && VCS_HAS_DLSS_SDK
    using Query = bool (*)(VkInstance, VkPhysicalDevice, const wchar_t *);
    const auto query = open() ? symbol<Query>(module_, "VcsNgxSupported") : nullptr;
    return query && query(instance, physical, directory_.c_str());
#else
    (void)instance; (void)physical;
    return false;
#endif
}

bool VulkanDlss::initialize(VkInstance instance, VkPhysicalDevice physical, VkDevice device,
                            PFN_vkGetInstanceProcAddr get_instance, PFN_vkGetDeviceProcAddr get_device,
                            const char *) {
#if defined(_WIN32) && VCS_HAS_DLSS_SDK
    if (!open()) return false;
    using Init = void *(*)(VkInstance, VkPhysicalDevice, VkDevice, PFN_vkGetInstanceProcAddr,
                           PFN_vkGetDeviceProcAddr, const wchar_t *);
    const auto init = symbol<Init>(module_, "VcsNgxInitialize");
    if (init) context_ = init(instance, physical, device, get_instance, get_device, directory_.c_str());
    return available_ = context_ != nullptr;
#else
    (void)instance; (void)physical; (void)device; (void)get_instance; (void)get_device;
    return false;
#endif
}

bool VulkanDlss::evaluate(VkCommandBuffer command, const VulkanDlssImage &color, const VulkanDlssImage &depth,
                          const VulkanDlssImage &motion, const VulkanDlssImage &bias, const VulkanDlssImage &output,
                          float jitter_x, float jitter_y, bool reset, int preset) {
#if defined(_WIN32) && VCS_HAS_DLSS_SDK
    using Evaluate = bool (*)(void *, VkCommandBuffer, const VulkanDlssImage *, const VulkanDlssImage *,
        const VulkanDlssImage *, const VulkanDlssImage *, const VulkanDlssImage *, float, float, bool, int);
    const auto evaluate = context_ ? symbol<Evaluate>(module_, "VcsNgxEvaluate") : nullptr;
    return evaluate && evaluate(context_, command, &color, &depth, &motion, &bias, &output,
                                jitter_x, jitter_y, reset, preset);
#else
    (void)command; (void)color; (void)depth; (void)motion; (void)bias;
    (void)output; (void)jitter_x; (void)jitter_y; (void)reset; (void)preset;
    return false;
#endif
}

void VulkanDlss::release_feature() {
#if defined(_WIN32) && VCS_HAS_DLSS_SDK
    if (module_ && context_) {
        using ReleaseFeature = void (*)(void *);
        if (const auto release_fn = symbol<ReleaseFeature>(module_, "VcsNgxReleaseFeature"))
            release_fn(context_);
    }
#endif
}

void VulkanDlss::shutdown(bool process_exiting) {
#if defined(_WIN32) && VCS_HAS_DLSS_SDK
    if (module_) {
        if (context_) {
            if (process_exiting) {
                using ShutdownExit = void (*)(void *);
                if (const auto shutdown_exit = symbol<ShutdownExit>(module_, "VcsNgxShutdownForExit")) {
                    shutdown_exit(context_);
                    context_ = nullptr;
                }
            }
            if (context_) {
                using Shutdown = void (*)(void *);
                if (const auto shutdown_fn = symbol<Shutdown>(module_, "VcsNgxShutdown"))
                    shutdown_fn(context_);
                context_ = nullptr;
            }
        }
        if (!process_exiting)
            FreeLibrary(static_cast<HMODULE>(module_));
    }
#else
    (void)process_exiting;
#endif
    module_ = nullptr;
    context_ = nullptr;
    available_ = false;
}

} // namespace vcs
