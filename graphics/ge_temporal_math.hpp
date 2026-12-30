#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace vcs {

// Column-major matrices, matching both the GE projection and GLSL.
using GeTemporalMatrix = std::array<float, 16>;

inline GeTemporalMatrix ge_temporal_multiply(const GeTemporalMatrix &a,
                                             const GeTemporalMatrix &b) {
    GeTemporalMatrix result{};
    for (unsigned column = 0; column < 4; ++column)
        for (unsigned row = 0; row < 4; ++row)
            for (unsigned k = 0; k < 4; ++k)
                result[column * 4 + row] += a[k * 4 + row] * b[column * 4 + k];
    return result;
}

inline bool ge_temporal_inverse(const GeTemporalMatrix &matrix, GeTemporalMatrix &inverse) {
    std::array<std::array<double, 8>, 4> rows{};
    for (unsigned i = 0; i < 4; ++i) {
        for (unsigned j = 0; j < 4; ++j) rows[i][j] = matrix[j * 4 + i];
        rows[i][i + 4] = 1.0;
    }
    for (unsigned i = 0; i < 4; ++i) {
        unsigned pivot = i;
        for (unsigned j = i + 1; j < 4; ++j)
            if (std::abs(rows[j][i]) > std::abs(rows[pivot][i])) pivot = j;
        std::swap(rows[pivot], rows[i]);
        const double scale = rows[i][i];
        if (!std::isfinite(scale) || std::abs(scale) < 1e-10) return false;
        for (double &value : rows[i]) value /= scale;
        for (unsigned j = 0; j < 4; ++j) {
            if (j == i) continue;
            const double factor = rows[j][i];
            for (unsigned k = 0; k < 8; ++k) rows[j][k] -= factor * rows[i][k];
        }
    }
    for (unsigned i = 0; i < 4; ++i)
        for (unsigned j = 0; j < 4; ++j)
            inverse[j * 4 + i] = static_cast<float>(rows[i][4 + j]);
    return std::all_of(inverse.begin(), inverse.end(), [](float v) { return std::isfinite(v); });
}

inline GeTemporalMatrix ge_temporal_view_matrix(const std::array<float, 12> &view) {
    return {view[0], view[1], view[2], 0.0f, view[3], view[4], view[5], 0.0f,
            view[6], view[7], view[8], 0.0f, view[9], view[10], view[11], 1.0f};
}

inline GeTemporalMatrix ge_temporal_world_to_clip(const std::array<float, 12> &view,
                                                const GeTemporalMatrix &projection,
                                                const std::array<float, 6> &xy,
                                                const std::array<float, 2> &z,
                                                unsigned width, unsigned height) {
    const float sx = 2.0f / static_cast<float>(width);
    const float sy = 2.0f / static_cast<float>(height);
    GeTemporalMatrix viewport{
        xy[0] * sx, 0, 0, 0, 0, xy[1] * sy, 0, 0,
        0, 0, z[0] / 65535.0f, 0,
        (xy[2] - xy[4]) * sx - 1.0f, (xy[3] - xy[5]) * sy - 1.0f,
        z[1] / 65535.0f, 1.0f};
    return ge_temporal_multiply(viewport, ge_temporal_multiply(projection, ge_temporal_view_matrix(view)));
}

inline std::array<float, 2> ge_temporal_jitter(std::uint64_t frame) {
    const auto radical_inverse = [](unsigned index, unsigned base) {
        const float scale = 1.0f / static_cast<float>(base);
        float weight = scale, result = 0.0f;
        for (; index; index /= base, weight *= scale)
            result += static_cast<float>(index % base) * weight;
        return result;
    };
    const auto index = static_cast<unsigned>(frame % 16) + 1u;
    return {radical_inverse(index, 2) - 0.5f, radical_inverse(index, 3) - 0.5f};
}

// VCS copies the entire width and the first 320 rows of its 512x512 world
// texture (U = 0..1, V = 0..5/8) onto the separate 480x272 display and HUD.
inline constexpr std::uint32_t kVcsWorldCanvasSize = 512u;
inline constexpr std::uint32_t kVcsWorldSceneHeight = 320u;

struct Dx12UpscaleDimensions {
    std::uint32_t target_width{};
    std::uint32_t target_height{};
    std::uint32_t composition_width{};
    std::uint32_t composition_height{};
    std::uint32_t upscale_output_width{};
    std::uint32_t upscale_output_height{};
    std::uint32_t world_canvas_width{};
    std::uint32_t world_canvas_height{};
    std::uint32_t composed_canvas_width{};
    std::uint32_t composed_canvas_height{};
};

inline Dx12UpscaleDimensions dx12_upscale_dimensions(
    std::uint32_t output_width, std::uint32_t output_height, float ratio,
    std::uint32_t reference_width = 480u, std::uint32_t reference_height = 272u) {
    Dx12UpscaleDimensions result{};
    result.composition_width = std::max(reference_width, output_width);
    result.composition_height = std::max(reference_height, output_height);
    result.upscale_output_width = result.composition_width;
    result.upscale_output_height = result.composition_height;
    const float safe_ratio = ratio > 0.0f ? ratio : 1.0f;
    result.target_width = std::max<std::uint32_t>(
        1u, static_cast<std::uint32_t>(result.composition_width / safe_ratio + 0.5f));
    result.target_height = std::max<std::uint32_t>(
        1u, static_cast<std::uint32_t>(result.composition_height / safe_ratio + 0.5f));
    result.world_canvas_width = result.target_width;
    result.composed_canvas_width = result.upscale_output_width;
    // The GE rounds the input scissor down, so allocate enough rows to
    // cover it. Round the output down to keep the final sample inside the resolve.
    result.world_canvas_height =
        (result.target_height * kVcsWorldCanvasSize + kVcsWorldSceneHeight - 1u) / kVcsWorldSceneHeight;
    result.composed_canvas_height =
        result.upscale_output_height * kVcsWorldCanvasSize / kVcsWorldSceneHeight;
    return result;
}

} // namespace vcs
