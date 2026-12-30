#include "pal_game_clock.hpp"
#include "psprecomp/runtime.hpp"
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <stdexcept>

namespace psprecomp {
void register_generated_unit_23(Runtime &);
void register_generated_unit_25(Runtime &);
void register_generated_unit_131(Runtime &);
void register_generated_unit_167(Runtime &);
}
namespace {
constexpr auto gp = 0x08BB2120u;
constexpr auto sample = 0x08E00000u;
constexpr auto stack = 0x09FF0000u;
constexpr auto resume = 0x08A115D0u;
constexpr auto script_space = 0x08D00000u;
constexpr auto active_script = 0x08D80000u;
constexpr auto hud = 0x08BF9EA0u;
constexpr auto variable = 128u;
constexpr auto beeps = sample + 64u;
void check(bool ok, const char *why) {
    if (!ok) throw std::runtime_error(why);
}

void run_until(psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx, std::uint32_t start,
               std::uint32_t stop) {
    ctx.pc = start;
    for (int i = 0; i < 32 && ctx.pc != stop; ++i)
        check(rt.invoke_isolated_aot(ctx.pc, ctx), "unregistered PAL timer continuation");
    check(ctx.pc == stop, "timer failed to return");
}

void update_hud(psprecomp::Runtime &rt) {
    psprecomp::AllegrexContext ctx{};
    ctx.gpr[28] = gp;
    ctx.gpr[4] = hud;
    ctx.gpr[29] = stack;
    ctx.gpr[31] = 0x08953C28u;
    ctx.gpr[16] = 0x1234u;
    ctx.gpr[17] = 0xABCDu;
    run_until(rt, ctx, 0x08AA3F24u, 0x08953C28u);
    check(ctx.gpr[29] == stack && ctx.gpr[16] == 0x1234u && ctx.gpr[17] == 0xABCDu,
          "HUD call did not restore the stack and saved registers");
}

void update_script(psprecomp::Runtime &rt) {
    auto &m = rt.memory();
    psprecomp::AllegrexContext ctx{};
    ctx.gpr[28] = gp;
    ctx.gpr[29] = stack;
    // Execute the real PAL timestep conversion and the call that preserves
    // s0. Skip unrelated world processing, then exercise both timer stores.
    run_until(rt, ctx, 0x088697ECu, 0x088698B4u);
    m.store32(ctx.gpr[29] + 64u, ctx.gpr[16]);
    ctx.gpr[6] = active_script;
    run_until(rt, ctx, 0x08869AD0u, 0x088624A4u);
    check(ctx.gpr[4] == active_script, "updated the wrong script");
}
}

