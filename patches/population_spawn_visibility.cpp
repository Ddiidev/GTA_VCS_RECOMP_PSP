#include "population_spawn_visibility.hpp"

#include "generated_units.hpp"
#include "psprecomp/runtime.hpp"

#include <array>
#include <bit>
#include <bitset>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace vcs::patches {
namespace {

constexpr std::uint32_t kPlayerPosition = 0x08960788u;
constexpr std::uint32_t kParkedPositionReturn = 0x08AED45Cu;
constexpr std::uint32_t kParkedEligibilityEpilogue = 0x08AED660u;
constexpr std::uint32_t kParkedSlotTable = 0x08E80DE0u;
constexpr std::uint32_t kParkedSlotSize = 48u;
constexpr std::uint32_t kParkedSlotCapacity = 195u;
constexpr std::uint32_t kCameraSidePlanes = 0x08C60AF0u;
constexpr std::uint32_t kFindRoadSpawn = 0x0897A97Cu;
constexpr std::uint32_t kRandomTrafficSpawnReturn = 0x08B4796Cu;
constexpr std::uint32_t kFindPedestrianSpawn = 0x0897B084u;
constexpr std::uint32_t kRandomPedestrianSpawnReturn = 0x089C9CD0u;
constexpr std::uint32_t kUpdatePopulation = 0x089C764Cu;
constexpr std::uint32_t kSpawnAmbientPedestrians = 0x089C95DCu;
constexpr std::uint32_t kAmbientPedestrianReturn = 0x089C77CCu;
constexpr std::uint32_t kPedPoolCapacity = 70u;
constexpr std::uint32_t kPedSize = 3344u;
// EU pool initialization at 0x0899051C and allocation at 0x08B6D3B0.
constexpr std::uint32_t kVehiclePoolCapacity = 40u;
constexpr std::uint32_t kVehicleSize = 2080u;
constexpr std::uint8_t kFreeSlot = 0x80u;

float read_float(const psprecomp::GuestMemory &memory, std::uint32_t address) {
    return std::bit_cast<float>(memory.load32(address));
}

bool may_be_on_screen(const psprecomp::GuestMemory &memory, std::uint32_t position, float radius) {
    const float x = read_float(memory, position);
    const float y = read_float(memory, position + 4u);
    const float z = read_float(memory, position + 8u);
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z))
        return false;

    for (unsigned i = 0; i < 4u; ++i) {
        const auto plane = kCameraSidePlanes + i * 16u;
        const float nx = read_float(memory, plane);
        const float ny = read_float(memory, plane + 4u);
        const float nz = read_float(memory, plane + 8u);
        const float distance = nx*x + ny*y + nz*z + read_float(memory, plane + 12u);
        const float length_squared = nx*nx + ny*ny + nz*nz;
        // Use the live guest frustum with a margin for the entity. An
        // uninitialized projection leaves the stock decision in charge.
        if (!std::isfinite(distance) || !(length_squared >= 0.8f && length_squared <= 1.2f) ||
            distance > radius)
            return false;
    }
    return true;
}

bool ordinary_ambient_spawn(const psprecomp::GuestMemory &memory, std::uint32_t gp) {
    const auto index = memory.load8(gp + 7832u);
    if (index >= 2u)
        return false;
    const auto player = memory.load32(0x08BDE870u + 352u * index);
    // The road scheduler checks this member of the player's wanted state at 0x08B478F4.
    return player >= 0x08800000u && memory.contains(player, 2324u) && memory.load32(player + 2320u) == 0u;
}

