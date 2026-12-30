#pragma once
#include <array>
#include <cstddef>
#include <cstdint>

namespace vcs {
// Uniform layout shared by Vulkan std140 and the DX12 constant buffer.
// Snapshotted per draw. The backend supplies format[2], the raw byte offset.
struct alignas(16) GeGpuModelLight {
    std::array<float, 4> vector{}, attenuation{}, spot{}, ambient{}, diffuse{}, specular{};
};
struct alignas(16) GeGpuModelState {
    std::array<std::uint32_t, 4> format{}, offsets{}, control{}, texture_control{};
    std::array<std::array<float, 4>, 3> world{}, texture{};
    std::array<std::array<float, 4>, 24> bones{};
    std::array<float, 4> base{}, ambient{}, diffuse{}, specular{}, emissive{}, global{}, shade_s{},
        shade_t{};
    std::array<GeGpuModelLight, 4> lights{};
};
static_assert(sizeof(GeGpuModelLight) == 96);
static_assert(sizeof(GeGpuModelState) == 1056);
static_assert(offsetof(GeGpuModelState, world) == 64);
static_assert(offsetof(GeGpuModelState, bones) == 160);
static_assert(offsetof(GeGpuModelState, base) == 544);
static_assert(offsetof(GeGpuModelState, lights) == 672);
} // namespace vcs
