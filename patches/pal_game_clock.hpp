#pragma once

#include <cstdint>
#include <optional>

namespace psprecomp { class GuestMemory; class Runtime; }

namespace vcs::patches {
// Share whole milliseconds across the PAL game, script and HUD clocks.
// Preserve the physics timestep, pauses, time scale and long-frame clamp.
[[nodiscard]] bool install_pal_game_clock(psprecomp::Runtime &runtime);
// Only an ordinary, unscaled timer update may be compared with wall time.
[[nodiscard]] std::optional<std::uint32_t> pal_game_time_ms(const psprecomp::GuestMemory &memory,
                                                           std::uint32_t gp);
}
