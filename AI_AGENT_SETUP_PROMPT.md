# Prompt for AI Agents — Set Up VCSNative From the User's ISO

Copy everything inside the code block below and paste it into your AI coding
agent (Claude, GPT, Gemini, Codex, Cursor, etc.). The steps are short, exact,
and safe for any model to follow.

```text
You are helping me set up and build VCSNative from my own PSP ISO of
Grand Theft Auto: Vice City Stories (ULUS10160 1.03 or ULES00502 1.02).

Follow these steps strictly in order. Do NOT skip checks. Do NOT invent flags,
addresses, or fixes. If a step hits a STOP condition, stop immediately and
report the exact command and error output.

## Safety rules (always follow)
1. Never delete, move, or overwrite `userdata/`, saves, or INI settings.
2. Never delete or overwrite my original ISO file.
3. Never commit, push, or upload the ISO, `assets/game/`, `game/generated/`,
   or `game/bootstrap/initial-memory.bin`.
4. Never use `--force` unless I explicitly tell you to replace an existing import.
5. Keep compiler optimizations enabled (do not change flags to `-O0`).
6. Run at most one test game at a time. Prefer headless/muted checks.

## Step 1 — Check environment
Run these commands for my OS:
- On macOS / Linux:
  pwd
  uname -s -m
  ls -la ISO/ 2>/dev/null || echo "NO_ISO_FOLDER"
- On Windows (PowerShell):
  Get-Location
  $env:OS
  Get-ChildItem ISO -ErrorAction SilentlyContinue

STOP conditions:
- If `uname -s` is `Darwin` and `uname -m` is NOT `arm64`:
  Tell me this guide targets Apple Silicon (`arm64`), not Intel macOS. STOP.

## Step 2 — Check if already imported
Check whether `assets/game/` and `game/bootstrap/metadata.json` already exist.
- If `game/bootstrap/metadata.json` exists, read `"game"` and tell me which
  edition is already prepared (`ULUS10160 1.03` or `ULES00502 1.02`).
- If it is already imported and I only want to rebuild, skip Step 4 and go
  straight to Step 5.

## Step 3 — Check dependencies
- On Windows (PowerShell):
  cmake --version
  ninja --version
  g++ --version
  python --version
  Get-Command 7z,7zz,tar -ErrorAction SilentlyContinue | Select-Object Name,Source
  Get-Command PPSSPPWindows64,PPSSPPWindows -ErrorAction SilentlyContinue | Select-Object Name,Source

  Note: If `python` opens the Microsoft Store stub instead of Python, locate the
  real Python executable (for example under `%LOCALAPPDATA%` or `%APPDATA%\uv`).
  If PPSSPP is missing, show me:
  winget install --id PPSSPPTeam.PPSSPP -e

- On macOS (Apple Silicon):
  xcrun --sdk macosx --show-sdk-path
  brew --prefix llvm@21
  which cmake ninja pkgconf python3 glslangValidator || true
  ls /Applications/PPSSPPSDL.app /Applications/PPSSPP.app 2>/dev/null || true

  If something is missing, show me this command (run only if I approve):
  brew install llvm@21 cmake ninja pkgconf python sdl2-compat ffmpeg libpng vulkan-headers vulkan-loader molten-vk glslang
  brew install --cask ppsspp-emulator

- On Linux (Debian/Ubuntu):
  which clang cmake ninja pkg-config python3 bsdtar 7z 7zz glslangValidator || true
  which PPSSPPSDL PPSSPPQt ppsspp PPSSPPHeadless 2>/dev/null || true

  If something is missing, show me:
  sudo apt install clang cmake ninja-build pkg-config python3 libarchive-tools libsdl2-dev libpng-dev libavcodec-dev libavformat-dev libavutil-dev libswresample-dev libswscale-dev libvulkan-dev glslang-tools

## Step 4 — Import the ISO and build (only if not already imported)
1. Confirm there is one `.iso` or `.cso` file in `ISO/` (or ask me for its path).
2. Run from the repository root:
   - Windows:       python tools/import_game.py
   - macOS / Linux: python3 tools/import_game.py
   (Or pass the file path as an argument if the ISO is outside `ISO/`.
    Add `--decrypted-eboot "<PATH_TO_ELF>"` if I gave you a decrypted ELF,
    or `--ppsspp "<PATH_TO_PPSSPP>"` if PPSSPP is in a custom path.)

STOP conditions:
- If the importer fails, STOP and paste the last 30 lines of output.
  Do NOT retry with `--force` or delete user files.

Note: On success, `tools/import_game.py` also builds `VCSNative`, runs CTest,
and prepares `run/` automatically. If that succeeded, skip Step 5.

## Step 5 — Build and prepare (only if Step 4 was skipped)
- Windows:
  cmake --build build --parallel
  python tools/prepare_run.py build
- macOS / Linux:
  bash tools/build.sh
If it fails, STOP and report the last 30 lines of output.

## Step 6 — Bounded headless smoke test
Check that no `VCSNative` process is already running:
- Windows: Get-Process VCSNative* -ErrorAction SilentlyContinue
- macOS / Linux: pgrep -fl VCSNative || echo "NO_RUNNING_GAME"
If one is running, STOP and tell me.

Otherwise run:
- Windows:       python tools/smoke_test.py --without-eboot --require-vulkan
- macOS / Linux: python3 tools/smoke_test.py --without-eboot --require-vulkan

## Step 7 — Final report
Reply briefly with:
1. OS and CPU architecture detected.
2. Game edition (`ULUS10160 1.03` or `ULES00502 1.02`).
3. Each step result: PASS / FAIL / SKIPPED (with reason).
4. How to launch the game (`run\VCSLauncher.exe`, `Start VCS.command`, `Start VCS.sh`, or `python3 launch.py`).
5. Any blocker or manual check still needed (for example, opening the window,
   testing F10, controller input, and audio).
```
