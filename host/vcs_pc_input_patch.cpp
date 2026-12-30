#include "vcs_pc_input_patch.hpp"

#include "generated_units.hpp"
#include "psprecomp/runtime.hpp"
#include "vcs_camera_input.hpp"
#include "vcs_vehicle_input.hpp"

#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace vcs {
namespace {

bool controls_enabled(const psprecomp::Runtime &runtime, std::uint32_t pad) {
    return pad != 0u && runtime.memory().contains(pad, 156u) && runtime.memory().load16(pad + 154u) == 0u;
}

constexpr std::uint32_t kFreeAimUpdate = 0x08950114u;
constexpr std::uint32_t kFreeAimReturn = 0x0894BB9Cu;
constexpr std::uint32_t kAimFlags = 3262u;
constexpr std::uint8_t kFreeAim = 8u;
constexpr std::uint8_t kScriptedFreeAim = 32u;
constexpr std::uint32_t kAimTarget = 2076u;
constexpr std::uint32_t kFreeAimObject = 3304u;
constexpr std::uint32_t kAimedMovement = 0x0894F360u;
constexpr std::uint32_t kEntityPosition = 48u;
constexpr std::uint32_t kBodyHeading = 2256u;
constexpr std::uint32_t kDesiredBodyHeading = 2260u;
constexpr std::uint32_t kMovementBlend = 3156u;

bool mouse_aim_enabled() {
    return vcs_mouse_aim_session() != 0u && vcs_camera_hook_enabled();
}

std::uint32_t mouse_aim_target(const psprecomp::Runtime &runtime, std::uint32_t player, std::uint32_t pad) {
    if (!mouse_aim_enabled() || vcs_player_in_vehicle() || !controls_enabled(runtime, pad))
        return 0u;
    const auto &memory = runtime.memory();
    if (player == 0u || !memory.contains(player, kFreeAimObject + 4u))
        return 0u;
    if ((memory.load8(player + kAimFlags) & (kFreeAim | kScriptedFreeAim)) != kFreeAim)
        return 0u;
    const auto target = memory.load32(player + kFreeAimObject);
    return target != 0u && target == memory.load32(player + kAimTarget) &&
        memory.contains(target, kEntityPosition + 12u) ? target : 0u;
}

void follow_player_with_aim_target(psprecomp::GuestMemory &memory, std::uint32_t player, std::uint32_t target) {
    struct AimReference {
        std::uint32_t session{};
        std::uint32_t target{};
        std::uint32_t player{};
        std::array<float, 3> position{};
    };
    static AimReference previous;
    const auto session = vcs_mouse_aim_session();
    std::array<float, 3> position{};
    std::array<float, 3> displacement{};
    float distance_squared = 0.0f;
    for (std::uint32_t axis = 0; axis < position.size(); ++axis) {
        position[axis] = std::bit_cast<float>(memory.load32(player + kEntityPosition + axis * 4u));
        displacement[axis] = position[axis] - previous.position[axis];
        distance_squared += displacement[axis] * displacement[axis];
    }
    // Move the reticle with the player between mouse samples. A teleport or
    // a fresh aim takes the game's new target position as its starting point.
    constexpr float kMaxTrackingStepSquared = 4.0f * 4.0f;
    if (previous.session == session && previous.target == target && previous.player == player &&
        distance_squared > 0.0f && distance_squared < kMaxTrackingStepSquared) {
        for (std::uint32_t axis = 0; axis < position.size(); ++axis) {
            const auto address = target + kEntityPosition + axis * 4u;
            const float coordinate = std::bit_cast<float>(memory.load32(address));
            memory.store32(address, std::bit_cast<std::uint32_t>(coordinate + displacement[axis]));
        }
    }
    previous = {session, target, player, position};
}

template <bool Vertical>
int camera_axis() {
    return Vertical ? vcs_camera_axis_y() : vcs_camera_axis_x();
}

template <bool Vertical>
void look(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const int axis = camera_axis<Vertical>();
    if ((axis != 0 || vcs_mouse_aim_session() != 0u) && vcs_camera_hook_enabled() && controls_enabled(runtime, ctx.gpr[4])) {
        static const bool diag = std::getenv("PSPRECOMP_CAMERA_DIAG") != nullptr;
        if (diag) {
            static bool logged = false;
            if (!logged && axis != 0) {
                logged = true;
                std::fprintf(stderr, "[pc-input] guest camera %c=%d\n", Vertical ? 'y' : 'x', axis);
            }
        }
        ctx.set_gpr(2, static_cast<std::uint32_t>(axis));
        ctx.pc = ctx.gpr[31];
        return;
    }
    auto memory = runtime.memory().aot_fast_view();
    psprecomp::recomp_unit_0098_entry(runtime, ctx, Vertical ? 823u : 803u, memory);
}

template <bool Vertical>
void aim(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const auto caller = ctx.gpr[31];
    const bool weapon_camera = Vertical ? (caller == 0x0898E2D8u || caller == 0x0898E33Cu)
        : (caller == 0x0898E1D0u || caller == 0x0898E1FCu || caller == 0x0898E20Cu);
    const int axis = camera_axis<Vertical>();
    if (weapon_camera && (axis != 0 || vcs_mouse_aim_session() != 0u) &&
        vcs_camera_hook_enabled() && controls_enabled(runtime, ctx.gpr[4])) {
        ctx.set_gpr(2, static_cast<std::uint32_t>(axis));
        ctx.pc = caller;
        return;
    }
    auto memory = runtime.memory().aot_fast_view();
    psprecomp::recomp_unit_0097_entry(runtime, ctx, Vertical ? 988u : 984u, memory);
}

template <bool Vertical>
void free_aim_axis(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    // The target update shares these accessors with other camera modes.
    // Only its own calls use the PC aim channel, including neutral samples.
    if (ctx.gpr[31] == (Vertical ? 0x0895017Cu : 0x08950168u) && mouse_aim_enabled() &&
        !vcs_player_in_vehicle() && controls_enabled(runtime, ctx.gpr[4])) {
        ctx.set_gpr(2, static_cast<std::uint32_t>(camera_axis<Vertical>()));
        ctx.pc = ctx.gpr[31];
        return;
    }
    auto memory = runtime.memory().aot_fast_view();
    psprecomp::recomp_unit_0098_entry(runtime, ctx, Vertical ? 784u : 767u, memory);
}

void free_aim_update(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    const auto player = ctx.gpr[4];
    const auto target = ctx.gpr[31] == kFreeAimReturn ? mouse_aim_target(runtime, player, ctx.gpr[5]) : 0u;
    auto &memory = runtime.memory();
    if (target != 0u) {
        follow_player_with_aim_target(memory, player, target);
        // Free aim normally replaces the aimed locomotion update. Run both,
        // using the movement stick for the first and the mouse for the second.
        auto movement = ctx;
        movement.set_gpr(31, 0u);
        movement.pc = kAimedMovement;
        const auto flags = memory.load8(player + kAimFlags);
        memory.store8(player + kAimFlags, flags & ~kFreeAim);
        // Registered host camera accessors can break the AOT call chain.
        // Finish the remaining guest blocks up to the synthetic return.
        for (unsigned block = 0; movement.pc != 0u && block < 32u && !runtime.stopped(); ++block) {
            if (!runtime.invoke_isolated_aot(movement.pc, movement)) break;
        }
        if (runtime.stopped() || memory.load32(player + kAimTarget) != target ||
            memory.load32(player + kFreeAimObject) != target) {
            ctx.pc = ctx.gpr[31];
            return;
        }
        memory.store8(player + kAimFlags, memory.load8(player + kAimFlags) | kFreeAim);
    }
    auto view = memory.aot_fast_view();
    psprecomp::recomp_unit_0083_entry(runtime, ctx, 9u, view);
}

void finish_free_aim_update(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    // The dummy has been updated with this frame's mouse sample. While
    // standing, face it before the stock character animation update.
    const auto player = ctx.gpr[16];
    const auto target = mouse_aim_target(runtime, player, ctx.gpr[18]);
    auto &memory = runtime.memory();
    if (target != 0u && std::bit_cast<float>(memory.load32(player + kMovementBlend)) == 0.0f) {
        const float dx = std::bit_cast<float>(memory.load32(target + kEntityPosition)) -
                         std::bit_cast<float>(memory.load32(player + kEntityPosition));
        const float dy = std::bit_cast<float>(memory.load32(target + kEntityPosition + 4u)) -
                         std::bit_cast<float>(memory.load32(player + kEntityPosition + 4u));
        if (std::isfinite(dx) && std::isfinite(dy) && dx * dx + dy * dy > 0.01f) {
            const auto heading = std::bit_cast<std::uint32_t>(std::atan2(-dx, dy));
            memory.store32(player + kBodyHeading, heading);
            memory.store32(player + kDesiredBodyHeading, heading);
        }
    }
    auto view = memory.aot_fast_view();
    psprecomp::recomp_unit_0081_entry(runtime, ctx, 875u, view);
}

template <bool Brake>
void pedal(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    std::uint32_t value = 0u;
    if (controls_enabled(runtime, ctx.gpr[4])) {
        const auto offset = Brake ? vcs_brake_pad_offset() : vcs_accelerate_pad_offset();
        const bool pressed = Brake ? vcs_host_brake() : vcs_host_accelerate();
        value = static_cast<std::uint32_t>(static_cast<std::int16_t>(runtime.memory().load16(ctx.gpr[4] + offset)));
        if (pressed) {
            value = 255u;
            static const bool diag = std::getenv("PSPRECOMP_CAMERA_DIAG") != nullptr;
            if (diag) {
                static bool logged = false;
                if (!logged) {
                    logged = true;
                    std::fprintf(stderr, "[pc-input] vehicle %s active\n", Brake ? "brake" : "throttle");
                }
            }
        }
    }
    ctx.set_gpr(2, value);
    ctx.pc = ctx.gpr[31];
}

} // namespace