void parked_player_position(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    auto &memory = runtime.memory();
    auto view = memory.aot_fast_view();
    psprecomp::recomp_unit_0087_entry(runtime, ctx, 67u, view);
    if (ctx.pc != kParkedPositionReturn)
        return;

    const auto slot = ctx.gpr[16];
    const auto gp = ctx.gpr[28];
    const auto sp = ctx.gpr[29];
    const auto player_position = ctx.gpr[2];
    if (slot >= kParkedSlotTable &&
        slot < kParkedSlotTable + kParkedSlotSize * kParkedSlotCapacity &&
        (slot - kParkedSlotTable) % kParkedSlotSize == 0u &&
        memory.load32(slot + 40u) == 0xFFFFFFFFu &&
        memory.load8(slot + 28u) == 0u && memory.load8(slot + 46u) == 0u &&
        memory.load8(gp + 10389u) == 0u && memory.contains(sp, 76u) &&
        memory.load32(sp + 52u) == 0x08AED77Cu && memory.load32(sp + 72u) == 0x08AED99Cu &&
        memory.contains(player_position, 8u) &&
        std::hypot(read_float(memory, slot + 4u) - read_float(memory, player_position),
                   read_float(memory, slot + 8u) - read_float(memory, player_position + 4u)) <= 180.0f &&
        may_be_on_screen(memory, slot + 4u, 5.0f)) {
        static const bool diagnostics = std::getenv("PSPRECOMP_WORLD_TRANSITION_DIAG") != nullptr;
        if (diagnostics) {
            static std::bitset<kParkedSlotCapacity> logged;
            const auto index = (slot - kParkedSlotTable) / kParkedSlotSize;
            if (!logged.test(index)) {
                logged.set(index);
                std::fprintf(stderr, "[eu-parked-visibility] deferred slot=%u x=%.2f y=%.2f\n",
                             index, read_float(memory, slot + 4u), read_float(memory, slot + 8u));
            }
        }
        // Take the eligibility routine's existing false return. Its stack and
        // the scheduler's retry and active-vehicle bookkeeping remain intact.
        ctx.set_gpr(2u, 0u);
        ctx.pc = kParkedEligibilityEpilogue;
    }
}

void test_road_visibility_filter(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    auto &memory = runtime.memory();
    const auto stack = ctx.gpr[29];
    const auto position = ctx.gpr[6];
    const auto caller = memory.contains(stack, 1140u) && ctx.gpr[31] == kRandomTrafficSpawnReturn
        ? memory.load32(stack + 1136u) : 0u;
    const bool normal_traffic = caller == 0x08B41668u || caller == 0x08B41674u;

    auto view = memory.aot_fast_view();
    psprecomp::recomp_unit_0093_entry(runtime, ctx, 351u, view);
    if (!normal_traffic || ctx.pc != kRandomTrafficSpawnReturn || ctx.gpr[29] != stack ||
        ctx.gpr[2] == 0u || position != stack + 48u)
        return;

    if (!ordinary_ambient_spawn(memory, ctx.gpr[28]) || !may_be_on_screen(memory, position, 5.0f))
        return;

    static const bool diagnostics = std::getenv("PSPRECOMP_WORLD_TRANSITION_DIAG") != nullptr;
    if (diagnostics) {
        static std::uint32_t last_batch = UINT32_MAX;
        const auto batch = memory.load32(ctx.gpr[28] + 7796u) / 30u;
        if (batch != last_batch) {
            last_batch = batch;
            std::fprintf(stderr, "[eu-road-visibility] deferred x=%.2f y=%.2f\n",
                         read_float(memory, position), read_float(memory, position + 4u));
        }
    }
    // Report an unavailable road candidate to the stock scheduler before any
    // vehicle is allocated. Its next attempt can choose another lane or sector.
    ctx.set_gpr(2u, 0u);
}

void test_pedestrian_visibility_filter(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    auto &memory = runtime.memory();
    const auto stack = ctx.gpr[29];
    const auto position = ctx.gpr[5];
    const bool normal_pedestrian = ctx.gpr[31] == kRandomPedestrianSpawnReturn &&
        memory.contains(stack, 2468u) && memory.load32(stack + 2464u) == kAmbientPedestrianReturn;

    auto view = memory.aot_fast_view();
    psprecomp::recomp_unit_0093_entry(runtime, ctx, 403u, view);
    if (!normal_pedestrian || ctx.pc != kRandomPedestrianSpawnReturn || ctx.gpr[29] != stack ||
        ctx.gpr[2] == 0u || position != stack + 48u ||
        !ordinary_ambient_spawn(memory, ctx.gpr[28]) || !may_be_on_screen(memory, position, 1.5f))
        return;

    static const bool diagnostics = std::getenv("PSPRECOMP_WORLD_TRANSITION_DIAG") != nullptr;
    if (diagnostics) {
        static std::uint32_t last_batch = UINT32_MAX;
        const auto batch = memory.load32(ctx.gpr[28] + 7796u) / 30u;
        if (batch != last_batch) {
            last_batch = batch;
            std::fprintf(stderr, "[eu-pedestrian-visibility] deferred x=%.2f y=%.2f\n",
                         read_float(memory, position), read_float(memory, position + 4u));
        }
    }
    // The regular population update handles a failed point before allocating a ped.
    // The 100-attempt fill path uses a different return site and keeps its stock behavior.
    ctx.set_gpr(2u, 0u);
}

