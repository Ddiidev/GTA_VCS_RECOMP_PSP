#pragma once

#include <array>
#include <cstdint>
#include <optional>

namespace psprecomp { class GuestMemory; }

namespace vcs {

struct LegacyPauseSettings {
    bool subtitles = true;
    unsigned brightness = 288;
    unsigned radar = 0;
    bool hud = true;
    unsigned music_volume = 112;
    unsigned sfx_volume = 96;
    bool control_scheme_one = true;
    bool invert_aim = true;
    bool dpad_movement = false;
    unsigned radio_station = 0;
    bool custom_tracks = false;
    bool custom_tracks_available = false;

    bool operator==(const LegacyPauseSettings &) const = default;
};

// Queue this guest routine after a successful movement change. It crosses an
// import boundary and must run through the normal guest callback dispatcher.
inline constexpr std::uint32_t legacy_pad_refresh = 0x0898B780u;

struct LegacyAudioCall {
    std::uint32_t function{}, a0{}, a1{}, a2{};
};

// Validate before committing settings. Queue nonzero calls in order after success.
std::optional<std::array<LegacyAudioCall, 3>> legacy_audio_calls(
    const psprecomp::GuestMemory &memory, std::uint32_t gp,
    const LegacyPauseSettings &previous, const LegacyPauseSettings &next,
    bool memory_stick_ready);

// Call on the guest thread only after identifying ULES00502 1.02.
std::optional<LegacyPauseSettings> read_legacy_pause_settings(
    const psprecomp::GuestMemory &memory, std::uint32_t gp, bool memory_stick_ready = true);
bool apply_legacy_pause_settings(psprecomp::GuestMemory &memory, std::uint32_t gp,
                                 const LegacyPauseSettings &settings);

} // namespace vcs
