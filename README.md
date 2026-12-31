# GTA_VCS_RECOMP_PSP

[Leia em Português (pt-BR)](README.pt-BR.md)

**GTA_VCS_RECOMP_PSP** is an evolution of [VCSNative](https://github.com/senyarom/vcs-native), a static Ahead-of-Time (AOT) recompilation of **Grand Theft Auto: Vice City Stories** (PSP) into a native C++ application powered by [PSPRecomp](https://github.com/jessicanataliagta/PSPRecomp).

Instead of emulating the PSP CPU at runtime, the original game executable is translated to C++ on your own machine from your own ISO and compiled natively for **Windows (x64)**, **macOS (Apple Silicon `arm64`)**, and **Linux (x86-64 / Steam Deck)**.

> [!IMPORTANT]
> No game assets, ISOs, decrypted `EBOOT`s, generated C++ game code, or pre-compiled game binaries are included in this repository or its releases. You must supply your own legal copy of the game.

## Screenshots

| Windows DX12 — 1080p (`FPS 60.0`) | City street — 1080p HD textures |
| --- | --- |
| ![GTA Vice City Stories running at 60.0 FPS](screenshots/gameplay-dx12-60fps.png) | ![Driving in Vice City at 1080p with HD textures](screenshots/gameplay-city-hd.png) |

| Windows DX12 graphics menu (`Opções → Gráficos`) | macOS / Linux SDL/Vulkan panel (**F10**) |
| --- | --- |
| ![Windows DX12 graphics settings menu with FSR, DLSS, and Frame Generation](screenshots/graphics-settings-windows-dx12.png) | ![SDL/Vulkan F10 graphics settings panel for macOS and Linux](screenshots/graphics-settings-sdl.png) |

## Compatible ISOs

Only these exact PSP revisions are supported by the importer and checksum manifests:

| Region | Disc ID | Version | Status |
| --- | --- | --- | --- |
| **USA** | `ULUS10160` | `1.03` | Supported |
| **Europe (PAL)** | `ULES00502` | `1.02` | Supported (US-only `NativeWorld` LOD cache disables itself cleanly at startup) |

Both `.iso` and `.cso` images (or already-extracted `PSP_GAME/USRDIR` + `PARAM.SFO` folders) are accepted.

## In-game features & graphics (F10)

Press **F10** (or **Esc** in the panel) during gameplay to adjust settings live without restarting:

- **Presets:** `Performance`, `Balanced`, and `Native HD`.
- **Frame rate & display:** `30`, `60`, or unlimited FPS modes, on-screen **FPS counter**, fullscreen/borderless toggle, desktop or custom internal resolutions, and aspect-ratio options.
- **Textures & filtering:** Bilinear filtering, mipmapping, trilinear/linear mip level filtering, **16× anisotropic filtering**, and optional **HD texture replacement pack** (`textures/hdtextures/`).
- **World distance (experimental):** Independent **Far clip** and **Model LOD** sliders (`1x` = original PSP range; extended ranges increase CPU, GPU, and RAM usage).
- **Gameplay timing fixes:** Mission, weapon, and frame-pacing fixes so game logic stays at real-time speed above 30 FPS.
- **Data preservation:** Settings and saves live under `userdata/` (or `SAVEDATA/` beside the executable) and survive rebuilds.

### Upscaling & Frame Generation (Windows)

When built with the optional vendor SDKs below, the graphics menu automatically exposes features supported by your GPU:

| Feature | SDK build variable | Notes |
| --- | --- | --- |
| **NVIDIA DLSS** (Super Resolution / DLAA) | `VCS_DLSS_SDK_DIR` (DLSS SDK `310.9.16`) | Requires x64 MSVC Build Tools to build the NGX bridge (even when compiling the game with MinGW). Sets internal resolution automatically: on 1080p desktop, **Quality** renders at `1280×720` → `1920×1080`, and **DLAA** (`DLSS=UltraQuality` in INI) renders at `1920×1080`. |
| **AMD FSR** (Temporal upscaler) | `VCS_FSR_SDK_DIR` (`Kits/FidelityFX`, FSR SDK `2.4`) | Supported on both Vulkan and DirectX 12 backends for compatible GPUs. |
| **Frame Generation (DLSS-FG / XeSS-FG)** | `VCS_XESS_SDK_DIR` (Intel XeSS SDK) / `nvngx_dlssg.dll` | DirectX 12 only (requires direct presentation). Checks **NVIDIA DLSS-FG** first when `nvngx_dlssg.dll` is present and falls back to **Intel XeSS-FG** when unavailable. XeSS-FG can be combined with DLSS or temporal FSR. |

CMake stages the required SDK DLLs next to the executable. When placing a DirectX 12 build (`VCSNativeDX12.exe`) beside `VCSLauncher.exe`, copy its SDK DLLs into the same directory.

### Windows DirectX 12 backend & 60 FPS profile

- **Building DX12 instead of Vulkan:** configure with `-DVCS_WINDOWS_VULKAN_GE=OFF` and place the executable beside `VCSLauncher.exe` as `VCSNativeDX12.exe`.
- **DX12 60 FPS profile (`Iniciar VCS DX12 60.cmd`):** place the Release binary at `build-eu-game/bin/Release/VCSNativeDX12-60.exe` alongside the runtime DLLs, `PSP_DATA`, `Textures`, and `SAVEDATA`. On first run it copies `config/VCSNative-DX12-60.ini` (1080p internal, 60 FPS, native GPU model decoding, HD textures, `6×` model/world distance, frame generation off) while sharing saves.
- **Hot-unit optimization:** MinGW GCC Release DX12 builds use `-O3` on 20 frequently executed AOT units (override with `-DPSPRECOMP_HOT_GENERATED_OPT_LEVEL=3` or `1`).
- **Preloading & texture reserve (DX12):** with ≥ 5 GiB free RAM at startup, DX12 can preload up to 1 GiB of disc/audio data and keep up to 1.5 GiB of decoded HD textures in RAM, plus a startup texture resource reserve (128 MiB–384 MiB). Diagnostic switches:
  - `PSPRECOMP_DX12_TEXTURE_RESERVE=0` — skip startup reserve (keep heap pool)
  - `PSPRECOMP_DX12_TEXTURE_HEAP_POOL=0` — disable both reserve and heap pool
  - `PSPRECOMP_DX12_DISC_PRELOAD=0` — disable disc/audio preloading
  - `PSPRECOMP_DX12_PRELOAD_HD=0` — disable HD texture preloading
- **Frame-pacing measurement:** use `Medir VCS DX12 60.cmd` and `tools/report_windows_frame_pacing.py` (with `PSPRECOMP_GUEST_CLOCK_DIAG=1` / `PSPRECOMP_FRAME_CPU_DIAG=1`). Note that `native_render=0` windows (DLSS/FSR/FG active) exclude native FPS from the report.

## What you will find in this repo

- **`runtime/`** — lightweight PSP CPU, memory, and execution runtime.
- **`tools/recompiler/`** — Allegrex-to-C++ analysis and code-generation tools (not linked into the game).
- **`tools/import_game.py`** — automated pipeline that extracts your ISO, verifies checksums, decrypts `EBOOT.BIN` once via PPSSPP, generates C++ units, builds the game, runs tests, and prepares `run/`.
- **`tools/import_data/`** — public SHA-256 checksum manifests for `ULUS10160 1.03` and `ULES00502 1.02`.
- **`host/`** — windowing, input, audio, savedata, and Windows launcher (`VCSLauncher.exe`).
- **`graphics/`** — Vulkan (including MoltenVK on macOS) and Windows DirectX 12 renderers, DLSS/FSR/XeSS integration, F10 UI, draw distance, and HD texture replacement.
- **`patches/`** — game-specific timing and mission fixes (30/60/unlimited FPS support).
- **`textures/hdtextures/`** — optional HD texture replacement pack (with provenance in [SOURCES.md](textures/hdtextures/SOURCES.md)).
- **`SETUP_FROM_ISO.md`** — step-by-step setup guide.
- **`AI_AGENT_SETUP_PROMPT.md`** — copy-paste prompt so any AI coding agent can set up the project for you.
- **`AGENTS.md`** — technical rules and architecture notes for contributors and AI agents.
- **`.github/workflows/`** — independent CI workflows for `windows-latest` (`x64`) and `macos-15` (Apple Silicon `arm64`).

## What you need to use the recomp

1. **A supported PSP ISO/CSO** (`ULUS10160 1.03` or `ULES00502 1.02`) placed in an `ISO/` folder at the repository root.
2. **PPSSPP** (used once in an isolated temporary config to decrypt `EBOOT.BIN`), unless you already have a decrypted ELF (`--decrypted-eboot`).
3. **Host build tools**:
   - **Windows (x64):** CMake, Ninja, MinGW-w64 GCC (or Clang), Python 3, 7-Zip, and PPSSPP (`winget install --id PPSSPPTeam.PPSSPP -e`).
   - **macOS (Apple Silicon):** Xcode Command Line Tools and Homebrew packages (`llvm@21`, `cmake`, `ninja`, `pkgconf`, `python`, `sdl2-compat`, `ffmpeg`, `libpng`, `vulkan-headers`, `vulkan-loader`, `molten-vk`, `glslang`, plus `ppsspp-emulator`).
   - **Linux (Debian/Ubuntu):** `clang`, `cmake`, `ninja-build`, `pkg-config`, `python3`, `libarchive-tools`, `libsdl2-dev`, `libpng-dev`, FFmpeg dev libraries, `libvulkan-dev`, `glslang-tools`, and PPSSPP.

## Quick start

1. Place your single `.iso` or `.cso` file inside `ISO/` at the repository root.
2. Run the importer from the repository root:

```sh
# Windows
python tools/import_game.py

# macOS / Linux
python3 tools/import_game.py
```

3. Once finished, launch the game:
   - **Windows:** `run\VCSLauncher.exe` or `python launch.py`
   - **macOS:** `Start VCS.command` or `python3 launch.py`
   - **Linux:** `Start VCS.sh` or `python3 launch.py`

For detailed instructions, optional flags, and troubleshooting, see [SETUP_FROM_ISO.md](SETUP_FROM_ISO.md). If you want an AI assistant to run the steps for you, use [AI_AGENT_SETUP_PROMPT.md](AI_AGENT_SETUP_PROMPT.md).

## Acknowledgements

This is an unofficial fan project and is not affiliated with Rockstar Games or Take-Two Interactive. It builds on [VCSNative](https://github.com/senyarom/vcs-native), [PSPRecomp](https://github.com/jessicanataliagta/PSPRecomp), [PPSSPP](https://www.ppsspp.org/), and the libraries and texture artists credited in [THIRD_PARTY.md](THIRD_PARTY.md) and [textures/hdtextures/SOURCES.md](textures/hdtextures/SOURCES.md).
