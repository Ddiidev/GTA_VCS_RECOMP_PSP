#pragma once

#include "vulkan_dlss.hpp"

#include <memory>

namespace vcs {

class VulkanFsr {
public:
    VulkanFsr();
    ~VulkanFsr();
    bool initialize(VkPhysicalDevice physical, VkDevice device, bool requested,
                    std::uint32_t width, std::uint32_t height, std::uint32_t output_width,
                    std::uint32_t output_height);
    bool evaluate(VkCommandBuffer command, const VulkanDlssImage &color, const VulkanDlssImage &depth,
                  const VulkanDlssImage &motion, const VulkanDlssImage &reactive, const VulkanDlssImage &output,
                  float jitter_x, float jitter_y, float milliseconds, float near_plane, float far_plane,
                  float vertical_fov, bool reset);
    const char *version() const noexcept;

private:
    struct Context;
    std::unique_ptr<Context> context_;
};

} // namespace vcs
