#pragma once

#include <chrono>
#include <cstdio>
#include <cstdlib>

namespace vcs {

// MinGW can write the parts of a formatted line separately to unbuffered
// stderr. Keep the render thread to one write per sample, even with a pipe.
template <typename... Args>
inline void write_frame_diagnostic(const char *format, Args... args) noexcept {
    char line[512];
    const int length = std::snprintf(line, sizeof(line), format, args...);
    if (length > 0 && static_cast<std::size_t>(length) < sizeof(line)) {
        std::fwrite(line, 1, static_cast<std::size_t>(length), stderr);
    } else if (length >= static_cast<int>(sizeof(line))) {
        std::fprintf(stderr, format, args...);
    }
}

// Present events track the application's handoff. They do not measure monitor scan-out.
inline void log_frame_cadence(const char *event, const char *source) noexcept {
    static const bool enabled = [] {
        const char *value = std::getenv("PSPRECOMP_FRAME_CADENCE_DIAG");
        return value && value[0] != '\0' && value[0] != '0';
    }();
    if (!enabled) return;
    const auto now = std::chrono::steady_clock::now();
    const auto microseconds = std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count();
    write_frame_diagnostic("[frame-cadence] event=%s timestamp_us=%lld source=%s\n",
                           event, static_cast<long long>(microseconds), source);
}

} // namespace vcs
