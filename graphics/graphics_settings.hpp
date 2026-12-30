#pragma once
#include "vcs_config.hpp"
#include "vcs_legacy_settings.hpp"
#include <functional>
#include <optional>
#include <span>

namespace psprecomp { class Runtime; }

namespace vcs {
struct GeGpuDrawDescriptor;
// The panel edits this copy. Only Apply publishes it to the running game.
struct GraphicsSettings {
    RenderingConfiguration rendering;
    // Set by the active renderer when the adapter and bundled SDK support DLSS.
    // It is deliberately not persisted and keeps unavailable choices disabled.
    bool dlss_available{};
    bool frame_generation_available{};
    std::uint32_t frame_rate{60};
    bool fullscreen{}, show_fps{}, hd_textures{};
    DrawDistanceConfiguration distance;
    DisplayAspectMode aspect_mode{DisplayAspectMode::Preserve};
    DisplayUpscaleFilter upscale_filter{DisplayUpscaleFilter::Nearest};
    std::uint32_t volume{100};
    std::uint32_t mouse_sensitivity{12};
    bool invert_camera_y{};
    DisplayResolutionMode resolution_mode{DisplayResolutionMode::PspNative};
    bool fsr_temporal_available{};
    bool dlss_fg_supported{};
    int dlss_fg_support_code{};
    std::optional<LegacyPauseSettings> legacy;
    bool operator==(const GraphicsSettings &) const = default;
};
GraphicsSettings graphics_settings_from(const VcsConfiguration &config);
VcsConfiguration graphics_configuration(const VcsConfiguration &base, const GraphicsSettings &settings);
bool validate_graphics_settings(const GraphicsSettings &, std::string &error);
bool save_graphics_settings(const std::filesystem::path &, const GraphicsSettings &, std::string &error);
void graphics_preset(GraphicsSettings &, unsigned preset);
void apply_graphics_sampling(GeGpuDrawDescriptor &, const RenderingConfiguration &, bool feedback);
void generate_graphics_mipmaps(std::vector<std::byte> &, std::uint32_t width,
                              std::uint32_t height, std::uint32_t &levels);
// Guest-thread transaction, called only after draining GE work.
bool apply_live_graphics_settings(psprecomp::Runtime &, const GraphicsSettings &, std::string &error);
using ApplyGraphicsSettings = std::function<bool(const GraphicsSettings &, std::string &)>;
using ApplyPauseSettings = std::function<bool(const GraphicsSettings &, bool host_changed, std::string &)>;
struct GuestMapView {
    // The radar's signed marker IDs start at -2.
    std::uint64_t markers{};
    int extras{-1};
    unsigned zoom_percent{100};
    bool empire_available{};
    bool empire_visible{};
    bool waypoint{};
};

struct GuestPauseView {
    bool available{};
    bool open{};
    bool frontend_active{};
    bool content_ready{};
    bool map_drawn{};
    unsigned tab{};
    GuestMapView map;
    std::optional<LegacyPauseSettings> legacy;
};
// Runs at the display boundary on the guest thread. False without a request.
bool display_window_graphics_panel(const ApplyPauseSettings &apply, GuestPauseView guest = {});
} // namespace vcs
