#pragma once

#include "dx12_texture_reserve.hpp"

#include <cstddef>
#include <cstdint>

namespace vcs {
using GeReserveShape = Dx12ReserveShape;
inline constexpr const auto &kGeReserveShapes = dx12_reserve_shapes;
inline constexpr std::size_t kGeCityReservePages = dx12_city_reserve_pages;

template <typename... Args>
constexpr auto ge_reserve_pages(Args &&...args) noexcept {
    return dx12_reserve_pages(static_cast<Args &&>(args)...);
}

constexpr std::size_t ge_reserve_index(std::uint32_t width, std::uint32_t height,
                                       std::uint32_t levels) noexcept {
    return dx12_reserve_index(width, height, levels);
}
} // namespace vcs
