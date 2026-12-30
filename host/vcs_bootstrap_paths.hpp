#pragma once

#include <filesystem>
#include <string_view>

namespace vcs {

enum class BootstrapSource { Adjacent, Configuration, CommandLine };

struct BootstrapPaths {
    std::filesystem::path game_root;
    BootstrapSource source{};
};

[[nodiscard]] BootstrapPaths resolve_bootstrap_paths(
    int argc, const char *const *argv,
    const std::filesystem::path &executable_directory,
    std::string_view configured_game_root = {});

} // namespace vcs
