@echo off
setlocal
call "%~dp0tools\msvc-env.cmd"
if errorlevel 1 exit /b %errorlevel%
call "%~dp0tools\qt-prefix.cmd"
if errorlevel 1 exit /b %errorlevel%
set "CLANGD_BUILD_DIR=%~dp0build-clangd-nmake"
cmake -S "%~dp0." -B "%CLANGD_BUILD_DIR%" -G "NMake Makefiles" -DCMAKE_PREFIX_PATH="%FS_DEDUP_QT_PREFIX%" -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
if errorlevel 1 exit /b %errorlevel%
if not exist "%CLANGD_BUILD_DIR%\compile_commands.json" (
	echo [clangd] "%CLANGD_BUILD_DIR%\compile_commands.json" was not generated.
	exit /b 1
)
powershell -NoProfile -ExecutionPolicy Bypass -Command "$content = Get-Content -Raw '%CLANGD_BUILD_DIR%/compile_commands.json'; $content = $content -replace '-external:I', '-I'; $content = $content -replace ' -external:W0', ''; $content = $content -replace '\\\\', '/'; $utf8NoBom = New-Object System.Text.UTF8Encoding($false); [System.IO.File]::WriteAllText('%~dp0compile_commands.json', $content, $utf8NoBom)"
if errorlevel 1 exit /b %errorlevel%
echo [clangd] compile_commands.json refreshed.
