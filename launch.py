#!/usr/bin/env python3
"""Launch the native game with this checkout's assets and persistent settings."""
import os
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parent


def resolve_binary():
    if sys.platform == 'darwin':
        return ROOT / 'run/VCSNative.app/Contents/MacOS/VCSNative'
    if sys.platform == 'win32':
        exe = ROOT / 'run/VCSNative.exe'
        if exe.is_file():
            return exe
    return ROOT / 'run/VCSNative'


def windows_game_running():
    probe = subprocess.run(
        ['tasklist', '/FI', 'IMAGENAME eq VCSNative.exe', '/NH'],
        capture_output=True, text=True)
    return 'VCSNative.exe' in probe.stdout


def main():
    binary = resolve_binary()
    if not binary.is_file():
        hint = 'python tools/import_game.py' if sys.platform == 'win32' else 'bash tools/build.sh'
        raise SystemExit(f'Build the game first: {hint}')
    # Let the host honor Game.DataDirectory or the prepared PSP_DATA next to
    # the executable. An explicit root still wins, including diagnostic runs.
    arguments = [str(binary)]
    if len(sys.argv) > 1:
        game = Path(sys.argv[1]).expanduser().resolve()
        if not (game / 'PSP_GAME/USRDIR').is_dir():
            raise SystemExit(f'Expected game assets PSP_GAME/USRDIR in {game}.')
        arguments.extend(['--game-root', str(game)])
    (ROOT / 'userdata').mkdir(exist_ok=True)
    if sys.platform == 'win32':
        import msvcrt
        lock_file = open(ROOT / 'userdata/.launch.lock', 'a+b')
        try:
            msvcrt.locking(lock_file.fileno(), msvcrt.LK_NBLCK, 1)
        except OSError:
            raise SystemExit('VCSNative is already running.')
        if windows_game_running():
            raise SystemExit('VCSNative is already running; refusing to start a second instance.')
        result = subprocess.run(arguments, cwd=ROOT / 'userdata')
        raise SystemExit(result.returncode)
    # Hold a lock across exec for launches from this checkout. Also catch an
    # already-running old build or an app opened directly from Finder.
    import fcntl
    lock = os.open(ROOT / 'userdata/.launch.lock', os.O_CREAT | os.O_RDWR, 0o600)
    try:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        raise SystemExit('VCSNative is already running.')
    active = subprocess.run(['pgrep', '-x', 'VCSNative'], capture_output=True, text=True)
    if active.returncode == 0:
        raise SystemExit('VCSNative is already running; refusing to start a second instance.')
    os.set_inheritable(lock, True)
    if sys.platform.startswith('linux'):
        # Match the 64 MiB host stack reserved by our macOS/Windows binaries.
        # Generated AOT call chains can exceed Linux's usual 8 MiB soft limit.
        import resource
        soft, hard = resource.getrlimit(resource.RLIMIT_STACK)
        desired = 64 * 1024 * 1024
        if hard != resource.RLIM_INFINITY:
            desired = min(desired, hard)
        if soft != resource.RLIM_INFINITY and soft < desired:
            resource.setrlimit(resource.RLIMIT_STACK, (desired, hard))
    os.chdir(ROOT / 'userdata')
    os.execv(str(binary), arguments)


if __name__ == '__main__':
    main()