void test_pal_game_clock() {
    psprecomp::Runtime rt;
    psprecomp::register_generated_unit_23(rt);
    psprecomp::register_generated_unit_25(rt);
    psprecomp::register_generated_unit_131(rt);
    psprecomp::register_generated_unit_167(rt);
    auto &m = rt.memory();
    check(!vcs::patches::install_pal_game_clock(rt), "unknown timer code must be left alone");
    m.store32(resume, 0xC6100020u);
    m.store32(0x08A11710u, 0xAF861E0Cu);
    m.store32(0x08A11768u, 0xAF851E10u);
    m.store32(0x08A1182Cu, 0xAF851E0Cu);
    m.store32(0x08A11860u, 0xAF841E74u);
    m.store32(0x08861E2Cu, 0x27BDFFE0u);
    m.store32(0x08869838u, 0xC78C1E1Cu);
    m.store32(0x0886987Cu, 0x44106000u);
    m.store32(0x08869AE0u, 0x8FB00040u);
    m.store32(0x08869AF0u, 0xACC401F4u);
    m.store32(0x08869AFCu, 0xACC401F8u);
    check(!vcs::patches::install_pal_game_clock(rt), "unknown HUD must leave all three clocks alone");
    m.store32(0x08AA3F24u, 0x27BDFFF0u);
    m.store32(0x08AA3F28u, 0x9085014Du);
    m.store32(0x08AA3B58u, 0x27BDFFF0u);
    m.store32(0x08AA3B6Cu, 0xC78F1E1Cu);
    m.store32(0x08AA3BD8u, 0x00C5001Au);
    m.store32(0x08AA3BECu, 0x00C93023u);
    m.store32(0x08AA3C80u, 0x00C92021u);
    m.store32(gp - 29148u, script_space);
    rt.register_function(0x08B660A4u, [](auto &, auto &ctx) {
        ctx.set_gpr(2, 0u);
        ctx.pc = ctx.gpr[31];
    }, "test-empty-world");
    rt.register_function(0x088624A4u, [](auto &, auto &ctx) {
        ctx.pc = ctx.gpr[31];
    }, "test-script-entry");
    rt.register_function(0x08A06684u, [](auto &runtime, auto &ctx) {
        auto &memory = runtime.memory();
        check(ctx.gpr[5] == 168u, "unexpected HUD sound");
        memory.store32(beeps, memory.load32(beeps) + 1u);
        ctx.pc = ctx.gpr[31];
    }, "test-hud-sound");
    const auto tick = [&](float elapsed_ms) {
        psprecomp::AllegrexContext ctx{};
        ctx.gpr[28] = gp;
        ctx.gpr[16] = sample;
        ctx.gpr[29] = stack;
        m.store32(stack + 16, 0x0880F000u);
        m.store32(sample + 32, std::bit_cast<std::uint32_t>(elapsed_ms));
        const auto previous = m.load32(gp + 7692);
        m.store32(gp + 7700, previous);
        check(rt.invoke_isolated_aot(resume, ctx), "PAL timer entry missing");
        check(ctx.gpr[29] == stack + 32 && ctx.pc == 0x0880F000u, "PAL timer return context changed");
        check(m.load32(gp + 7700) == previous, "PAL previous timer changed");
        return m.load32(gp + 7692) - previous;
    };
    m.store32(gp + 7704, std::bit_cast<std::uint32_t>(1.0f));
    check(tick(16.75f) == 16 && tick(16.75f) == 16, "original timer truncation fixture");
    m.store32(hud, variable);
    m.store8(hud + 57, 1);
    m.store32(script_space + variable, 180000u);
    update_hud(rt);
    check(m.load32(script_space + variable) == 179984u, "original HUD truncation fixture");
    check(vcs::patches::install_pal_game_clock(rt), "PAL timer was not installed");
    check(!vcs::patches::pal_game_time_ms(m, gp), "no clock sample before a valid update");
    check(tick(16.75f) == 16 && tick(16.75f) == 17, "timer must carry only the fraction");
    check(vcs::patches::pal_game_time_ms(m, gp) == m.load32(gp + 7692u), "sample misses carried ms");
    check(!vcs::patches::pal_game_time_ms(m, 0u), "unrelated thread exposed a timer");
    check(std::abs(std::bit_cast<float>(m.load32(gp + 7708)) - 0.8375f) < 0.00001f,
          "correcting milliseconds changed the physics timestep");
    // Simulate three minutes at stock 30, native 60 and a live change in rate.
    // At the 120 Hz PAL setting, two virtual display periods still make one frame.
    constexpr std::array jitter{16180u, 17186u, 16699u, 16667u, 18290u, 15076u, 40598u, 16683u, 48900u};
    for (const auto period : {33366u, 16683u, 16684u, 0u, 1u}) {
        check(vcs::patches::install_pal_game_clock(rt), "reinstalling must reset the phase");
        m.store32(gp + 7692, 0);
        m.store32(gp + 7696, 0);
        m.store32(active_script + 500, 0);
        m.store32(active_script + 504, 1000);
        m.store32(hud, variable);
        m.store32(script_space + variable, 180000u);
        m.store32(beeps, 0u);
        std::uint32_t total = 0, index = 0;
        while (total < 180000000u) {
            auto delta = period;
            if (period == 0u) delta = total < 90000000u ? 33366u : 16683u;
            if (period == 1u) delta = jitter[index++ % jitter.size()];
            total += delta;
            tick(static_cast<float>(delta) / 1000.0f);
            const auto elapsed = m.load32(gp + 7692);
            check(std::abs(static_cast<double>(elapsed) - total / 1000.0) < 1.1, "PAL timer drift");
            check(m.load32(gp + 7696) == elapsed, "unclipped timer out of phase");
            update_script(rt);
            check(m.load32(active_script + 500) == elapsed && m.load32(active_script + 504) == elapsed + 1000u,
                  "script clocks do not match elapsed milliseconds");
            update_hud(rt);
            const auto remaining = elapsed < 180000u ? 180000u - elapsed : 0u;
            check(m.load32(script_space + variable) == remaining, "three-minute HUD countdown drifted");
        }
        // The original expiry condition is negative, so an exact zero is
        // cleared on the next update.
        if (m.load32(gp + 7692) == 180000u) {
            tick(16.683f);
            update_hud(rt);
        }
        check(m.load32(hud) == 0 && m.load32(beeps) == 11u, "HUD expiry or warning sounds changed");
    }
    m.store32(hud, variable);
    m.store8(hud + 57, 0u);
    m.store32(script_space + variable, 20u);
    const auto delta = tick(16.8f);
    update_hud(rt);
    check(m.load32(script_space + variable) == 20u + delta, "count-up timer drifted");
    m.store8(hud + 333, 1);
    update_hud(rt);
    check(m.load32(script_space + variable) == 20u + delta, "paused HUD advanced");
    m.store8(hud + 333, 0);
    m.store8(gp + 7745, 1);
    check(tick(33.5f) == 0, "script pause advanced the clock");
    check(!vcs::patches::pal_game_time_ms(m, gp), "paused timer reported as a real-time sample");
    m.store8(gp + 7745, 0);
    m.store8(gp + 7924, 1);
    check(tick(23.9f) == 16 && tick(23.9f) == 16, "scripted fixed timestep lost");
    m.store8(gp + 7924, 0);
    m.store32(gp + 7704, std::bit_cast<std::uint32_t>(0.5f));
    check(tick(15.5f) == 7 && tick(15.5f) == 7, "scripted slow motion changed");
    check(!vcs::patches::pal_game_time_ms(m, gp), "scaled update reported as real time");
    m.store32(gp + 7704, std::bit_cast<std::uint32_t>(1.0f));
    check(tick(400.0f) == 60, "original long-frame clamp changed");
    check(!vcs::patches::pal_game_time_ms(m, gp), "clamped interval reported as real time");
    check(tick(16.9f) == 16, "long frame was paid back on resume");
    m.store32(gp + 7692, 0);
    check(tick(16.9f) == 16, "a new game inherited the old remainder");
}
