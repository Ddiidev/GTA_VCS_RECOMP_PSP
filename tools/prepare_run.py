#!/usr/bin/env python3
"""Prepare a local run folder using only this checkout and installed libraries."""
from pathlib import Path
import os
import plistlib
import shutil
import subprocess
import sys
from check_macos import check_macos_binary
from prepare_world_catalog import prepare as prepare_world_catalog, psp_game_directory

ROOT = Path(__file__).resolve().parents[1]


def link(target, path):
    path.parent.mkdir(parents=True, exist_ok=True)
    if path.is_symlink():
        if path.resolve() == target.resolve():
            return
        path.unlink()
    elif path.exists():
        if os.name == 'nt' and path.is_dir():
            # Existing NTFS junctions report is_dir() and not is_symlink() on some Python builds.
            if path.resolve() == target.resolve():
                return
        elif os.name == 'nt' and path.is_file():
            shutil.copy2(target, path)
            return
        else:
            raise RuntimeError(f'Refusing to replace a local file: {path}')
    try:
        path.symlink_to(os.path.relpath(target.resolve(), path.parent.resolve()),
                        target_is_directory=target.is_dir())
        return
    except OSError:
        if os.name != 'nt':
            raise
    if target.is_dir():
        subprocess.run(['cmd', '/c', 'mklink', '/J', str(path), str(target)],
                       check=True, stdout=subprocess.DEVNULL)
    else:
        try:
            os.link(target, path)
        except OSError:
            shutil.copy2(target, path)


def stage_windows_runtime_dependencies(source_dir, executable_dir):
    for pattern in ('*.dll', 'COPYING.LGPLv2.1', '*-LICENSE.txt', '*-LICENSE.md', 'VCSLauncher.exe'):
        for item in source_dir.glob(pattern):
            if item.is_file():
                shutil.copy2(item, executable_dir / item.name)
    for compiler_name in ('g++', 'clang++'):
        compiler = shutil.which(compiler_name)
        if not compiler:
            continue
        compiler_dir = Path(compiler).resolve().parent
        for dll_name in ('libgcc_s_seh-1.dll', 'libstdc++-6.dll', 'libwinpthread-1.dll'):
            dll = compiler_dir / dll_name
            if dll.is_file():
                for dest in (source_dir, executable_dir):
                    target = dest / dll_name
                    if not target.exists():
                        shutil.copy2(dll, target)


def prepare_game_root(run):
    assets = ROOT / 'assets/game'
    if psp_game_directory(assets) != assets:
        return assets
    # The guest opens disc0:/PSP_GAME/... even when the local dump starts
    # directly at USRDIR. Keep the extra directory outside the original dump.
    game = run / 'game-data'
    if game.is_symlink():
        raise RuntimeError(f'Refusing to write through a game-data symlink: {game}')
    link(assets, game / 'PSP_GAME')
    return game


def resolve_built_binary(build):
    base = build / 'bin/Release/VCSNative'
    if base.is_file():
        return base
    if sys.platform == 'win32':
        windows_exe = build / 'bin/Release/VCSNative.exe'
        if windows_exe.is_file():
            return windows_exe
    return base


def write_default_config(source_file, target_file):
    text = source_file.read_text()
    if source_file.name == 'VCSNative.sdl.ini' and not (ROOT / 'textures/hdtextures/textures.ini').is_file():
        text = text.replace('[Textures]\nEnabled=true', '[Textures]\nEnabled=false')
    target_file.write_text(text)


def main():
    build = Path(sys.argv[1]).expanduser().resolve() if len(sys.argv) > 1 else ROOT / 'build'
    source = resolve_built_binary(build)
    if not source.is_file():
        raise SystemExit(f'Build VCSNative first: {source}')
    if sys.platform == 'darwin':
        check_macos_binary(source)
    run = ROOT / 'run'
    game = prepare_game_root(run)
    data = ROOT / 'userdata'
    data.mkdir(exist_ok=True)
    (data / 'SAVEDATA').mkdir(exist_ok=True)
    for source_name, target_name in [('VCSNative.sdl.ini', 'VCSNative.ini'), ('ProperShaders.sdl.ini', 'ProperShaders.ini')]:
        target = data / target_name
        if not target.exists() and not target.is_symlink():
            write_default_config(ROOT / 'config' / source_name, target)
    if sys.platform == 'darwin':
        contents = run / 'VCSNative.app/Contents'
        executable_dir = contents / 'MacOS'
        contents.mkdir(parents=True, exist_ok=True)
        info = dict(CFBundleDevelopmentRegion='en', CFBundleDisplayName='VCSNative',
                    CFBundleExecutable='VCSNative', CFBundleIdentifier='local.vcsnative',
                    CFBundleName='VCSNative', CFBundlePackageType='APPL',
                    CFBundleShortVersionString='0.1', CFBundleVersion='1',
                    NSHighResolutionCapable=True)
        (contents / 'Info.plist').write_bytes(plistlib.dumps(info))
    else:
        executable_dir = run
    executable_dir.mkdir(parents=True, exist_ok=True)
    if source.suffix.lower() == '.exe':
        stage_windows_runtime_dependencies(source.parent, executable_dir)
    for name in ('VCSNative.ini', 'ProperShaders.ini', 'SAVEDATA'):
        link(data / name, executable_dir / name)
    catalog = prepare_world_catalog(game, run / 'native-world')
    link(catalog, executable_dir / 'NativeWorld')
    link(game, executable_dir / 'PSP_DATA')
    link(ROOT / 'assets/data/VCSProject2DFX_Lights.bin', executable_dir / 'VCSProject2DFX_Lights.bin')
    for name in ('PSP_DATA', 'NativeWorld', 'SAVEDATA', 'VCSNative.ini', 'ProperShaders.ini', 'VCSProject2DFX_Lights.bin'):
        link((executable_dir / name).resolve(), source.parent / name)
    # Publish only after every dependency is ready. Publishing the executable
    # first lets a concurrent launch silently miss NativeWorld during startup.
    binary_name = source.name
    temporary = executable_dir / f'{binary_name}.new'
    shutil.copy2(source, temporary)
    temporary.replace(executable_dir / binary_name)
    print(f'Ready: {executable_dir / binary_name}')


if __name__ == '__main__':
    main()
