@echo off
setlocal
set "VCS_ROOT=%~dp0build-eu-game\bin\Release"
set "PSPRECOMP_CONFIG=%VCS_ROOT%\VCSNative-DX12-60.ini"
set "PSPRECOMP_GE_BACKEND=directx12"
for %%F in (VCSNativeDX12-60.exe PSP_DATA\PSP_GAME\USRDIR Textures\textures.ini) do (
    if not exist "%VCS_ROOT%\%%F" (
        echo Nao encontrado: "%VCS_ROOT%\%%F"
        pause
        exit /b 1
    )
)
if not exist "%PSPRECOMP_CONFIG%" (
    copy /-Y "%~dp0config\VCSNative-DX12-60.ini" "%PSPRECOMP_CONFIG%" >nul || exit /b 1
)
start "Vice City Stories DX12 60" /D "%VCS_ROOT%" "%VCS_ROOT%\VCSNativeDX12-60.exe"
