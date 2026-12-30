#include "vcs_bootstrap_paths.hpp"
#include "psprecomp/common.hpp"
#include <string_view>

namespace vcs {

BootstrapPaths resolve_bootstrap_paths(int argc, const char *const *argv,
                                      const std::filesystem::path &executable_directory,
                                      std::string_view configured_game_root) {
    if (argc > 1) {
        if (argc == 3 && argv && argv[1] && std::string_view(argv[1]) == "--game-root"
            && argv[2] && *argv[2])
            return {std::filesystem::path(argv[2]), BootstrapSource::CommandLine};
        throw psprecomp::Error("Usage: VCSNative [--game-root <extracted game directory>]\n"
                              "The game image is built in; an EBOOT argument is no longer used.");
    }
    if (!configured_game_root.empty()) {
        std::filesystem::path configured;
        try {
            configured = std::filesystem::path(
                std::u8string(configured_game_root.begin(), configured_game_root.end()));
        } catch (const std::filesystem::filesystem_error &) {
            throw psprecomp::Error("Game.DataDirectory must be a valid UTF-8 path.");
        }
        if (configured.has_root_path() && !configured.is_absolute())
            throw psprecomp::Error("Game.DataDirectory must be a full absolute path or relative to the executable.");
        const auto root = executable_directory / configured;
        std::error_code error;
        if (std::filesystem::is_directory(root / "PSP_GAME/USRDIR", error))
            return {root, BootstrapSource::Configuration};
        throw psprecomp::Error("Game.DataDirectory does not contain PSP_GAME/USRDIR: " +
                              std::string(configured_game_root));
    }
    const auto root = executable_directory / "PSP_DATA";
    std::error_code error;
    if (std::filesystem::is_directory(root / "PSP_GAME/USRDIR", error))
        return {root, BootstrapSource::Adjacent};
    throw psprecomp::Error("Game resources were not found at " + root.string() +
                          "/PSP_GAME/USRDIR. Use VCSNative --game-root <extracted game directory>.");
}

} // namespace vcs
