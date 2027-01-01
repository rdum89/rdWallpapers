# Contributing

Bug reports and small fixes are welcome. For a larger change, please open an issue first.

## Layout

| Folder | Contents |
|---|---|
| `daemon/src/core` | Choosing, placing and drawing pictures. No window code, and covered by the unit tests. |
| `daemon/src/app` | The notification icon, the desktop and moving wallpapers. |
| `ui/src` | The settings window (TypeScript, no framework). |
| `ui/src-tauri` | The Tauri shell around it. |
| `installer` | The setup program. |

## Tests

```powershell
cmake -S daemon -B build\debug -G "Visual Studio 17 2022" -A x64 "-DCMAKE_PREFIX_PATH=$PWD\vcpkg_installed\x64-windows"
cmake --build build\debug --config Debug --target rdwallpapers_tests
ctest --test-dir build\debug -C Debug --output-on-failure
npm run build --prefix ui
```

## Rules

- The app never changes a picture file. The one exception is moving a file to the Recycle Bin when asked to.
- It writes only in its own `data` folder and in the Windows start-up setting.
- Please test with at least two screens if your change affects placement.
