#pragma once

#include <filesystem>

namespace vcs {

struct HdrPostConfiguration {
    bool enabled{false};
    int tonemap{0}; // 0 = Timothy Lottes, 1 = ACES
    float exposure_bias{1.0f};
    float hdr_power{1.0f};
    float gamma_in{2.2f};
    float gamma_out{1.0f / 2.2f};
    float bloom_opacity{0.35f};
    float bloom_intensity{0.35f};
    float bloom_sensitivity{1.0f};
    float bloom_threshold{0.65f};
    float bloom_saturation{1.0f};
    float dither_amount{0.004f};
    float saturate{1.0f};
    float contrast{1.0f};
    float blur_sigma{2.5f};
};

void hdr_post_configure(const std::filesystem::path &ini_path) noexcept;
[[nodiscard]] bool hdr_post_enabled() noexcept;
[[nodiscard]] HdrPostConfiguration hdr_post_configuration() noexcept;

} // namespace vcs
