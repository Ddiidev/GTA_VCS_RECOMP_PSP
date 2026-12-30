#pragma once

#include <vulkan/vulkan.h>

#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

namespace vcs {
struct VulkanAdapter {
    VkPhysicalDevice device{};
    VkPhysicalDeviceProperties properties{};
    unsigned graphics_queue{};
    unsigned index{};
    std::string id;
    std::uint64_t luid{};
    std::uint32_t device_node_mask{};
};

inline std::vector<VulkanAdapter> vulkan_adapters(VkInstance instance, bool allow_cpu = false,
                                                 bool require_compute = false) {
    uint32_t count = 0;
    if (vkEnumeratePhysicalDevices(instance, &count, nullptr) != VK_SUCCESS)
        throw std::runtime_error("Cannot enumerate Vulkan adapters");
    std::vector<VkPhysicalDevice> devices(count);
    if (count && vkEnumeratePhysicalDevices(instance, &count, devices.data()) != VK_SUCCESS)
        throw std::runtime_error("Cannot read Vulkan adapters");

    std::vector<VulkanAdapter> result;
    for (unsigned index = 0; index < count; ++index) {
        auto device = devices[index];
        VkPhysicalDeviceIDProperties ids{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
        VkPhysicalDeviceProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &ids};
        vkGetPhysicalDeviceProperties2(device, &props);
        if (props.properties.apiVersion < VK_API_VERSION_1_1 ||
            (!allow_cpu && props.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU))
            continue;

        uint32_t queue_count = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(device, &queue_count, nullptr);
        std::vector<VkQueueFamilyProperties> queues(queue_count);
        vkGetPhysicalDeviceQueueFamilyProperties(device, &queue_count, queues.data());
        const VkQueueFlags required = require_compute
            ? VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT : VK_QUEUE_GRAPHICS_BIT;
        for (unsigned queue = 0; queue < queue_count; ++queue) {
            if (!queues[queue].queueCount || (queues[queue].queueFlags & required) != required) continue;
            std::string id = "uuid:";
            constexpr char digits[] = "0123456789abcdef";
            for (auto byte : ids.deviceUUID) {
                id += digits[byte >> 4];
                id += digits[byte & 15];
            }
            std::uint64_t luid{};
            if (ids.deviceLUIDValid) std::memcpy(&luid, ids.deviceLUID, sizeof(luid));
            result.push_back({device, props.properties, queue, index, std::move(id), luid,
                              ids.deviceLUIDValid ? ids.deviceNodeMask : 0u});
            break;
        }
    }
    return result;
}
} // namespace vcs

