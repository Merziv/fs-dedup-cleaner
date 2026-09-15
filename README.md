# FS Dedup Cleaner

Windows x64 desktop app for finding exact photo and video duplicates. It keeps
an incremental SQLite index so rescans stay fast, lets you review groups with
thumbnails and filters, and re-verifies selected files before moving them to the
Recycle Bin.

## Requirements

- Windows 11 x64
- Visual Studio 2022 (MSVC v143 x64 tools, Windows SDK, and C++ redistributables)
- CMake 3.25 or newer
- Qt 6.8 or newer MSVC x64 (tested with 6.11.0): Core, Gui, Qml, Quick,
  QuickControls2 (with the FluentWinUI3 style), Sql, Concurrent, Multimedia,
  Widgets, and Test, plus `windeployqt` and `qmllint`

## Build

Set the Qt installation prefix, then configure and build:

```powershell
$env:FS_DEDUP_QT_PREFIX = 'C:\Qt\6.11.0\msvc2022_64'
cmake --preset windows-x64-release
cmake --build --preset windows-x64-release --parallel
```

Run `build/windows-x64-release/Release/fs_dedup_cleaner.exe`. The build deploys
the required runtime files alongside it; keep the helper executables and Qt
plugins in the same directory.

Use the `windows-x64-debug` preset for a Debug build. Tests are enabled by default:

```powershell
ctest --preset windows-x64-release --output-on-failure
```

Optional cross-volume tests use `FSDC_TEST_SECOND_VOLUME_ROOT`; leave it unset
unless you have a dedicated test directory on another volume. For manual testing,
`--isolated-test-profile=<name>` keeps settings and cache state separate from your
normal profile.

## Package

```powershell
cpack --preset windows-x64-release
```

The unsigned portable ZIP and SHA-256 checksum are written to `out/packages`,
bundling the installed MSVC, Windows SDK, and Qt runtime files.

## License

MIT. See [LICENSE](LICENSE). Qt and its runtime dependencies retain their own
licenses; the application license does not replace their distribution requirements.
