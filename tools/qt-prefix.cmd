@echo off
rem Resolves the Qt/MSVC install prefix used by CMake configure commands.

if defined FS_DEDUP_QT_PREFIX exit /b 0

if defined QT_MSVC_PREFIX (
    set "FS_DEDUP_QT_PREFIX=%QT_MSVC_PREFIX%"
    exit /b 0
)

if defined Qt6_DIR (
    for %%I in ("%Qt6_DIR%\..\..\..") do set "FS_DEDUP_QT_PREFIX=%%~fI"
    exit /b 0
)

if defined CMAKE_PREFIX_PATH (
    set "FS_DEDUP_QT_PREFIX=%CMAKE_PREFIX_PATH%"
    exit /b 0
)

if exist "C:\Qt\6.11.0\msvc2022_64\lib\cmake\Qt6\Qt6Config.cmake" (
    set "FS_DEDUP_QT_PREFIX=C:\Qt\6.11.0\msvc2022_64"
    exit /b 0
)

if exist "C:\Qt\6.10.0\msvc2022_64\lib\cmake\Qt6\Qt6Config.cmake" (
    set "FS_DEDUP_QT_PREFIX=C:\Qt\6.10.0\msvc2022_64"
    exit /b 0
)

echo [build] Qt 6 MSVC prefix not found.
echo [build] Set FS_DEDUP_QT_PREFIX, QT_MSVC_PREFIX, Qt6_DIR, or CMAKE_PREFIX_PATH.
exit /b 1
