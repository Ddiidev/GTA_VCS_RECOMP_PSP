#pragma once

#include <vulkan/vulkan.h>
#include <cstdint>
#include <string>
#include <vector>
#include <cstdint>

namespace vcs {

struct VulkanDlssImage {
    VkImage image{};
    VkImageView view{};
    VkFormat format{VK_FORMAT_UNDEFINED};
    std::uint32_t width{};
    std::uint32_t height{};
};

class VulkanDlss {
public:
    VulkanDlss() = default;
    VulkanDlss(const VulkanDlss &) = delete;
    VulkanDlss &operator=(const VulkanDlss &) = delete;
    ~VulkanDlss();
    [[nodiscard]] bool extensions(VkInstance instance, VkPhysicalDevice physical_device,
                                  std::vector<std::string> &names);
    [[nodiscard]] bool supported(VkInstance instance, VkPhysicalDevice physical_device);

    bool initialize(VkInstance instance, VkPhysicalDevice physical_device, VkDevice device,
                    PFN_vkGetInstanceProcAddr get_instance_proc,
                    PFN_vkGetDeviceProcAddr get_device_proc,
                    const char *application_data_path);
    [[nodiscard]] bool evaluate(VkCommandBuffer command_buffer, const VulkanDlssImage &color,
                                const VulkanDlssImage &depth, const VulkanDlssImage &motion,
                                const VulkanDlssImage &bias, const VulkanDlssImage &output,
                                float jitter_x, float jitter_y, bool reset, int preset);
    void release_feature();
    void shutdown(bool process_exiting = false);
    [[nodiscard]] bool available() const noexcept { return available_; }

private:
    bool open();
    void *module_{};
    void *context_{};
    std::wstring directory_;
    bool available_{};
};

} // namespace vcs
