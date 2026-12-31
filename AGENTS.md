# Project context (`GTA_VCS_RECOMP_PSP`)

## Overview & Identity
- Repository: `Ddiidev/GTA_VCS_RECOMP_PSP` (renamed from `vcs-native-dx12`; evolution of upstream `senyarom/vcs-native` / `VCSNative`, built on `third_party/psprecomp/`).
- Supported game revisions (both generate 234 translation units with load base `0x08804000` and span `0x4000`):
  - **USA:** `ULUS10160 1.03` — manifest `tools/import_data/ulus10160-1.03-assets.json`, ELF SHA-256 `fee2e86c7fe457ab6da463d9fdc16f156a0900adcdaa2fd260206c11907c5d65` (4,611,996 bytes).
  - **Europe (PAL):** `ULES00502 1.02` — manifest `tools/import_data/ules00502-1.02-assets.json`, ELF SHA-256 `3efe17881a0183bf25b1a81302182a8d2f078930a43f2da8dca13cada4e361c9` (4,613,220 bytes).
- Never commit, push, or package user-owned game files: `assets/game/`, `game/generated/`, `game/bootstrap/initial-memory.bin`, `game/bootstrap/metadata.json`, `*.iso`, `*.cso`, `EBOOT_DECRYPTED.*`, `userdata/`, `TASK/`, `last-session.md`, `build*/`, or `tools/windows-deps/`.

## Architecture & Directory Boundaries
- `game/generated/` — locally generated Allegrex-to-C++ corpus (gitignored). Do not hand-edit; regeneration is a deliberate import operation.
- `game/bootstrap/` — locally exported initial memory image & metadata (gitignored), embedded into `VCSNative` via `tools/embed_boot_image.py` (`tools/export_boot_image.cpp` accepts `[expected sha256] [game label]`).
- `runtime/` — execution-only PSP compatibility runtime (`psprecomp_core`). Analysis/code generation stays in `tools/recompiler/` and is never linked into the game.
- `patches/` — handwritten mission, weapon, and FPS timing fixes.
- `graphics/` — Vulkan (including MoltenVK on macOS) and Windows DirectX 12 renderers, F10 ImGui/SDL UI, draw-distance hooks, and HD texture replacement.
  - `graphics/vcs_world_lod.cpp`: targets US `ULUS10160` guest address `kRender = 0x08958D28`. On non-`ULUS10160` images (such as `ULES00502 1.02`), `install_world_lod()` disables itself with a `stderr` message instead of throwing `std::runtime_error`.
- `host/` — OS integration, audio, input, savedata, display windows (`display_window.cpp` Win32 / `display_window_sdl.cpp` SDL), and `windows_launcher.cpp` (`VCSLauncher.exe`).
- `textures/hdtextures/` — optional active combined HD texture pack. Preserve image bytes, alpha, relative manifest paths, source attribution, and catalog metadata.

## Setup & Build Workflows
- **Automated ISO import (`tools/import_game.py`):**
  - Supports **Windows x64**, **macOS Apple Silicon (`arm64`)**, and **Linux x86-64**.
  - Accepts an `.iso`/`.cso` path, an extracted game dir, or **no argument** (auto-detects a single image inside `ISO/`).
  - Extracts `PSP_GAME/USRDIR` + `PSP_GAME/PARAM.SFO` (`7z`/`7zz`, matching `.stem.lower()` for Windows `7z.exe`, or `bsdtar`).
  - Uses PPSSPP in an isolated temporary directory (`--memstick` on Windows, `HOME`/`XDG_CONFIG_HOME` on POSIX) unless `--decrypted-eboot <elf>` is supplied.
  - Builds `vcs_recomp` and `vcs_export_boot_image` with `-DVCS_IMPORT_ONLY=ON -DVCS_BUILD_RECOMPILER=ON`, passing `-DPython3_EXECUTABLE=<sys.executable>` and selecting MinGW `g++` on Windows when `CXX` is unset and no VS Developer environment is active.
  - On Windows, `windows_vulkan_cmake_args()` auto-detects `VULKAN_SDK` or `tools/windows-deps/` (`Vulkan-Headers-*/include` + `glslang-*/bin/glslang*.exe` + `System32/vulkan-1.dll`), falling back to `-DVCS_WINDOWS_VULKAN_GE=OFF` (DX12) when unavailable.
  - On macOS, `cmake/AppleSilicon.cmake` enforces LLVM Clang 21 (`llvm@21`) with the macOS SDK and libc++ headers. Keep AOT optimization enabled; never mask compiler faults with `-O0` (Apple Clang 17 miscompiles unit 0143).
