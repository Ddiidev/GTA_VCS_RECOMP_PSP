# GTA_VCS_RECOMP_PSP

[Leia em Português (pt-BR)](README.pt-BR.md)

**GTA_VCS_RECOMP_PSP** is an evolution of [VCSNative](https://github.com/senyarom/vcs-native), a static Ahead-of-Time (AOT) recompilation of **Grand Theft Auto: Vice City Stories** (PSP) into a native C++ application powered by [PSPRecomp](https://github.com/jessicanataliagta/PSPRecomp).

Instead of emulating the PSP CPU at runtime, the original game executable is translated to C++ on your own machine from your own ISO and compiled natively for **Windows (x64)**, **macOS (Apple Silicon `arm64`)**, and **Linux (x86-64 / Steam Deck)**.

> [!IMPORTANT]
> No game assets, ISOs, decrypted `EBOOT`s, generated C++ game code, or pre-compiled game binaries are included in this repository or its releases. You must supply your own legal copy of the game.

## Compatible ISOs

Only these exact PSP revisions are supported by the importer and checksum manifests:

| Region | Disc ID | Version | Status |
| --- | --- | --- | --- |
| **USA** | `ULUS10160` | `1.03` | Supported |
| **Europe (PAL)** | `ULES00502` | `1.02` | Supported (US-only `NativeWorld` LOD cache disables itself cleanly at startup) |

Both `.iso` and `.cso` images (or already-extracted `PSP_GAME/USRDIR` + `PARAM.SFO` folders) are accepted.

## What you will find in this repo

- **`runtime/`** — lightweight PSP CPU, memory, and execution runtime.
- **`tools/recompiler/`** — Allegrex-to-C++ analysis and code-generation tools (not linked into the game).
- **`tools/import_game.py`** — automated pipeline that extracts your ISO, verifies checksums, decrypts `EBOOT.BIN` once via PPSSPP, generates C++ units, builds the game, runs tests, and prepares `run/`.
- **`tools/import_data/`** — public SHA-256 checksum manifests for `ULUS10160 1.03` and `ULES00502 1.02`.
- **`host/`** — windowing, input, audio, savedata, and Windows launcher (`VCSLauncher.exe`).
- **`graphics/`** — Vulkan (including MoltenVK on macOS) and Windows DirectX 12 renderers, F10 graphics settings UI, draw distance, and HD texture replacement.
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

Press **F10** in game to open the graphics settings. Saves and settings live in `userdata/` and are preserved across rebuilds.

For detailed instructions, optional flags, and troubleshooting, see [SETUP_FROM_ISO.md](SETUP_FROM_ISO.md). If you want an AI assistant to run the steps for you, use [AI_AGENT_SETUP_PROMPT.md](AI_AGENT_SETUP_PROMPT.md).

## Acknowledgements

This is an unofficial fan project and is not affiliated with Rockstar Games or Take-Two Interactive. It builds on [VCSNative](https://github.com/senyarom/vcs-native), [PSPRecomp](https://github.com/jessicanataliagta/PSPRecomp), [PPSSPP](https://www.ppsspp.org/), and the libraries and texture artists credited in [THIRD_PARTY.md](THIRD_PARTY.md) and [textures/hdtextures/SOURCES.md](textures/hdtextures/SOURCES.md).
