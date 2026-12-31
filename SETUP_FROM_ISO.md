# VCSNative — Build From Your Own ISO (Option 2)

VCSNative compiles the game's translated C++ code (`game/generated/`) and its
relocated initial memory image (`game/bootstrap/initial-memory.bin`) directly
into the executable. Because of that, a public release **cannot** ship a
ready-to-run `VCSNative` binary with game code inside it.

Instead, use **Option 2**: download the repository (or a clean source/tools
release), put your own PSP ISO inside `ISO/`, and build `VCSNative` locally on
your machine.

> [!IMPORTANT]
> If you want an AI coding assistant to do this for you, copy and paste the
> prompt in [AI_AGENT_SETUP_PROMPT.md](AI_AGENT_SETUP_PROMPT.md).

## Supported editions and platforms

`tools/import_game.py` supports:

- **Editions:** `ULUS10160 1.03` (USA) and `ULES00502 1.02` (Europe)
- **Operating systems:** **Windows (x86-64)**, **macOS (Apple Silicon, arm64)**, and **Linux (x86-64)**

> [!NOTE]
> On `ULES00502 1.02` (Europe), the US-only `NativeWorld` LOD cache hook in
> `graphics/vcs_world_lod.cpp` automatically disables itself at startup instead
> of crashing. Native Apple Silicon Mac rendering/Metal/controller checks still
> require verification on a physical Mac.

## What you need

1. **Your own legally dumped ISO/CSO** of `Grand Theft Auto: Vice City Stories`
   (`ULUS10160 1.03` or `ULES00502 1.02`).
2. **A clean copy of this repository** (never commit `ISO/`, `assets/game/`,
   `game/generated/`, `game/bootstrap/`, or `userdata/`).
3. **Host build tools** for your operating system (listed below).
4. **PPSSPP** (used once, in an isolated config directory, to dump the
   decrypted `EBOOT.BIN` from your ISO) — unless you already have a decrypted
   ELF to pass with `--decrypted-eboot`.

## Folder layout

Place your ISO inside the `ISO/` folder at the repository root:

```text
VCSNative/
├── ISO/
│   └── Grand Theft Auto - Vice City Stories.iso   # Your own ISO (never commit)
├── assets/game/                                   # Created by importer (ignored)
├── game/generated/                                # Created by importer (ignored)
├── game/bootstrap/                                # Created by importer (ignored)
├── userdata/                                      # Settings & saves (preserved)
└── run/                                           # Ready-to-launch app & data
```

> [!WARNING]
> Never delete or overwrite an existing `userdata/` directory. Rebuilds and
> updates preserve settings and saves.

## Step 1 — Install dependencies

### Windows (x86-64)

1. Install **CMake**, **Ninja**, a C++20 toolchain (MinGW-w64 GCC or Clang),
   **Python 3**, **7-Zip** (or built-in `tar` for uncompressed `.iso`), and
   **PPSSPP** (`winget install --id PPSSPPTeam.PPSSPP -e`).
2. Verify tools in PowerShell:

```powershell
cmake --version
ninja --version
g++ --version
python --version
7z i | Select-Object -First 1
```

### macOS (Apple Silicon)

Run in a native `arm64` terminal (`uname -m` must print `arm64`):

```sh
uname -m
xcode-select --install
xcrun --sdk macosx --show-sdk-path
brew install llvm@21 cmake ninja pkgconf python sdl2-compat ffmpeg libpng \
  vulkan-headers vulkan-loader molten-vk glslang
brew install --cask ppsspp-emulator
```

Note: Do **not** use Apple Clang 17 for the build. `cmake/AppleSilicon.cmake`
uses Homebrew `llvm@21` with the macOS SDK headers and keeps AOT optimizations
enabled.

### Linux (Debian / Ubuntu)

```sh
sudo apt install clang cmake ninja-build pkg-config python3 libarchive-tools \
  libsdl2-dev libpng-dev libavcodec-dev libavformat-dev libavutil-dev \
  libswresample-dev libswscale-dev libvulkan-dev glslang-tools
```

Install `p7zip-full` as well if you are importing a `.cso` image, and install
PPSSPP so it is on `PATH` (or pass `--ppsspp <path>`).

## Step 2 — Put your ISO in `ISO/` and run the importer

Put a single `.iso` or `.cso` file inside `ISO/` at the repository root, then
run from the repository root:

- **Windows:**
  ```powershell
  python tools/import_game.py
  ```
- **macOS / Linux:**
  ```sh
  python3 tools/import_game.py
  ```

You can also pass the path explicitly: `python3 tools/import_game.py "/path/to/game.iso"`.

Useful optional flags:

- `--decrypted-eboot <path>` — skip PPSSPP if you already have a decrypted ELF.
- `--ppsspp <path>` — point to a non-standard PPSSPP executable path.
- `--no-build` — only extract, verify, generate C++, and export bootstrap data.
- `--force` — replace a previous local import (does not touch `userdata/`).
- `--jobs <N>` — parallel build jobs (defaults to up to 4).
- `--keep-work` — keep the temporary workspace in `work/` if debugging fails.

What the importer does automatically:

1. Finds your image in `ISO/` (or the path you passed) and extracts
   `PSP_GAME/USRDIR` and `PSP_GAME/PARAM.SFO`.
2. Checks `DISC_ID` and `DISC_VERSION` (`ULUS10160 1.03` or `ULES00502 1.02`).
3. Verifies runtime asset checksums against `tools/import_data/`.
4. Decrypts `EBOOT.BIN` using PPSSPP in an isolated temporary configuration.
5. Verifies the decrypted executable SHA-256 and size.
6. Builds `vcs_recomp` and `vcs_export_boot_image`.
7. Generates the 234 C++ translation units (`game/generated/`) and relocated
   bootstrap memory image (`game/bootstrap/`).
8. Installs verified outputs locally, builds `VCSNative`, runs CTest, and
   prepares `run/` with `userdata/` preserved.

## Step 3 — Verify

Run the bounded headless smoke test from the repository root:

```sh
python3 tools/smoke_test.py --without-eboot --require-vulkan
```

(Use `python` on Windows.)

Then launch the game with:
- **Windows:** `run\VCSLauncher.exe` or `python launch.py`
- **macOS:** `Start VCS.command` or `python3 launch.py`
- **Linux:** `Start VCS.sh` or `python3 launch.py`

Check `work/smoke/smoke.json` and `work/smoke/smoke.log` if the smoke test
reports a problem.

## Step 4 — Rebuild later (without re-importing)

Once `assets/game/`, `game/generated/`, and `game/bootstrap/` exist:

- **macOS / Linux:** `bash tools/build.sh`
- **Windows:** `cmake --build build --parallel && python tools/prepare_run.py build`

## Troubleshooting

- **`Already initialized: assets/game, game/bootstrap`**: Your checkout already
  has a game import. Do not pass `--force` unless you intentionally want to
  replace it.
- **`Unsupported game: DISC_ID=..., DISC_VERSION=...`**: Only `ULUS10160 1.03`
  and `ULES00502 1.02` are supported.
- **`PPSSPP was not found`**: Install PPSSPP (`winget install --id PPSSPPTeam.PPSSPP -e`
  on Windows, `brew install --cask ppsspp-emulator` on macOS) or pass
  `--ppsspp <path>` / `--decrypted-eboot <path>`.
- **Missing `llvm@21` or macOS SDK**: Re-run `brew install llvm@21` and
  `xcrun --sdk macosx --show-sdk-path`.
- **Rebuilds must never touch `userdata/`**: If a script fails before
  completing, stop and report the exact error line rather than deleting user
  folders.
