#include "vcs_eu_world.hpp"

#include "generated_units.hpp"
#include "psprecomp/runtime.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace vcs {
namespace {

constexpr std::uint32_t kRequestSector = 0x089561F8u;
constexpr std::uint32_t kPredictionReturn = 0x08959020u;
constexpr std::uint32_t kSetWorldRenderPass = 0x08955B20u;
constexpr std::uint32_t kFadePassReturn = 0x08959984u;
constexpr std::uint32_t kActiveSector = 580u;
constexpr std::uint32_t kStagedSector = 596u;
constexpr std::uint32_t kSectorOverride = 604u;
constexpr std::uint32_t kFade = 608u;
constexpr std::uint32_t kPendingRead = 628u;
constexpr std::uint32_t kPlayerVehicle = 1152u;
constexpr std::uint32_t kVehicleVelocity = 320u;
constexpr float kSectorWidth = 125.0f;
constexpr float kSectorHeight = 108.25f;

float world_float(const psprecomp::GuestMemory &memory, std::uint32_t address) {
    return std::bit_cast<float>(memory.load32(address));
}

bool matches(psprecomp::Runtime &runtime, std::uint32_t address, std::uint32_t opcode) {
    return runtime.memory().contains(address, 4u) && runtime.memory().load32(address) == opcode;
}

bool diagnostics_enabled() {
    static const bool enabled = std::getenv("PSPRECOMP_WORLD_TRANSITION_DIAG") != nullptr;
    return enabled;
}

std::uint32_t current_player(const psprecomp::GuestMemory &memory, std::uint32_t gp) {
    // Same player record used at 0x08958F78 to obtain the prediction velocity.
    if (!memory.contains(gp + 7832u))
        return 0u;
    const auto index = memory.load8(gp + 7832u);
    const auto record = 0x08BDE870u + 352u * index;
    if (index >= 2u || !memory.contains(record, 4u))
        return 0u;
    const auto player = memory.load32(record);
    return player >= 0x08800000u && memory.contains(player, kPlayerVehicle + 4u) ? player : 0u;
}

bool can_anticipate_cell(const psprecomp::GuestMemory &memory, const psprecomp::AllegrexContext &ctx,
                         int column, int row, float lead_x, float lead_y) {
    static const bool enabled = std::getenv("PSPRECOMP_NO_EU_CELL_LOOKAHEAD") == nullptr;
    const auto world = ctx.gpr[4];
    if (!enabled || !memory.contains(world, kPendingRead + 4u) ||
        memory.load32(world + kPendingRead) != 0u || memory.load32(world + kFade) != 0u ||
        memory.load32(world + kSectorOverride) != 0u)
        return false;

    // Only replace a request that would already be satisfied at 0x08957280.
    // The guest still owns the staging slots and the distance-based activation.
    const auto active = memory.load32(world + kActiveSector);
    if (!memory.contains(active, 25u) || memory.load8(active + 24u) == 0u ||
        memory.load32(active + 8u) != ctx.gpr[5] || memory.load32(active + 12u) != ctx.gpr[6])
        return false;
    const auto player = current_player(memory, ctx.gpr[28]);
    if (player == 0u)
        return false;

    // Staggered rows overlap two columns. Reject a diagonal that skips a cell.
    const auto old_column = static_cast<int>(ctx.gpr[5]);
    const auto old_row = static_cast<int>(ctx.gpr[6]);
    const auto dx = column - old_column;
    if (row != old_row && dx != 0 && dx != ((row & 1) ? 1 : -1))
        return false;

    const auto vehicle = memory.load32(player + kPlayerVehicle);
    if (vehicle != 0u) {
        static const bool vehicle_enabled = std::getenv("PSPRECOMP_NO_EU_VEHICLE_CELL_LOOKAHEAD") == nullptr;
        const auto stack = ctx.gpr[29];
        // The stock player-state check at 0x08960C74 can select ped velocity even with a vehicle pointer.
        if (!vehicle_enabled || !memory.contains(vehicle, kVehicleVelocity + 8u) ||
            memory.load32(vehicle + kVehicleVelocity) != memory.load32(stack + 48u) ||
            memory.load32(vehicle + kVehicleVelocity + 4u) != memory.load32(stack + 52u))
            return false;

        const auto staged = memory.load32(world + kStagedSector);
        // Let the current staged sector finish and promote through the stock loader.
        if (!memory.contains(staged, 25u) || memory.load32(staged + 4u) != 0u ||
            (static_cast<std::int32_t>(memory.load32(staged + 8u)) > 0 && memory.load8(staged + 24u) != 0u))
            return false;

        // Same sector centers as 0x08953D40. Prefetch ahead of the camera
        // bisector so that staging starts before the distance-based promotion.
        const float old_row_offset = (old_row & 1) ? 0.0f : 0.5f;
        const float row_offset = (row & 1) ? 0.0f : 0.5f;
        const float active_x = (static_cast<float>(old_column) + old_row_offset) * kSectorWidth - 2400.0f;
        const float active_y = (static_cast<float>(old_row) + 0.5f) * kSectorHeight - 2000.0f;
        const float step_x = (static_cast<float>(dx) + row_offset - old_row_offset) * kSectorWidth;
        const float step_y = static_cast<float>(row - old_row) * kSectorHeight;
        const float camera_dx = world_float(memory, stack + 64u) - active_x;
        const float camera_dy = world_float(memory, stack + 68u) - active_y;
        if (!(lead_x * step_x + lead_y * step_y > 0.0f &&
              camera_dx * step_x + camera_dy * step_y <= 0.5f * (step_x * step_x + step_y * step_y)))
            return false;
    }

    // The map is sparse. Match the row bounds at 0x08956428 before speculating.
    const auto grid = memory.load32(world + 24u);
    const auto entry = grid + 4u + 8u * static_cast<unsigned>(row);
    if (!memory.contains(entry, 12u))
        return false;
    const auto first = memory.load32(entry);
    const auto offset = static_cast<unsigned>(column) - memory.load32(entry + 4u);
    const auto end = memory.load32(entry + 8u);
    return first < end && offset < (end - first) / 32u && memory.contains(first + offset * 32u, 32u);
}

void request_sector(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    auto &memory = runtime.memory();
    const auto stack = ctx.gpr[29];
    if (ctx.gpr[31] == kPredictionReturn && memory.contains(stack, 88u)) {
        // These are the stock, stack-local 150-step velocity lead and the final
        // predicted position. The real camera and collision position stay intact.
        const float lead_x = world_float(memory, stack + 32u);
        const float lead_y = world_float(memory, stack + 36u);
        const float predicted_x = world_float(memory, stack + 80u);
        const float predicted_y = world_float(memory, stack + 84u);
        const float lead = std::hypot(lead_x, lead_y);
        const auto old_column = static_cast<int>(ctx.gpr[5]);
        const auto old_row = static_cast<int>(ctx.gpr[6]);
        if (std::isfinite(lead) && lead >= 1.0f && std::abs(predicted_x) < 3000.0f &&
            std::abs(predicted_y) < 3000.0f) {
            const float extension = std::min(24.0f, 12.0f + 0.40f * lead) / lead;
            const float x = predicted_x + lead_x * extension;
            const float y = predicted_y + lead_y * extension;
            // Same staggered grid and rounding as the guest at 0x08958FD0.
            const auto row = static_cast<int>((y + 2000.0f) * std::bit_cast<float>(0x3c175a75u));
            const auto column = static_cast<int>((x + 2400.0f) * std::bit_cast<float>(0x3c03126fu) +
                                                 static_cast<float>(row & 1) * 0.5f);
            if (old_row >= 0 && old_row < 37 && old_column >= 0 && old_column < 39 &&
                row >= 1 && row < 36 && column >= 1 && column < 38 &&
                std::abs(column - old_column) <= 1 && std::abs(row - old_row) <= 1 &&
                (column != old_column || row != old_row)) {
                // The group lookup at 0x08956274 precedes a per-cell read at 0x08956400.
                const bool new_group = column / 3 != old_column / 3 || row / 3 != old_row / 3;
                if (new_group || can_anticipate_cell(memory, ctx, column, row, lead_x, lead_y)) {
                    if (diagnostics_enabled()) {
                        const auto player = current_player(memory, ctx.gpr[28]);
                        const auto vehicle = player != 0u ? memory.load32(player + kPlayerVehicle) : 0u;
                        std::fprintf(stderr, "[eu-sector-lookahead] cell=%d,%d -> %d,%d extra=%.1f vehicle=%08x\n",
                                     old_column, old_row, column, row, lead * extension, vehicle);
                    }
                    ctx.set_gpr(5u, static_cast<std::uint32_t>(column));
                    ctx.set_gpr(6u, static_cast<std::uint32_t>(row));
                }
            }
        }
        const auto world = ctx.gpr[4];
        if (diagnostics_enabled() && memory.contains(world, kPendingRead + 4u)) {
            const auto player = current_player(memory, ctx.gpr[28]);
            const auto active = memory.load32(world + kActiveSector);
            if (player != 0u && memory.contains(active, 25u)) {
                std::fprintf(stderr, "[eu-sector-prediction] cell=%d,%d lead=%.1f predicted=%.1f,%.1f "
                             "player=%.2f,%.2f,%.2f vehicle=%08x requested=%d,%d active=%d,%d valid=%u "
                             "pending=%08x fade=%u\n",
                             old_column, old_row, lead, predicted_x, predicted_y,
                             world_float(memory, player + 48u), world_float(memory, player + 52u),
                             world_float(memory, player + 56u), memory.load32(player + kPlayerVehicle),
                             static_cast<int>(ctx.gpr[5]), static_cast<int>(ctx.gpr[6]),
                             static_cast<int>(memory.load32(active + 8u)), static_cast<int>(memory.load32(active + 12u)),
                             static_cast<unsigned>(memory.load8(active + 24u)), memory.load32(world + kPendingRead),
                             memory.load32(world + kFade));
            }
        }
    }
    auto view = memory.aot_fast_view();
    psprecomp::recomp_unit_0084_entry(runtime, ctx, 412u, view);
}

void set_world_render_pass(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    if (ctx.gpr[31] == kFadePassReturn && ctx.gpr[22] <= 255u) {
        // The stock render loop reads the transition counter and folds it into
        // a 0..255 weight at 0x089598AC. Ease only that draw weight before passing
        // it to the per-instance render calls, leaving the lifetime counter alone.
        const auto old_weight = ctx.gpr[22];
        const auto fade = runtime.memory().load32(ctx.gpr[4] + kFade);
        if (fade > 0u && fade < 512u) {
            const auto weight = std::min(255u, std::min(fade, 512u - fade));
            const auto eased = (weight * weight * (765u - 2u * weight) + 32512u) / 65025u;
            ctx.set_gpr(22u, eased);
            if (diagnostics_enabled() && ctx.gpr[6] == 0u && old_weight == weight && weight != eased)
                std::fprintf(stderr, "[eu-sector-fade] weight=%u eased=%u\n", weight, eased);
        }
    }
    auto view = runtime.memory().aot_fast_view();
    psprecomp::recomp_unit_0084_entry(runtime, ctx, 365u, view);
}

} // namespace

void install_european_world_hooks(psprecomp::Runtime &runtime) {
    if (std::getenv("PSPRECOMP_NO_EU_WORLD_TRANSITIONS") != nullptr)
        return;

    if (runtime.has_function(kRequestSector) && matches(runtime, kRequestSector, 0x27BDFFE0u) &&
        matches(runtime, kPredictionReturn - 8u, 0x0E25587Eu)) {
        runtime.register_function(kRequestSector, &request_sector, "vcs_eu_sector_lookahead");
    }
    if (runtime.has_function(kSetWorldRenderPass) && matches(runtime, kSetWorldRenderPass, 0x2CC70008u) &&
        matches(runtime, kFadePassReturn - 8u, 0x0E2556C8u)) {
        runtime.register_function(kSetWorldRenderPass, &set_world_render_pass, "vcs_eu_sector_fade");
    }
}

} // namespace vcs