struct EntityPool {
    std::uint32_t objects{};
    std::uint32_t flags{};
    bool operator==(const EntityPool &) const = default;
};

struct PedSample {
    std::uint8_t generation{kFreeSlot};
    std::uint32_t frame{};
    float x{}, y{};
    bool regular_spawn{}, moved{};
};

struct VehicleSample {
    std::uint8_t generation{kFreeSlot};
    float x{}, y{};
};

struct PopulationDiagnostics {
    EntityPool pool, before_pool, vehicle_pool;
    std::uint32_t stack{}, attempts{}, returns{}, successes{};
    std::int32_t thread{};
    bool saw_update{}, saw_return{};
    std::array<std::uint8_t, kPedPoolCapacity> before;
    std::array<PedSample, kPedPoolCapacity> samples;
    std::array<VehicleSample, kVehiclePoolCapacity> vehicles;
    std::uint32_t vehicle_frame{};
} population_diagnostics;

EntityPool read_pool(const psprecomp::GuestMemory &memory, std::uint32_t address,
                     std::uint32_t capacity, std::uint32_t stride) {
    if (!memory.contains(address, 4u))
        return {};
    const auto pool = memory.load32(address);
    if (pool < psprecomp::GuestMemory::kPhysicalBase || !memory.contains(pool, 12u) ||
        memory.load32(pool + 8u) != capacity)
        return {};
    const auto objects = memory.load32(pool);
    const auto flags = memory.load32(pool + 4u);
    if (objects < psprecomp::GuestMemory::kPhysicalBase || flags < psprecomp::GuestMemory::kPhysicalBase ||
        !memory.contains(objects, capacity * stride) || !memory.contains(flags, capacity))
        return {};
    return {objects, flags};
}

EntityPool read_ped_pool(const psprecomp::GuestMemory &memory, std::uint32_t gp) {
    return read_pool(memory, gp - 15976u, kPedPoolCapacity, kPedSize);
}

void trace_vehicle_pool(const psprecomp::GuestMemory &memory, std::uint32_t gp, std::uint32_t frame) {
    auto &diag = population_diagnostics;
    const auto pool = read_pool(memory, gp - 15972u, kVehiclePoolCapacity, kVehicleSize);
    const bool compare = pool == diag.vehicle_pool && frame > diag.vehicle_frame;
    unsigned active = 0, moved = 0;
    // Pool-wide displacement includes the player and scripted vehicles. Compare
    // only the same allocation, never a new vehicle reusing an old slot.
    for (unsigned slot = 0; pool.flags != 0u && slot < kVehiclePoolCapacity; ++slot) {
        auto &sample = diag.vehicles[slot];
        const auto flags = memory.load8(pool.flags + slot);
        if ((flags & kFreeSlot) != 0u) {
            sample = {};
            continue;
        }
        ++active;
        const auto vehicle = pool.objects + slot * kVehicleSize;
        const float x = read_float(memory, vehicle + 48u);
        const float y = read_float(memory, vehicle + 52u);
        if (!std::isfinite(x) || !std::isfinite(y)) {
            sample = {};
            continue;
        }
        if (compare && flags == sample.generation && std::hypot(x - sample.x, y - sample.y) >= 1.0f)
            ++moved;
        sample = {flags, x, y};
    }
    std::fprintf(stderr, "[eu-vehicles] update frame=%u pool=%u active=%u moved=%u frames=%u\n",
                 frame, pool.flags != 0u ? 1u : 0u, active, moved, compare ? frame - diag.vehicle_frame : 0u);
    diag.vehicle_pool = pool;
    diag.vehicle_frame = frame;
}