void install_european_pc_input(psprecomp::Runtime &runtime) {
    const auto &memory = runtime.memory();
    // Verify the layout and the original instructions on this game revision.
    if (memory.load32(0x0898E3D0u) != 0x14800036u || memory.load32(0x0898E4D8u) != 0x14800026u ||
        memory.load32(0x0898D62Cu) != 0x8482002Au || memory.load32(0x0898D494u) != 0x84820026u ||
        !runtime.has_function(0x0898E3B8u) || !runtime.has_function(0x0898E4C0u) ||
        !runtime.has_function(0x0898BE84u) || !runtime.has_function(0x0898BEC4u) ||
        !runtime.has_function(0x0898D610u) || !runtime.has_function(0x0898D478u))
        return;

    runtime.register_function(0x0898E3B8u, &look<false>, "vcs_eu_look_x");
    runtime.register_function(0x0898E4C0u, &look<true>, "vcs_eu_look_y");
    runtime.register_function(0x0898BE84u, &aim<false>, "vcs_eu_aim_x");
    runtime.register_function(0x0898BEC4u, &aim<true>, "vcs_eu_aim_y");
    runtime.register_function(0x0898D610u, &pedal<false>, "vcs_eu_accelerate");
    runtime.register_function(0x0898D478u, &pedal<true>, "vcs_eu_brake");
    if (memory.load32(kFreeAimUpdate) == 0x27BDFCA0u && memory.load32(kAimedMovement) == 0x27BDFF90u &&
        memory.load32(kFreeAimReturn - 8u) == 0x0E254045u && memory.load32(kFreeAimReturn) == 0x1000000Au &&
        memory.load32(0x08950160u) == 0x0E263859u && memory.load32(0x08950174u) == 0x0E2638A4u &&
        runtime.has_function(kFreeAimUpdate) && runtime.has_function(kFreeAimReturn) && runtime.has_function(kAimedMovement) &&
        runtime.has_function(0x0898E164u) && runtime.has_function(0x0898E290u)) {
        runtime.register_function(0x0898E164u, &free_aim_axis<false>, "vcs_eu_free_aim_x");
        runtime.register_function(0x0898E290u, &free_aim_axis<true>, "vcs_eu_free_aim_y");
        runtime.register_function(kFreeAimUpdate, &free_aim_update, "vcs_eu_free_aim_update");
        runtime.register_function(kFreeAimReturn, &finish_free_aim_update, "vcs_eu_finish_free_aim_update");
    }
    std::fprintf(stderr, "[pc-input] ULES-00502 mouse and vehicle controls installed\n");
}

} // namespace vcs
