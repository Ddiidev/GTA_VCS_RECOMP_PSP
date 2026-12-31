#pragma once

#include "psprecomp/guest_memory.hpp"
#include "ge_gpu_backend.hpp"
#include <array>
#include <cstdint>
#include <span>
#include <memory>

namespace vcs {
// Interoperable PPSSPP quick hash; byte order and guest alignment are explicit.
std::uint32_t replacement_quick_hash(std::span<const std::uint8_t> bytes,
                                    std::uint32_t guest_address = 0) noexcept;
struct TextureReplacement {
    std::uint64_t id{};
    std::uint32_t width{}, height{}, levels{};
    // The owner keeps these pixels valid while the cache evicts other images.
    std::span<const std::byte> pixels;
    std::shared_ptr<const void> owner;
    bool pending{};
    explicit operator bool() const noexcept { return !pixels.empty(); }
    [[nodiscard]] bool loading() const noexcept { return pending; }
};
TextureReplacement find_texture_replacement(const psprecomp::GuestMemory &memory,
    const std::array<std::uint32_t, 256> &commands, const GeGpuDrawDescriptor &draw);
TextureReplacement find_texture_replacement(std::uint64_t id);
bool dx12_upload_replacement(const GeGpuDrawDescriptor &draw, const TextureReplacement &image) noexcept;
bool vulkan_upload_replacement(const GeGpuDrawDescriptor &draw, const TextureReplacement &image) noexcept;
void reset_texture_replacements();
// Backends with deferred HD uploads can display the original PSP texture
// until the worker has decoded the replacement and its mip chain.
void configure_texture_replacement_async(bool enabled, bool preload_world = false);
[[nodiscard]] bool texture_replacement_async() noexcept;
[[nodiscard]] std::size_t resident_texture_replacements() noexcept;
} // namespace vcs
