# FS Dedup Cleaner

A Windows desktop app that finds exact copies of photos and videos and moves the
ones you pick to the Recycle Bin.

Scan results are kept in a local SQLite file, so scanning the same folders again is
faster. You go through the duplicate groups with thumbnails and filters. Every file
you mark is checked again right before it is moved.

## What you need

- Windows 11 x64
- Visual Studio 2022 with the v143 x64 tools, the Windows SDK and the C++ redistributables
- CMake 3.25+
- Qt 6.8+ for MSVC x64 (tested with 6.11.0) with Core, Gui, Qml, Quick, QuickControls2
  and its FluentWinUI3 style, Sql, Concurrent, Multimedia, Widgets and Test. The build
  also calls `windeployqt` and `qmllint`.

## Build

Point `FS_DEDUP_QT_PREFIX` at your Qt folder:

```powershell
$env:FS_DEDUP_QT_PREFIX = 'C:\Qt\6.11.0\msvc2022_64'
cmake --preset windows-x64-release
cmake --build --preset windows-x64-release --parallel
```

The app ends up in `build/windows-x64-release/Release/fs_dedup_cleaner.exe`. It needs
the helper executables and Qt plugins next to it, so if you move it, move the whole
folder.

For a Debug build use the `windows-x64-debug` preset.

## Tests

```powershell
ctest --preset windows-x64-release --output-on-failure
```

A few tests need a second drive and are skipped unless `FSDC_TEST_SECOND_VOLUME_ROOT`
points to a folder there. Use an empty folder made for this.

To try the app without touching your own settings and cache, start it with
`--isolated-test-profile=<name>`.

## Package

```powershell
cpack --preset windows-x64-release
```

This puts a portable ZIP and its SHA-256 file in `out/packages`. The ZIP includes the
MSVC, Windows SDK and Qt runtime files. It is not signed.

## License

MIT, see [LICENSE](LICENSE). Qt and the libraries it ships with have their own
licenses, and those still apply when you distribute a build.
