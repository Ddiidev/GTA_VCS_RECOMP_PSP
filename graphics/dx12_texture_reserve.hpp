#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

namespace vcs {

// Empty copy destinations for the square images repeatedly requested
// together at a world transition. A one-level image is distinct from a chain.
struct Dx12ReserveShape {
    std::uint32_t side;
    std::uint16_t levels;
    std::uint16_t count;
    std::uint16_t city_count;
};

inline constexpr std::array dx12_reserve_shapes{
    // Size the two sets for the initial scene and for a drive across town.
    // Pack the largest chains first so the rest can fill the same pages.
    Dx12ReserveShape{512, 10, 56, 128},
    Dx12ReserveShape{256, 9, 32, 144},
    Dx12ReserveShape{128, 8, 96, 208}, Dx12ReserveShape{128, 1, 112, 1088},
    Dx12ReserveShape{64, 7, 320, 672}, Dx12ReserveShape{32, 6, 256, 448},
    Dx12ReserveShape{16, 5, 128, 160}, Dx12ReserveShape{8, 4, 64, 64}
};

inline constexpr std::size_t dx12_city_reserve_pages = 96u;

// Four MiB per page. Keep at least half the pool for on-demand textures.
constexpr std::size_t dx12_reserve_pages(std::uint32_t cache_mb, std::uint32_t entries,
                                         std::size_t heap_pages, std::uint64_t available_mb) {
    if (cache_mb < 512u || entries < 1024u) return 0u;
    if (cache_mb >= 1024u && entries >= 4096u && available_mb >= 2048u &&
        heap_pages >= 2u * dx12_city_reserve_pages) return dx12_city_reserve_pages;
    const auto pages = std::min<std::size_t>({32u, heap_pages / 4u, cache_mb / 32u});
    return available_mb >= pages * 4u + 256u ? pages : 0u;
}

constexpr std::size_t dx12_reserve_index(std::uint32_t width, std::uint32_t height,
                                         std::uint32_t levels) {
    if (width == height) {
        for (std::size_t i = 0; i < dx12_reserve_shapes.size(); ++i) {
            const auto &shape = dx12_reserve_shapes[i];
            if (width == shape.side && levels == shape.levels) return i;
        }
    }
    return dx12_reserve_shapes.size();
}

} // namespace vcs
