#include "vcs_legacy_settings.hpp"

#include "psprecomp/guest_memory.hpp"

namespace vcs {
namespace {

// ULES00502 1.02, 0x08AC65C0 resolves the frontend for 0x089C6EC4.
constexpr std::uint32_t frontend_slot = 5908u;
constexpr std::uint32_t subtitles = 8u;
constexpr std::uint32_t brightness = 12u;
constexpr std::uint32_t radar = 19u;
constexpr std::uint32_t hud = 24u;
constexpr std::uint32_t saved_sfx = 28u;
constexpr std::uint32_t saved_music = 32u;
constexpr std::uint32_t station = 27u;
constexpr std::uint32_t custom_mode = 36u;
constexpr std::uint32_t track_manager_slot = 5928u;
constexpr std::uint32_t radio_off = 9u;
constexpr std::uint32_t live_sfx = 7732u;
constexpr std::uint32_t live_music = 7733u;
constexpr std::uint32_t aim_offset = 16129u;
constexpr std::uint32_t movement_offset = 16128u;
// GetPad(0) at 0x0898B760 returns 0x08BDE9D0. Hook 8 accesses its mode at +150.
constexpr std::uint32_t pad_mode = 0x08BDE9D0u + 150u;

std::uint32_t frontend_address(const psprecomp::GuestMemory &memory, std::uint32_t gp) {
    if ((gp & 3u) || gp < memory.kPhysicalBase + aim_offset ||
        !memory.contains(gp - aim_offset, aim_offset + live_music + 1u) ||
        !memory.contains(pad_mode, 2u)) return 0;
    const auto address = memory.load32(gp + frontend_slot);
    if ((address & 3u) || address < memory.kPhysicalBase ||
        !memory.contains(address, custom_mode + 4u)) return 0;
    return address;
}

bool valid_settings(const LegacyPauseSettings &settings) {
    // DISPLAYPAGE.PSP defines eight blocks spanning 128 through 384.
    return settings.brightness >= 128 && settings.brightness <= 384 &&
           settings.brightness % 32 == 0 && settings.radar <= 2 &&
           settings.music_volume <= 127 && settings.sfx_volume <= 127 &&
           settings.radio_station <= radio_off;
}

// 0x088B6860 searches indices into 12-byte track records. A malformed vector
// cannot be passed to the original station setter, which repeats this scan.
std::optional<bool> playable_tracks(const psprecomp::GuestMemory &memory, std::uint32_t manager) {
    if ((manager & 3u) || manager < memory.kPhysicalBase || !memory.contains(manager, 44u))
        return std::nullopt;
    const auto first = memory.load32(manager + 36u);
    const auto last = memory.load32(manager + 40u);
    if (first == last) return false;
    const auto tracks = memory.load32(manager + 12u);
    const auto end = memory.load32(manager + 16u);
    if ((first | last | tracks | end) & 3u || first < memory.kPhysicalBase ||
        tracks < memory.kPhysicalBase || last < first || end < tracks ||
        (end - tracks) % 12u || !memory.contains(first, last - first) ||
        !memory.contains(tracks, end - tracks)) return std::nullopt;
    for (auto cursor = first; cursor < last; cursor += 4u) {
        const auto index = memory.load32(cursor);
        if (index >= (end - tracks) / 12u) return std::nullopt;
        const auto track = tracks + index * 12u;
        if (!memory.load8(track + 8u) && !memory.load8(track + 9u)) return true;
    }
    return false;
}

} // namespace

std::optional<LegacyPauseSettings> read_legacy_pause_settings(
    const psprecomp::GuestMemory &memory, std::uint32_t gp, bool memory_stick_ready) {
    const auto address = frontend_address(memory, gp);
    if (!address) return std::nullopt;
    const auto show_subtitles = memory.load8(address + subtitles);
    const auto show_hud = memory.load8(address + hud);
    const auto mode = memory.load16(pad_mode);
    const auto aim = memory.load8(gp - aim_offset);
    const auto movement = memory.load8(gp - movement_offset);
    if (show_subtitles > 1 || show_hud > 1 || mode > 3 || aim > 1 || movement > 1)
        return std::nullopt;
    // Read the selected radar mode before the temporary override at 0x089C711C.
    const auto custom = memory.load32(address + custom_mode);
    const bool available = memory_stick_ready && custom <= 1u &&
        playable_tracks(memory, memory.load32(gp + track_manager_slot)).value_or(false);
    const LegacyPauseSettings settings{show_subtitles != 0, memory.load32(address + brightness),
                                       memory.load8(address + radar), show_hud != 0,
                                       memory.load8(gp + live_music), memory.load8(gp + live_sfx),
                                       mode >= 2, aim == 0, movement != 0,
                                       memory.load8(address + station), custom == 1u, available};
    if (!valid_settings(settings)) return std::nullopt;
    return settings;
}

std::optional<std::array<LegacyAudioCall, 3>> legacy_audio_calls(
    const psprecomp::GuestMemory &memory, std::uint32_t gp,
    const LegacyPauseSettings &previous, const LegacyPauseSettings &next,
    bool memory_stick_ready) {
    std::array<LegacyAudioCall, 3> calls{};
    if (previous.radio_station == next.radio_station && previous.custom_tracks == next.custom_tracks)
        return calls;
    const auto frontend = frontend_address(memory, gp);
    if (!frontend || next.radio_station > radio_off ||
        memory.load8(frontend + station) != previous.radio_station ||
        (memory.load32(frontend + custom_mode) == 1u) != previous.custom_tracks) return std::nullopt;
    const auto manager = memory.load32(gp + track_manager_slot);
    const auto playable = playable_tracks(memory, manager);
    if (!playable) return std::nullopt;

    // The original setters own station selection and its coupled custom mode.
    // The normal load path (0x08AB7108..7170) also updates the track manager.
    constexpr std::uint32_t set_hook = 0x089C6EC4u;
    constexpr std::uint32_t set_source = 0x088B5BCCu;
    if (next.custom_tracks) {
        if (next.radio_station != radio_off || !memory_stick_ready || !*playable ||
            memory.load32(frontend + custom_mode) > 1u) return std::nullopt;
        calls[0] = {set_hook, frontend, 12u, 1u};
        calls[1] = {set_source, manager, 1u};
    } else if (previous.custom_tracks) {
        // Disabling custom tracks restores station 0. Station 9 alone would
        // leave custom tracks active, so set the requested station afterwards.
        calls[0] = {set_hook, frontend, 12u, 0u};
        calls[1] = {set_source, manager, 0u};
        if (next.radio_station != 0u) calls[2] = {set_hook, frontend, 13u, next.radio_station};
    } else {
        calls[0] = {set_hook, frontend, 13u, next.radio_station};
    }
    return calls;
}

bool apply_legacy_pause_settings(psprecomp::GuestMemory &memory, std::uint32_t gp,
                                 const LegacyPauseSettings &settings) {
    const auto current = read_legacy_pause_settings(memory, gp);
    if (!current || !valid_settings(settings)) return false;
    const auto address = memory.load32(gp + frontend_slot);
    // Hook IDs 3..6 only store these fields. Normal save/load at 0x08AB69E8
    // and 0x08AB6DA4 transfers them through offsets 0x68, 0x6C, 0x6D and 0x70.
    if (settings.subtitles != current->subtitles) memory.store8(address + subtitles, settings.subtitles);
    if (settings.brightness != current->brightness) memory.store32(address + brightness, settings.brightness);
    if (settings.radar != current->radar) memory.store8(address + radar, static_cast<std::uint8_t>(settings.radar));
    if (settings.hud != current->hud) memory.store8(address + hud, settings.hud);
    // 0x08A06450 and 0x08A063F0 update the mixer byte and the frontend's save copy.
    if (settings.music_volume != current->music_volume) {
        memory.store8(gp + live_music, static_cast<std::uint8_t>(settings.music_volume));
        memory.store32(address + saved_music, settings.music_volume);
    }
    if (settings.sfx_volume != current->sfx_volume) {
        memory.store8(gp + live_sfx, static_cast<std::uint8_t>(settings.sfx_volume));
        memory.store32(address + saved_sfx, settings.sfx_volume);
    }
    // 0x089C72A0 stores the preference, recomputes the mode via 0x089C71EC,
    // then calls legacy_pad_refresh. The host queues that last step on commit.
    const bool movement_changed = settings.dpad_movement != current->dpad_movement;
    if (movement_changed) memory.store8(gp - movement_offset, settings.dpad_movement);
    if (movement_changed || settings.control_scheme_one != current->control_scheme_one) {
        const unsigned mode = (settings.control_scheme_one ? 2u : 0u) + settings.dpad_movement;
        memory.store16(pad_mode, static_cast<std::uint16_t>(mode));
    }
    if (settings.invert_aim != current->invert_aim) memory.store8(gp - aim_offset, !settings.invert_aim);
    return true;
}

} // namespace vcs
