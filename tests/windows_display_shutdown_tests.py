"""Exercise the Win32 window lifecycle without showing a window or loading a game."""
import os
import subprocess
import sys


def main(executable):
    startup = subprocess.STARTUPINFO()
    startup.dwFlags |= subprocess.STARTF_USESHOWWINDOW
    startup.wShowWindow = subprocess.SW_HIDE
    env = {key: value for key, value in os.environ.items() if not key.startswith("PSPRECOMP_")}
    for mode in ("timer", "close", "early-return"):
        subprocess.run([executable, "--window-shutdown", mode], startupinfo=startup,
                       creationflags=subprocess.CREATE_NO_WINDOW, env=env, check=True, timeout=10)


if __name__ == "__main__":
    main(sys.argv[1])
