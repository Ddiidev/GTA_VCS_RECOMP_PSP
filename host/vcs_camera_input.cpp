#include "vcs_camera_input.hpp"

#include "vcs_config.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <atomic>

namespace vcs {
namespace {

// Read by the guest thread and written by the controller poll. Relaxed is
// enough: a camera axis one frame stale is not observable, and tearing between
// the two axes is not either.
std::atomic<int> g_axis_x{0};
std::atomic<int> g_axis_y{0};
// Odd values identify an active aim. Advance on both press and release.
std::atomic<std::uint32_t> g_mouse_aim_generation{0u};

} // namespace

bool vcs_camera_hook_enabled() noexcept {
    // Off unless configured: with the hook on, the game's own camera conditions
    // are bypassed, so a session that wants stock PSP behaviour must be able to
    // have it.
    static const bool value = [] {
        const VcsConfiguration &config = vcs_configuration();
        return config.initialized && config.controls.camera_stick;
    }();
    return value;
}

int vcs_camera_axis_x() noexcept { return g_axis_x.load(std::memory_order_relaxed); }

int vcs_mouse_camera_axis(double delta) noexcept {
    const double scaled = std::abs(delta) * (vcs_configuration().controls.mouse_sensitivity / 12.0);
    // The camera squares the input. Start with a square root to keep a
    // small mouse movement useful and roll off smoothly on large sweeps.
    const double magnitude = 192.0 * std::sqrt(scaled / (scaled + 40.0));
    return static_cast<int>(std::lround(std::copysign(magnitude, delta)));
}

std::uint32_t vcs_mouse_aim_session() noexcept {
    const auto generation = g_mouse_aim_generation.load(std::memory_order_relaxed);
    return generation & 1u ? generation : 0u;
}

int vcs_camera_axis_y() noexcept {
    const int y = g_axis_y.load(std::memory_order_relaxed);
    // What the host is handing over, sampled while the player reports the
    // camera stuck. This decides between the two possible stories without
    // another guess: values still arriving while the view refuses to move
    // means the guest is rejecting them, and values collapsing to zero means
    // the fault is on this side of the boundary.
    static const bool diag = std::getenv("PSPRECOMP_CAMERA_DIAG") != nullptr;
    if (diag) {
        static int calls = 0;
        if ((calls++ % 30) == 0)
            std::fprintf(stderr, "[camera] axis x=%d y=%d\n",
                         g_axis_x.load(std::memory_order_relaxed), y);
    }
    return y;
}

float vcs_ped_camera_up_limit_radians() noexcept {
    constexpr float kDegreesToRadians = 0.01745329251994329577f;
    const VcsConfiguration &config = vcs_configuration();
    return static_cast<float>(config.controls.ped_camera_up_limit_degrees) *
           kDegreesToRadians;
}

void vcs_camera_set_axes(int x, int y, bool mouse_aim) noexcept {
    g_axis_x.store(x, std::memory_order_relaxed);
    g_axis_y.store(y, std::memory_order_relaxed);
    const auto generation = g_mouse_aim_generation.load(std::memory_order_relaxed);
    if ((generation & 1u) != static_cast<std::uint32_t>(mouse_aim))
        g_mouse_aim_generation.store(generation + 1u, std::memory_order_relaxed);
}

void vcs_camera_note_return(int value) noexcept {
    static const bool diag = std::getenv("PSPRECOMP_CAMERA_DIAG") != nullptr;
    if (!diag) return;
    // What the Y accessor actually hands back, against what went in. Logged
    // only while the axis is deflected, so looking up and looking down produce
    // two comparable runs of lines and the asymmetry between them is visible.
    const int in = g_axis_y.load(std::memory_order_relaxed);
    if (in == 0) return;
    static int calls = 0;
    if ((calls++ % 20) == 0)
        std::fprintf(stderr, "[camera] Y in=%d out=%d %s\n", in, value,
                     in > 0 ? "(olhando para cima)" : "(olhando para baixo)");
}

void vcs_camera_note_site(unsigned site) noexcept {
    static const bool diag = std::getenv("PSPRECOMP_CAMERA_DIAG") != nullptr;
    if (!diag) return;
    // Four sites, tallied and dumped once a second or so. Which counters keep
    // rising during a stall is the whole answer.
    static std::atomic<unsigned> counts[4]{};
    static std::atomic<unsigned> ticks{0};
    const unsigned index = site & 3u;
    counts[index].fetch_add(1u, std::memory_order_relaxed);
    if ((ticks.fetch_add(1u, std::memory_order_relaxed) % 240u) == 0u) {
        std::fprintf(stderr,
                     "[camera] enterX=%u readX=%u enterY=%u readY=%u  axis x=%d y=%d\n",
                     counts[0].load(std::memory_order_relaxed),
                     counts[1].load(std::memory_order_relaxed),
                     counts[2].load(std::memory_order_relaxed),
                     counts[3].load(std::memory_order_relaxed),
                     g_axis_x.load(std::memory_order_relaxed),
                     g_axis_y.load(std::memory_order_relaxed));
    }
}

void vcs_camera_note_mode(int mode) noexcept {
    static const bool diag = std::getenv("PSPRECOMP_CAMERA_DIAG") != nullptr;
    if (!diag) return;
    // One line per distinct value: the guard is evaluated every frame, and the
    // interesting event is the value changing while the player pitches up.
    static std::atomic<int> last{-9999};
    const int previous = last.exchange(mode, std::memory_order_relaxed);
    if (previous != mode)
        std::fprintf(stderr, "[camera] pad Mode %d -> %d  (camera reads need 0..3)\n",
                     previous, mode);
}

} // namespace vcs
