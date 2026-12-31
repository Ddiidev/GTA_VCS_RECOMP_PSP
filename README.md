# VCSNative

VCSNative is a native port of the PSP game **Grand Theft Auto: Vice
City Stories**. The original Allegrex executable
is translated to C++ ahead of time and runs on a small PSP compatibility
runtime. The renderer, audio, input, save-data support and graphics menu are
implemented on the host.

The current builds target Apple Silicon macOS and x86-64 Linux, including Steam
Deck. They include a Vulkan renderer, higher internal resolutions, HD texture
replacement, 30/60/unlimited frame-rate modes and fixes for several pieces of
game logic that used to run too quickly above 30 FPS. Press **F10** in game to
open the graphics settings.

Supply your own game data. The importer and checksum manifests support both the US
release (`ULUS10160 1.03`) and the European release (`ULES00502 1.02`). Keep the
resources, generated code and bootstrap image from the same revision.

For the clean build-from-ISO guide (Option 2 — no game data shipped in
releases), see [SETUP_FROM_ISO.md](SETUP_FROM_ISO.md). To let any AI
coding agent run the setup step by step, use the copy-paste prompt in
[AI_AGENT_SETUP_PROMPT.md](AI_AGENT_SETUP_PROMPT.md).

## Build

Clone the repository and install the host dependencies.

### Apple Silicon Macs

Use a native arm64 terminal on a Mac with an Apple M-series chip. Install
the Xcode Command Line Tools and Homebrew. Verify that `xcrun` finds the
macOS SDK, then install the build and runtime dependencies.

```sh
uname -m
xcrun --sdk macosx --show-sdk-path
brew install llvm@21 cmake ninja pkgconf python sdl2-compat ffmpeg libpng \
  vulkan-headers vulkan-loader molten-vk glslang
```