void trace_population_update(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    auto &memory = runtime.memory();
    auto &diag = population_diagnostics;
    const auto frame = memory.load32(ctx.gpr[28] + 7796u);
    if (!diag.saw_update || frame % 15u == 0u) {
        const auto pool = read_ped_pool(memory, ctx.gpr[28]);
        if (diag.pool != pool) {
            diag.pool = pool;
            diag.samples.fill({});
        }
        unsigned active_on_foot = 0;
        if (pool.flags != 0u) {
            const auto player = memory.load32(0x08BDE870u);
            const auto other_player = memory.load32(0x08BDE870u + 352u);
            for (unsigned slot = 0; slot < kPedPoolCapacity; ++slot) {
                const auto flags = memory.load8(pool.flags + slot);
                const auto ped = pool.objects + slot * kPedSize;
                auto &sample = diag.samples[slot];
                if ((flags & kFreeSlot) != 0u || ped == player || ped == other_player ||
                    memory.load32(ped + 1152u) != 0u) {
                    sample = {};
                    continue;
                }
                ++active_on_foot;
                const float x = read_float(memory, ped + 48u);
                const float y = read_float(memory, ped + 52u);
                if (!std::isfinite(x) || !std::isfinite(y))
                    continue;
                if (flags != sample.generation) {
                    sample = {flags, frame, x, y};
                    continue;
                }
                if (sample.moved || frame == sample.frame)
                    continue;
                const float distance = std::hypot(x - sample.x, y - sample.y);
                if (distance >= 1.0f && std::isfinite(distance)) {
                    std::fprintf(stderr, "[eu-pedestrians] moved slot=%u generation=%u frame=%u frames=%u xy=%.2f,%.2f distance=%.2f source=%s\n",
                                 slot, unsigned(flags), frame, frame - sample.frame, x, y, distance,
                                 sample.regular_spawn ? "regular" : "pool");
                    sample.moved = true;
                }
            }
        }
        if (!diag.saw_update || frame % 120u == 0u) {
            trace_vehicle_pool(memory, ctx.gpr[28], frame);
            std::fprintf(stderr, "[eu-pedestrians] update frame=%u enabled=%u pool=%u on_foot=%u attempts=%u returns=%u successes=%u\n",
                         frame, ctx.gpr[4], pool.flags != 0u ? 1u : 0u, active_on_foot,
                         diag.attempts, diag.returns, diag.successes);
        }
        diag.saw_update = true;
    }
    auto view = memory.aot_fast_view();
    psprecomp::recomp_unit_0112_entry(runtime, ctx, 813u, view);
}

void trace_ambient_pedestrian_attempt(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    auto &memory = runtime.memory();
    if (ctx.gpr[31] == kAmbientPedestrianReturn) {
        auto &diag = population_diagnostics;
        const auto pool = read_ped_pool(memory, ctx.gpr[28]);
        if (diag.pool != pool) {
            diag.pool = pool;
            diag.samples.fill({});
        }
        diag.before_pool = pool;
        diag.stack = ctx.gpr[29];
        diag.thread = psprecomp::runtime_thread_uid();
        if (++diag.attempts == 1u) {
            std::fprintf(stderr, "[eu-pedestrians] first attempt frame=%u pool=%u\n",
                         memory.load32(ctx.gpr[28] + 7796u), pool.flags != 0u ? 1u : 0u);
        }
        if (pool.flags != 0u) {
            for (unsigned slot = 0; slot < kPedPoolCapacity; ++slot)
                diag.before[slot] = memory.load8(pool.flags + slot);
        }
    }
    auto view = memory.aot_fast_view();
    psprecomp::recomp_unit_0113_entry(runtime, ctx, 362u, view);
}

void trace_ambient_pedestrian_return(psprecomp::Runtime &runtime, psprecomp::AllegrexContext &ctx) {
    auto &memory = runtime.memory();
    auto &diag = population_diagnostics;
    const bool matched = diag.stack != 0u && ctx.gpr[29] == diag.stack && psprecomp::runtime_thread_uid() == diag.thread;
    if (!diag.saw_return || (matched && diag.returns == 0u)) {
        std::fprintf(stderr, "[eu-pedestrians] first return result=%u matched=%u attempts=%u\n",
                     ctx.gpr[2], matched ? 1u : 0u, diag.attempts);
        diag.saw_return = true;
    }
    if (matched) {
        diag.stack = 0u;
        ++diag.returns;
        const auto frame = memory.load32(ctx.gpr[28] + 7796u);
        if (ctx.gpr[2] == 1u) {
            ++diag.successes;
            std::fprintf(stderr, "[eu-pedestrians] success frame=%u attempts=%u successes=%u\n",
                         frame, diag.attempts, diag.successes);
        }
        const auto pool = read_ped_pool(memory, ctx.gpr[28]);
        if (pool.flags != 0u && pool == diag.before_pool && pool == diag.pool) {
            for (unsigned slot = 0; slot < kPedPoolCapacity; ++slot) {
                const auto flags = memory.load8(pool.flags + slot);
                const auto ped = pool.objects + slot * kPedSize;
                if ((flags & kFreeSlot) != 0u || flags == diag.before[slot] || memory.load32(ped + 1152u) != 0u)
                    continue;
                const float x = read_float(memory, ped + 48u);
                const float y = read_float(memory, ped + 52u);
                const float z = read_float(memory, ped + 56u);
                if (std::isfinite(x) && std::isfinite(y) && std::isfinite(z)) {
                    diag.samples[slot] = {flags, frame, x, y, true};
                    std::fprintf(stderr, "[eu-pedestrians] spawned slot=%u generation=%u frame=%u xyz=%.2f,%.2f,%.2f result=%u\n",
                                 slot, unsigned(flags), frame, x, y, z, ctx.gpr[2]);
                }
            }
        }
    }
    auto view = memory.aot_fast_view();
    psprecomp::recomp_unit_0112_entry(runtime, ctx, 830u, view);
}

} // namespace

