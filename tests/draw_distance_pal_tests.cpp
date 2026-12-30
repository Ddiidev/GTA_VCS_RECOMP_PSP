#include "psprecomp/runtime.hpp"
#include "vcs_config.hpp"
#include <array>
#include <bit>
#include <cmath>
#include <iostream>
#include <stdexcept>

namespace vcs { void install_draw_distance_patch(psprecomp::Runtime &, const std::filesystem::path &); }
namespace psprecomp { void register_generated_unit_136(Runtime &); void register_generated_unit_80(Runtime &); }
static void require(bool ok, const char *message) { if (!ok) throw std::runtime_error(message); }

int main() {
    try {
        psprecomp::Runtime runtime;
        constexpr std::uint32_t far_clip = 0x08A1B100u, getter = 0x08A1ED24u;
        constexpr std::uint32_t caller = 0x08A244B4u, after_far_clip = 0x08A244BCu;
        constexpr std::uint32_t resume = 0x08A244CCu, other_resume = resume + 4u;
        constexpr std::uint32_t gp = 0x08BB2120u, camera = 0x09000000u;
        auto &memory = runtime.memory();
        psprecomp::register_generated_unit_136(runtime);
        runtime.register_function(far_clip, [](auto &, auto &ctx) { ctx.pc = ctx.gpr[31]; }, "PAL stock far clip");
        runtime.register_function(getter, [](auto &, auto &ctx) { ctx.pc = ctx.gpr[31]; }, "PAL stock LOD");
        // These EU signatures make the installer recognize the PAL entry points.
        memory.store32(far_clip, 0x03E00008u); memory.store32(far_clip + 4u, 0xE78C1E94u);
        memory.store32(getter, 0x03E00008u); memory.store32(getter + 4u, 0xC780EA80u);
        memory.store32(gp - 5504u, std::bit_cast<std::uint32_t>(0.8f));
        memory.store8(gp - 7080u, 1u); // Yield at the next foreign camera-mode query.
#if defined(VCS_GE_DX12)
        psprecomp::register_generated_unit_80(runtime);
        constexpr std::uint32_t setup = 0x08946490u, thresholds = 0x089464A0u;
        constexpr std::uint32_t eu_camera = 0x08BC81F0u, stack = 0x09100000u;
        memory.store32(setup, 0x27BDFFF0u);
        memory.store32(setup + 8u, 0x0E22420Au);
        memory.store32(thresholds, 0x3C0508BDu);
        memory.store32(thresholds + 4u, 0x24A581F0u);
        const auto visibility = [&](bool patched, unsigned mode) {
            memory.store8(eu_camera + 80u, 1u);
            memory.store16(eu_camera + 720u, mode);
            memory.store32(eu_camera + 1952u, std::bit_cast<std::uint32_t>(1.25f));
            memory.store32(eu_camera + 1960u, std::bit_cast<std::uint32_t>(1.5f));
            psprecomp::AllegrexContext ctx{};
            ctx.gpr[28] = gp;
            ctx.gpr[29] = stack;
            ctx.gpr[31] = 0xdead0000u;
            ctx.gpr[4] = camera;
            if (patched) {
                require(runtime.invoke_isolated_aot(setup, ctx) && ctx.pc == 0x08890828u &&
                        ctx.gpr[31] == thresholds && memory.load32(gp - 18096u) == camera,
                        "PAL vehicle setup must preserve the frame lookup");
            } else {
                ctx.gpr[29] -= 16u;
                memory.store32(ctx.gpr[29], ctx.gpr[31]);
            }
            ctx.gpr[2] = camera;
            require(runtime.invoke_isolated_aot(thresholds, ctx) && ctx.pc == 0xdead0000u &&
                    ctx.gpr[29] == stack && memory.load32(gp - 18092u) == camera + 64u,
                    "PAL visibility continuation corrupted caller state");
            require(memory.load32(eu_camera + 1952u) == std::bit_cast<std::uint32_t>(1.25f),
                    "vehicle LOD changed the population distance");
            std::array<float, 8> result{};
            for (unsigned i = 0; i < result.size(); ++i)
                result[i] = std::bit_cast<float>(memory.load32(gp + 8948u + 4u * i));
            return result;
        };
        const auto stock = visibility(false, 0);
        const auto special = visibility(false, 37);
#endif
        vcs::install_draw_distance_patch(runtime, {});

        vcs::VcsConfiguration config{};
        for (float multiplier : {1.0f, 2.0f, 10.0f, 1.0f}) {
            config.draw_distance = {2.0f, multiplier};
            vcs::publish_graphics_configuration(config);
#if defined(VCS_GE_DX12)
            auto expected = stock;
            for (unsigned i = 0; i < 5; ++i) expected[i] *= multiplier * multiplier;
            require(visibility(true, 0) == expected, "PAL vehicle LOD must scale only five squared distances");
            require(visibility(true, 37).back() == special.back(), "special camera threshold changed");
#endif
            memory.store32(camera + 1960u, std::bit_cast<std::uint32_t>(1.25f));
            psprecomp::AllegrexContext ctx{};
            ctx.gpr[28] = gp; ctx.gpr[16] = camera; ctx.fpr[0] = 500.0f;
            require(runtime.invoke_isolated_aot(caller, ctx) && ctx.pc == far_clip &&
                    ctx.gpr[31] == after_far_clip, "PAL caller reaches the far-clip hook");
            require(runtime.invoke_isolated_aot(far_clip, ctx), "PAL far-clip hook dispatches");
            require(ctx.pc == after_far_clip &&
                    std::abs(std::bit_cast<float>(memory.load32(gp + 7828u)) - 1000.0f) < 0.001f,
                    "PAL far clip follows world multiplier");
            require(runtime.invoke_isolated_aot(after_far_clip, ctx) && ctx.pc == getter &&
                    ctx.gpr[31] == resume, "PAL caller reaches the camera LOD hook");
            require(runtime.invoke_isolated_aot(getter, ctx), "PAL camera LOD hook dispatches");
            require(std::abs(ctx.fpr[0] - 0.8f * multiplier) < 0.0001f && ctx.pc == resume,
                    "PAL camera LOD scales only the intended caller");
            require(runtime.invoke_isolated_aot(resume, ctx) && ctx.pc == 0x08A1DB58u,
                    "PAL continuation yields at the next camera call");
            require(std::abs(std::bit_cast<float>(memory.load32(camera + 1960u)) - multiplier) < 0.0001f,
                    "PAL camera applies stock and configured LOD exactly once");
            require(std::bit_cast<float>(memory.load32(camera + 1952u)) == 1.25f,
                    "PAL companion distance stays stock");
            ctx.gpr[31] = other_resume;
            require(runtime.invoke_isolated_aot(getter, ctx), "PAL stock LOD path dispatches");
            require(std::abs(ctx.fpr[0] - 0.8f) < 0.0001f && ctx.pc == other_resume,
                    "PAL unrelated camera caller keeps stock LOD");
        }
        std::cout << "PAL EU draw-distance far-clip and camera LOD hooks passed\n";
        return 0;
    } catch (const std::exception &error) { std::cerr << error.what() << '\n'; return 1; }
}
