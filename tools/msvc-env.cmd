@echo off
rem Ensures an x64 MSVC developer environment is available for local build scripts.

where cl.exe >nul 2>nul
if not errorlevel 1 exit /b 0

if defined VSDEVCMD_BAT (
    if exist "%VSDEVCMD_BAT%" (
        call "%VSDEVCMD_BAT%" -arch=x64 -host_arch=x64
        goto :verify
    )
)

for %%E in (Community Professional Enterprise BuildTools) do (
    if exist "%ProgramFiles%\Microsoft Visual Studio\2022\%%E\Common7\Tools\VsDevCmd.bat" (
        call "%ProgramFiles%\Microsoft Visual Studio\2022\%%E\Common7\Tools\VsDevCmd.bat" -arch=x64 -host_arch=x64
        goto :verify
    )
)

for %%E in (Community Professional Enterprise BuildTools) do (
    if exist "%ProgramFiles(x86)%\Microsoft Visual Studio\2022\%%E\Common7\Tools\VsDevCmd.bat" (
        call "%ProgramFiles(x86)%\Microsoft Visual Studio\2022\%%E\Common7\Tools\VsDevCmd.bat" -arch=x64 -host_arch=x64
        goto :verify
    )
)

echo [build] MSVC developer environment not found.
echo [build] Set VSDEVCMD_BAT to your VsDevCmd.bat path, or run from a VS developer prompt.
exit /b 1

:verify
where cl.exe >nul 2>nul
if errorlevel 1 (
    echo [build] VsDevCmd.bat ran, but cl.exe is still unavailable.
    exit /b 1
)
exit /b 0