void install_european_population_spawn_visibility(psprecomp::Runtime &runtime) {
    const auto &memory = runtime.memory();
    const bool trace_pedestrians = std::getenv("PSPRECOMP_EU_PEDESTRIAN_DIAG") != nullptr;
    if (trace_pedestrians && runtime.has_function(kUpdatePopulation) &&
        runtime.has_function(kSpawnAmbientPedestrians) && runtime.has_function(kAmbientPedestrianReturn) &&
        memory.load32(kUpdatePopulation) == 0x27BDFFE0u &&
        memory.load32(kUpdatePopulation + 4u) == 0xE7B40000u &&
        memory.load32(0x08AC5350u) == 0x0E271D93u &&
        memory.load32(kSpawnAmbientPedestrians) == 0x27BDF650u &&
        memory.load32(kSpawnAmbientPedestrians + 4u) == 0xE7B40964u &&
        memory.load32(kAmbientPedestrianReturn - 8u) == 0x0E272577u &&
        memory.load32(kAmbientPedestrianReturn) == 0xC7B40000u) {
        // A generated call can yield before its epilogue. Observe the caller's
        // actual resume point, pairing it with the original stack and PSP thread.
        population_diagnostics = {};
        runtime.register_function(kUpdatePopulation, &trace_population_update, "vcs_eu_population_update");
        runtime.register_function(kSpawnAmbientPedestrians, &trace_ambient_pedestrian_attempt, "vcs_eu_pedestrian_attempt");
        runtime.register_function(kAmbientPedestrianReturn, &trace_ambient_pedestrian_return, "vcs_eu_pedestrian_return");
        bool test_filter = false;
        if (std::getenv("PSPRECOMP_TEST_EU_PED_FILTER") != nullptr &&
            runtime.has_function(kFindPedestrianSpawn) && memory.load32(kFindPedestrianSpawn) == 0x27BDFE70u &&
            memory.load32(kRandomPedestrianSpawnReturn - 8u) == 0x0E25EC21u) {
            runtime.register_function(kFindPedestrianSpawn, &test_pedestrian_visibility_filter,
                                      "vcs_eu_pedestrian_test_visibility");
            test_filter = true;
        }
        std::fprintf(stderr, "[eu-pedestrians] diagnostics enabled test_filter=%u\n", test_filter ? 1u : 0u);
    } else if (trace_pedestrians) {
        std::fprintf(stderr, "[eu-pedestrians] diagnostics unavailable for this executable\n");
    }

    if (std::getenv("PSPRECOMP_NO_EU_POPULATION_VISIBILITY") != nullptr)
        return;

    if (runtime.has_function(kPlayerPosition) && runtime.has_function(kParkedEligibilityEpilogue) &&
        memory.load32(kPlayerPosition) == 0x27BDFFF0u && memory.load32(kPlayerPosition + 4u) == 0x93851579u &&
        memory.load32(kParkedPositionReturn - 8u) == 0x0E2581E2u &&
        memory.load32(kParkedEligibilityEpilogue) == 0xC7B40020u) {
        runtime.register_function(kPlayerPosition, &parked_player_position, "vcs_eu_parked_visibility");
    }
    // A rejected road point exits the entire attempt at 0x08B4796C. Keep the
    // original zone and vehicle selection untouched outside explicit A/B runs.
    if (trace_pedestrians && std::getenv("PSPRECOMP_TEST_EU_ROAD_FILTER") != nullptr &&
        runtime.has_function(kFindRoadSpawn) && memory.load32(kFindRoadSpawn) == 0x27BDFE80u &&
        memory.load32(kRandomTrafficSpawnReturn - 8u) == 0x0E25EA5Fu &&
        memory.load32(0x08B41660u) == 0x0E2D1B9Du) {
        runtime.register_function(kFindRoadSpawn, &test_road_visibility_filter, "vcs_eu_road_test_visibility");
        std::fprintf(stderr, "[eu-vehicles] test_filter=1\n");
    }
}

} // namespace vcs::patches
