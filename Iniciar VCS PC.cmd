@echo off
setlocal
set "VCS_ROOT=%~dp0build-eu-game\bin\Release"
for %%F in (VCSLauncher.exe VCSNative.exe libstdc++-6.dll libgcc_s_seh-1.dll libwinpthread-1.dll) do (
    if not exist "%VCS_ROOT%\%%F" (
        echo %%F nao encontrado em:
        echo "%VCS_ROOT%"
        pause
        exit /b 1
    )
)
start "Vice City Stories PC" /D "%VCS_ROOT%" "%VCS_ROOT%\VCSLauncher.exe"