- **Rebuilds without re-importing:**
  - macOS / Linux: `bash tools/build.sh` (runs CTest and `tools/prepare_run.py`). Sanitizer builds do not replace the Release launcher.
  - Windows: `cmake --build build --parallel && python tools/prepare_run.py build`.
  - Steam Deck cross-build from macOS: `tools/build.sh --steamdeck` (native Clang/LLD 21, Linux sysroot, `-O3`). Verify with `tools/test_steamdeck.py --smoke`; never feed a cross-build to `prepare_run.py` on macOS.
- **`tools/prepare_run.py`:**
  - On POSIX, always resolves both ends before `os.path.relpath(target.resolve(), path.parent.resolve())` so macOS `/var` ↔ `/private/var` symlinks never produce `/private/private/...`.
  - On Windows, stages `VCSNative.exe`, `VCSLauncher.exe`, runtime DLLs (including MinGW `libgcc_s_seh-1.dll`, `libstdc++-6.dll`, `libwinpthread-1.dll`), and falls back from symlinks to NTFS junctions (dirs) / hardlinks or copies (files). Disables `[Textures] Enabled=true` on newly generated `userdata/VCSNative.ini` only when `textures/hdtextures/textures.ini` is absent.
- **`tools/verify_import.py`:** selects the manifest matching `game/bootstrap/metadata.json`, handles flat `assets/game/USRDIR` layouts, and skips the HD texture check when `textures/hdtextures` is not present.

## Testing & Safety Rules
- Preserve the user's `assets/game/` dump, `userdata/` settings, saves, and original ISO.
- Before any diagnostic game launch, check for an existing `VCSNative` process. Run at most one test game at a time, stop only the process started for the test, and use bounded automatic shutdown (`PSPRECOMP_STOP_VBLANK=3600`, `PSPRECOMP_WINDOW=0`, `SDL_AUDIODRIVER=dummy`).
- Note for Python unit tests (`tests/launch_tests.py`, `tests/packaging_tests.py`): branch on `sys.platform` (not `os.name`) when tests patch `sys.platform`.
- Clean-checkout CI (`VCS_IMPORT_ONLY=ON -DVCS_BUILD_RECOMPILER=ON -DPSPRECOMP_BUILD_TESTS=ON -DPSPRECOMP_BUILD_PROFILE_TESTS=OFF`) builds `vcs_recomp`, `vcs_export_boot_image`, and `psprecomp_tests`, plus Python test suites (`tests/import_game_tests.py`, `tests/packaging_tests.py`, `tests/launch_tests.py`, `tests/world_catalog_tests.py`).

## GitHub Actions CI
- `.github/workflows/macos-arm64.yml` (`macos-15`, Apple Silicon `arm64`, `llvm@21` + Homebrew deps) and `.github/workflows/windows-x64.yml` (`windows-latest`, MSYS2 `MINGW64` + Python 3.12).
- Both workflows run independently in parallel (a failure in one does not cancel or block the other), validate clean `VCS_IMPORT_ONLY=ON` builds + `psprecomp_tests` + Python suites, and upload clean Option 2 setup bundles (attached to GitHub Releases on `v*` tags).
- Note: `macos-14` is retired on GitHub Actions; keep `macos-15`. MSYS2 does not provide `mingw-w64-x86_64-7zip`.
