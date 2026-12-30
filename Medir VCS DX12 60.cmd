@echo off
setlocal EnableExtensions DisableDelayedExpansion
set "VCS_ROOT=%~dp0build-eu-game\bin\Release"
set "VCS_PRESET=%~dp0config\VCSNative-DX12-60.ini"
set "VCS_CAPTURE=%VCS_ROOT%\medicoes\dx12-%RANDOM%-%RANDOM%"
set "PSPRECOMP_CONFIG=%VCS_CAPTURE%\VCSNative-DX12-60.ini"
for %%F in ("%VCS_PRESET%" "%VCS_ROOT%\VCSNativeDX12-60.exe" "%VCS_ROOT%\PSP_DATA\PSP_GAME\USRDIR" "%VCS_ROOT%\Textures\textures.ini") do (
    if not exist "%%~F" (
        echo Nao encontrado: "%%~F"
        pause
        exit /b 1
    )
)
rem Create a fresh profile. Leave the settings saved by the pause menu alone.
powershell.exe -NoLogo -NoProfile -NonInteractive -Command ^
    "$ErrorActionPreference='Stop'; if (Get-Process VCSNative*,VCSLauncher* -ErrorAction SilentlyContinue) { throw 'Feche o jogo e o launcher antes de medir.' };" ^
    "$ini=[IO.File]::ReadAllText($env:VCS_PRESET).Replace('Directory=Textures','Directory=../../Textures');" ^
    "$ini=$ini.Replace('[Rendering]',('[Rendering]'+[Environment]::NewLine+'DX12WindowCopy=false'+[Environment]::NewLine+'FSR1=Off'));" ^
    "$null=New-Item -ItemType Directory -Path $env:VCS_CAPTURE; [IO.File]::WriteAllText($env:PSPRECOMP_CONFIG,$ini)"
if errorlevel 1 (
    pause
    exit /b 1
)
set "PSPRECOMP_WINDOW=1"
set "PSPRECOMP_GE_BACKEND=directx12"
set "PSPRECOMP_FRAME_CADENCE_DIAG=1"
set "PSPRECOMP_FRAME_TIME_DIAG=1"
set "PSPRECOMP_FRAME_CPU_DIAG=1"
set "PSPRECOMP_GUEST_CLOCK_DIAG=1"
set "PSPRECOMP_GPU_TIMING_DIAG=1"
set "PSPRECOMP_DISC_READ_DIAG=1"
set "PSPRECOMP_SLOW_DISC_READ_DIAG=1"
echo DX12 direto - 1920x1080 - 60 FPS - DLSS, FSR e geracao de quadros desligados
echo Pasta da medicao: "%VCS_CAPTURE%"
pushd "%VCS_ROOT%" || exit /b 1
rem Let cmd open the log files directly. PowerShell redirection can stall every frame.
"%VCS_ROOT%\VCSNativeDX12-60.exe" 1>"%VCS_CAPTURE%\stdout.log" 2>"%VCS_CAPTURE%\stderr.log"
set "VCS_EXIT=%ERRORLEVEL%"
popd
>"%VCS_CAPTURE%\exit.txt" echo %VCS_EXIT%
if "%VCS_EXIT%"=="4" exit /b 0
exit /b %VCS_EXIT%