The importer and game use [LLVM Clang 21](https://formulae.brew.sh/formula/llvm@21)
with the SDK's libc++ headers. If you set `CXX`, point it to that version of
`clang++`. Leave the generated code optimized. Apple Clang 17 has a known
failure in generated unit 0143. SDL handles the window, input and audio.
[MoltenVK](https://formulae.brew.sh/formula/molten-vk) runs the Vulkan renderer
on Metal.

#### Using a checkout prepared on Windows

Start with the matching project sources on the Mac. A Git checkout omits
the following local files, so bring them from your own prepared installation.

- `game/generated/`, including the registry and all generated units
- `game/bootstrap/metadata.json` and `game/bootstrap/initial-memory.bin`
- `assets/game/PSP_GAME/USRDIR/` or `assets/game/USRDIR/`, including the movies

The built-in image allows startup without `SYSDIR`. Keep the HD texture pack in
`textures/hdtextures/` when enabled. Leave Windows binaries, build caches and
Windows INI files behind. Use a fresh build directory on the Mac. Run these
commands from the repository root.

```sh
bash tools/build.sh
python3 tools/smoke_test.py --without-eboot --require-vulkan
```

The build runs CTest and prepares `run/VCSNative.app`. Keep the app inside
the checkout because it links to game data, the world cache and `userdata/`.
Launch with `Start VCS.command` or `python3 launch.py`. Rebuilds preserve
settings and saves. When the original dump starts at `USRDIR`, the build adds
the missing directory level under `run/game-data/` and leaves the dump intact.

The smoke test runs one muted instance with a 180-second limit. It checks the
game revision, Vulkan frames and draws, and settings and save integrity. See
`work/smoke/smoke.json` and `smoke.log`. Add `--visible` to check presentation
in a window. Verify F10, controller input and audible sound during a normal
launch on the Mac. The Windows cross-build checks leave those native checks
open. To inspect a Mac executable on either host without running it, use
`python3 tools/check_macos.py <path-to-VCSNative>`.

### Linux

On Debian or Ubuntu Linux:

```sh
sudo apt install clang cmake ninja-build pkg-config python3 libarchive-tools \
  libsdl2-dev libpng-dev libavcodec-dev libavformat-dev libavutil-dev \
  libswresample-dev libswscale-dev libvulkan-dev glslang-tools
```

### First import from an ISO

Install [PPSSPP](https://www.ppsspp.org/download/) for the initial import
(`brew install --cask ppsspp-emulator` on macOS, `winget install --id PPSSPPTeam.PPSSPP -e` on Windows).
Put your US `1.03` or EU `1.02` ISO/CSO inside `ISO/` (or pass its path directly):

```sh
cd VCSNative
python3 tools/import_game.py
```

The importer checks the game revision, extracts the files needed at runtime and
uses PPSSPP once to obtain the executable in an isolated configuration. The
temporary decrypted executable is translated to C++ locally and removed
afterwards. The generated code and extracted assets stay outside Git. The
importer then builds the game, runs the tests and prepares the launch directory.

Rebuild later with:

```sh
bash tools/build.sh
```

### Windows

On Windows, the launcher runs `VCSNative.exe` for Vulkan. To build the
DirectX 12 alternative, configure a separate build directory with
`-DVCS_WINDOWS_VULKAN_GE=OFF`, build `VCSNative`, and place the resulting
executable beside the launcher as `VCSNativeDX12.exe`. The launcher shares
the INI, assets and save directory between both executables.

### Windows DX12 60 FPS profile

For the Windows PAL build, place the Release executable as
`build-eu-game/bin/Release/VCSNativeDX12-60.exe` alongside the existing
runtime DLLs, `PSP_DATA`, `Textures` and `SAVEDATA`. Run
`Iniciar VCS DX12 60.cmd` from the repository. The script copies
`config/VCSNative-DX12-60.ini` on first use only. It shares the saves and
uses separate settings for 1080p internal rendering, 60 FPS, native GPU
model decoding, HD replacements, 6x model and world distance, and no frame
generation. The regular launcher and its INI remain independent.

New MinGW GCC Release builds for Windows DX12 use `-O3` on 20 frequently
executed AOT units from a city drive. Existing CMake caches retain their
choice. Configure with `-DPSPRECOMP_HOT_GENERATED_OPT_LEVEL=3` to update
an older build or `-DPSPRECOMP_HOT_GENERATED_OPT_LEVEL=1` for the previous
level. This profile leaves the generated sources and floating-point rules
unchanged.

On Windows with DX12, the PAL game follows the host monotonic clock from
its first game frame. The original loader keeps its own startup schedule.
The [PAL clock patch](patches/README.md#pal-game-and-mission-clocks) shares
elapsed milliseconds across the game, scripts and on-screen timer. Selecting
120 in this build still leaves two virtual display waits per game frame, so
the game normally produces about 60 native frames per second.

Use `Medir VCS DX12 60.cmd` to collect native frame timing with a temporary
profile. Run `tools/report_windows_frame_pacing.py` on that session's
`stderr.log` with `--start-vblank` and `--end-vblank` around gameplay.
The `guest_clock` section compares the PSP clock with elapsed host time.
With `PSPRECOMP_GUEST_CLOCK_DIAG=1` the shortcut also records the actual PAL
game timer. The `game_clock` report pairs adjacent normal updates, including
repeated samples when two display waits share a game frame. Paused, scaled
and clamped updates can leave gaps. Check sample coverage, `speed_ratio`
and `fastest_three_seconds` separately for both clocks. A ratio near 1
means real time. Individual mission scripts can still pause their timers.

If the selected window includes a frame marked `native_render=0` (DLSS,
FSR or frame generation enabled), the report omits FPS and sets
`fps_excluded`. Select a native window between settings changes. For older
captures without this marker, verify the active settings separately.

The measurement shortcut enables `PSPRECOMP_FRAME_CPU_DIAG=1`. The report
compares CPU time on the vblank thread with matching wall time for at least
one second. The percentage is relative to one logical processor. Use it
over an interval because Windows reports CPU time in coarse ticks. At 120 Hz
two vblanks can contribute to a single game frame.

With at least 5 GiB of available physical memory at initialization, DX12
can preload up to 1 GiB of registered disc archives and audio, and keep up
to 1.5 GiB of decoded HD textures in system RAM. Visible images take priority
over background world and character decoding. The GPU texture cache has
a separate budget. With performance tuning enabled, DX12 can create empty
texture resources for common dimensions and mip counts at startup. Images
are still uploaded on first use. The reserve uses at most 128 MiB of the
texture heaps, or up to 384 MiB with a 1 GiB cache, at least 4,096 entries,
192 heap pages and 2 GiB available in the local DXGI budget. Other sizes
and exhausted buckets fall back to normal allocation.

For diagnostics, `PSPRECOMP_DX12_TEXTURE_RESERVE=0` skips the startup reserve
while keeping the heap pool. Use `PSPRECOMP_DX12_TEXTURE_HEAP_POOL=0` to
disable both. `PSPRECOMP_DX12_DISC_PRELOAD=0` and `PSPRECOMP_DX12_PRELOAD_HD=0`
disable disc and HD texture preloading independently.

For the optional Windows graphics features, configure these SDK paths:

- `VCS_FSR_SDK_DIR` points to `Kits/FidelityFX` from AMD FSR SDK 2.4. Both
  backends use the temporal upscaler supported by the selected GPU.
- `VCS_DLSS_SDK_DIR` points to NVIDIA DLSS SDK 310.9.16. Building the NGX
  bridge requires the x64 MSVC Build Tools even if the game uses MinGW.
- `VCS_XESS_SDK_DIR` points to Intel XeSS SDK for DirectX 12 frame generation.

CMake stages the required DLLs with the executable. When installing the
DirectX 12 build beside the launcher, copy its SDK DLLs alongside it. The
graphics menu offers the features supported by the active adapter. Select
NVIDIA DLSS or AMD FSR for scaling. For DirectX 12 frame generation, stage
`nvngx_dlssg.dll` when available. The backend checks NVIDIA support and
initialization first and can use XeSS-FG when DLSS-FG is unavailable.
XeSS-FG can combine with DLSS or temporal FSR in DirectX 12. Frame generation
requires direct presentation.

The Windows DX12 menu sets the internal resolution automatically while DLSS
is active. Fullscreen uses the desktop resolution for output. On a 1920×1080
desktop, Quality renders at 1280×720 and reconstructs the scene at 1920×1080.
DLAA (`DLSS=UltraQuality` in the INI) renders at 1920×1080. Both modes cover
the same view as native rendering. The game's 512×320 world region and its
480×272 HUD use separate coordinate systems.

Run `Start VCS.command` on macOS or `Start VCS.sh` on Linux. Saves and settings
live under `userdata/` and survive rebuilds. The Linux executable is native and
does not need Proton.

To cross-compile for Steam Deck on a Mac:

```sh
brew install llvm@21 lld@21 cmake ninja pkgconf glslang python@3.14
bash tools/build.sh --steamdeck
```

`bash tools/build.sh --steamdeck --deploy` also tests and installs the result in
`~/Downloads/VCSNative` on the host named `steamdeck`.

## Game data on a separate drive

Set `DataDirectory` under `[Game]` in `VCSNative.ini` to the directory on the
SSD that contains `PSP_GAME/USRDIR`. Relative paths start at the executable
directory. Leave the setting empty to use the adjacent `PSP_DATA` directory.
The command-line option `--game-root` takes precedence over the INI. Saves
remain in `SAVEDATA` beside the executable.

## Repository layout

- `game/generated/` — local, ignored Allegrex-to-C++ output created by the
  importer from your game copy.
- `runtime/` — the PSP CPU, memory and execution runtime.
- `host/` — operating-system services, input, audio and savedata.
- `graphics/` — renderers and native graphics features.
- `patches/` — game-specific timing and mission fixes.
- `textures/hdtextures/` — the optional HD texture pack.
- `third_party/psprecomp/` — an unchanged, pinned PSPRecomp source snapshot.

## Acknowledgements

VCSNative is an unofficial fan project and is not affiliated with or endorsed
by Rockstar Games or Take-Two Interactive. The original game was developed by
Rockstar Leeds with Rockstar North and published by Rockstar Games. Grand Theft
Auto, Vice City Stories and the original game content belong to their respective
owners. Generated code and locally extracted assets remain subject to the rights
in the original game.

The port is built on
[PSPRecomp](https://github.com/jessicanataliagta/PSPRecomp). The importer uses
[PPSSPP](https://www.ppsspp.org/) to decrypt the user's own executable. Game
timing fixes and the Project2DFX light data are based in part on work by
[ThirteenAG](https://github.com/ThirteenAG/WidescreenFixesPack).

The host code also uses Dear ImGui by Omar Cornut and contributors, xxHash by
Yann Collet, SDL2, FFmpeg, libpng, Vulkan, MoltenVK and glslang. The graphics
work includes SMAA by Jorge Jimenez, Jose I. Echevarria, Belen Masia, Fernando
Navarro and Diego Gutierrez; SimulateHDR/ProperShaders material derived from
work by Jose Negrete (BlueSkyDefender) and its credited contributors; and a
CloudWorks model by Brian Tu (RTU).

HD texture work is credited to DankaishinProductionsModding, TareqGamer,
Parallellines, Djdarko, Ryadica926, SonOfUgly, Solidcal, efonte,
ItzAntonis2012, ASI-Factory, Ilya Kostygov (Till Lindermann) and the Vice Cry
ReBorn Team. File-by-file provenance is recorded in
[the texture sources](textures/hdtextures/SOURCES.md).

Full copyright notices, licenses and pinned upstream revisions are in
[THIRD_PARTY.md](THIRD_PARTY.md). PSPRecomp's MIT license applies to its own
runtime and tools; it does not relicense the game, generated game code or texture
packs.
