#include "pal_game_clock.hpp"
#include "psprecomp/runtime.hpp"

#include <bit>
#include <cstdint>
#include <optional>

namespace vcs::patches {
namespace {
constexpr std::uint32_t timer_resume = 0x08A115D0u;
constexpr std::uint32_t script_call = 0x08861E2Cu;
constexpr std::uint32_t script_return = 0x088698B4u;
constexpr std::uint32_t hud_entry = 0x08AA3F24u;
constexpr std::uint32_t hud_apply = 0x08AA3BD8u;
constexpr std::uint32_t ticks_per_ms = 294912u;
constexpr std::uint32_t game_ms = 7692u;
constexpr std::uint32_t unclipped_ms = 7696u;
constexpr std::uint32_t previous_ms = 7700u;
constexpr std::uint32_t time_scale = 7704u;
constexpr std::uint32_t time_step = 7708u;
constexpr std::uint32_t frame_number = 7796u;
constexpr std::uint32_t fixed_step = 7924u;
constexpr std::uint32_t elapsed_ticks = 9784u;
constexpr std::uint32_t script_space_offset = 29148u;

psprecomp::Runtime::RecompiledFunction original_timer{};
psprecomp::Runtime::RecompiledFunction original_script_call{};
psprecomp::Runtime::RecompiledFunction original_hud{};
struct Fraction {
    std::uint32_t ticks{};
    std::uint32_t last_ms{};
    std::uint32_t last_frame{};
    std::uint32_t step_bits{};
};
Fraction fraction;

void finish_pal_timer(psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
    // This continuation follows the timer's cross-unit system time query.
    // Let the original code calculate all flags, limits and physics first.
    auto &memory = rt.memory();
    const auto gp = ctx.gpr[28];
    if (!memory.contains(gp, elapsed_ticks + 4u)) {
        fraction = {};
        original_timer(rt, ctx);
        return;
    }
    const auto frame = memory.load32(gp + frame_number);
    const auto before = memory.load32(gp + game_ms);
    const auto other = memory.load32(gp + unclipped_ms);
    original_timer(rt, ctx);
    const auto current = memory.load32(gp + game_ms);
    const auto ticks = memory.load32(gp + elapsed_ticks);
    const auto whole = ticks / ticks_per_ms;
    // Only ordinary unscaled updates that advanced both counters by the
    // truncated amount are eligible. Leave cutscenes, load/reset, pause and
    // the original 60 ms cap entirely under the game's control.
    if (memory.load32(gp + frame_number) != frame + 1u ||
        memory.load32(gp + previous_ms) != before ||
        memory.load32(gp + time_scale) != std::bit_cast<std::uint32_t>(1.0f) ||
        memory.load8(gp + fixed_step) == 1u || ticks == 0 || whole >= 60u ||
        current - before != whole || memory.load32(gp + unclipped_ms) - other != whole) {
        fraction = {};
        return;
    }
    if (frame != fraction.last_frame || before != fraction.last_ms) fraction = {};
    // The original conversion drops up to 0.999 ms every frame. Carry only
    // the sub-millisecond remainder so a change in FPS cannot change the rate.
    const auto accumulated = fraction.ticks + ticks % ticks_per_ms;
    const auto extra = accumulated / ticks_per_ms;
    fraction = {accumulated % ticks_per_ms, current + extra, frame + 1u, memory.load32(gp + time_step)};
    if (extra) {
        memory.store32(gp + game_ms, current + extra);
        memory.store32(gp + unclipped_ms, other + whole + extra);
    }
}

// Scripts and the HUD each truncate the floating point timestep again. Use
// the same integer delta as the game clock, only for this exact normal frame.
std::optional<std::uint32_t> frame_ms(const psprecomp::GuestMemory &m, std::uint32_t gp) {
    if (!fraction.step_bits || gp < script_space_offset ||
        !m.contains(gp - script_space_offset, script_space_offset + fixed_step + 1u) ||
        m.load32(gp + frame_number) != fraction.last_frame ||
        m.load32(gp + game_ms) != fraction.last_ms ||
        m.load32(gp + time_step) != fraction.step_bits ||
        m.load32(gp + time_scale) != std::bit_cast<std::uint32_t>(1.0f) ||
        m.load8(gp + fixed_step) == 1u) return std::nullopt;
    const auto delta = fraction.last_ms - m.load32(gp + previous_ms);
    if (delta > 60u) return std::nullopt;
    return delta;
}

void script_clock(psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
    // The script loop has just calculated s0. Its first cross-unit call
    // preserves s0, then the loop adds it to both timers of every active
    // script. Never write script variables or interfere with their resets.
    if (ctx.gpr[31] == script_return) {
        if (const auto delta = frame_ms(rt.memory(), ctx.gpr[28])) ctx.set_gpr(16, *delta);
    }
    original_script_call(rt, ctx);
}

void hud_clock(psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
    auto &m = rt.memory();
    const auto gp = ctx.gpr[28], timer = ctx.gpr[4], sp = ctx.gpr[29];
    const auto delta = frame_ms(m, gp);
    if (!delta || !m.contains(timer, 334u) || m.load8(timer + 333u) ||
        !m.load32(timer) || sp < 32u || !m.contains(sp - 32u, 32u)) {
        original_hud(rt, ctx);
        return;
    }
    const auto address = m.load32(gp - script_space_offset) + m.load32(timer);
    if (!m.contains(address, 4u)) {
        original_hud(rt, ctx);
        return;
    }
    // The PAL HUD has one clock. Reproduce the two 16-byte stack frames of
    // 08AA3F24 and 08AA3B58, then resume immediately after the conversion.
    // The game still handles direction, expiry, final beeps and both returns.
    m.store32(sp - 16u, ctx.gpr[16]);
    m.store32(sp - 12u, ctx.gpr[17]);
    m.store32(sp - 8u, ctx.gpr[31]);
    m.store32(sp - 24u, 0x08AA3F50u);
    ctx.set_gpr(29, sp - 32u);
    ctx.set_gpr(31, 0x08AA3F50u);
    ctx.set_gpr(16, timer);
    ctx.set_gpr(17, 0u);
    ctx.set_gpr(5, 1000u);
    ctx.set_gpr(6, m.load32(address));
    ctx.set_gpr(8, address);
    ctx.set_gpr(9, *delta);
    ctx.pc = hud_apply;
}
} // namespace

std::optional<std::uint32_t> pal_game_time_ms(const psprecomp::GuestMemory &memory, std::uint32_t gp) {
    if (!frame_ms(memory, gp)) return std::nullopt;
    return fraction.last_ms;
}

bool install_pal_game_clock(psprecomp::Runtime &rt) {
    const auto &memory = rt.memory();
    // ULES-00502 1.02. Check all three layouts and dispatch points before
    // installing any hook. Avoid relocated call operands in the signatures.
    if (!memory.contains(timer_resume, 0x08A11864u - timer_resume) ||
        memory.load32(timer_resume) != 0xC6100020u ||
        memory.load32(0x08A11710u) != 0xAF861E0Cu ||
        memory.load32(0x08A11768u) != 0xAF851E10u ||
        memory.load32(0x08A1182Cu) != 0xAF851E0Cu ||
        memory.load32(0x08A11860u) != 0xAF841E74u ||
        !memory.contains(script_call, 0x08869B00u - script_call) ||
        memory.load32(script_call) != 0x27BDFFE0u ||
        memory.load32(0x08869838u) != 0xC78C1E1Cu ||
        memory.load32(0x0886987Cu) != 0x44106000u ||
        memory.load32(0x08869AE0u) != 0x8FB00040u ||
        memory.load32(0x08869AF0u) != 0xACC401F4u ||
        memory.load32(0x08869AFCu) != 0xACC401F8u ||
        !memory.contains(0x08AA3B58u, 0x08AA3F78u - 0x08AA3B58u) ||
        memory.load32(hud_entry) != 0x27BDFFF0u ||
        memory.load32(hud_entry + 4u) != 0x9085014Du ||
        memory.load32(0x08AA3B58u) != 0x27BDFFF0u ||
        memory.load32(0x08AA3B6Cu) != 0xC78F1E1Cu ||
        memory.load32(hud_apply) != 0x00C5001Au ||
        memory.load32(0x08AA3BECu) != 0x00C93023u ||
        memory.load32(0x08AA3C80u) != 0x00C92021u ||
        !rt.has_function(timer_resume) || !rt.has_function(script_call) ||
        !rt.has_function(hud_entry) || !rt.has_function(hud_apply)) return false;
    const auto replace = [&](auto pc, auto hook, auto &original, const char *name) {
        const auto previous = rt.replace_function(pc, hook, name);
        if (previous != hook) original = previous;
    };
    replace(timer_resume, &finish_pal_timer, original_timer, "vcs_pal_timer");
    replace(script_call, &script_clock, original_script_call, "vcs_pal_script_clock");
    replace(hud_entry, &hud_clock, original_hud, "vcs_pal_hud_clock");
    fraction = {};
    return true;
}
} // namespace vcs::patches
