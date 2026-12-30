#pragma once

#include <cstdint>

namespace vcs {

// Mouse and right-stick axes for the game's camera and aiming accessors.
// The European build registers those overrides in vcs_pc_input_patch.cpp.
[[nodiscard]] bool vcs_camera_hook_enabled() noexcept;

// In guest camera units, zero at rest. The mouse can exceed a stick's range.
[[nodiscard]] int vcs_camera_axis_x() noexcept;
[[nodiscard]] int vcs_camera_axis_y() noexcept;
[[nodiscard]] int vcs_mouse_camera_axis(double delta) noexcept;
// Zero while released, a new ID for each press.
[[nodiscard]] std::uint32_t vcs_mouse_aim_session() noexcept;

// Configured outdoor follow-ped upper pitch, converted from INI degrees to
// radians for the guest camera routine.
[[nodiscard]] float vcs_ped_camera_up_limit_radians() noexcept;

// Called once per controller poll with the host's mouse and right stick.
void vcs_camera_set_axes(int x, int y, bool mouse_aim = false) noexcept;

// Diagnostic for the stall at full upward pitch.
//
// The camera reads sit behind a guard on the pad's Mode field: the game skips
// them entirely unless Mode is in [0,4). If pitching all the way up moves Mode
// out of that window, both axes would stop responding at once and only come
// back on the way down -- which is exactly the reported symptom. Reports each
// distinct value once, under PSPRECOMP_CAMERA_DIAG, so pitching up and reading
// the log answers it instead of another guess.
void vcs_camera_note_mode(int mode) noexcept;

// Marks a point the camera code reached, so a stall can be located instead of
// guessed at. `site` is the address the label came from. Under
// PSPRECOMP_CAMERA_DIAG this prints a periodic tally: if the axis reads stop
// being reached while the player is still moving the mouse, some branch above
// diverted; if they keep being reached with live values and the view does not
// move, the input arrives and is discarded further down.
void vcs_camera_note_site(unsigned site) noexcept;

// The value the Y accessor returns, paired with the axis that produced it.
void vcs_camera_note_return(int value) noexcept;

} // namespace vcs
