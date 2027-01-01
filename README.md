# rdWallpapers

rdWallpapers changes your Windows desktop wallpaper using your own pictures and videos, on one screen or several.

**[Download rdWallpapers](https://github.com/rdum89/rdWallpapers/releases/latest)**

## What it does

- Changes your wallpaper on a timer, from every minute to every week
- Gives each screen a picture that suits it, or spreads a wide picture across all of them
- Plays MP4, GIF, WebP and WebM files as moving wallpapers
- Shows you a picture on your screens before you use it
- Comes with a moving aquarium, in the spirit of the screensavers on 1990s magazine CD-ROMs
- Waits while a full-screen game is running

No account and no ads. Your pictures stay on your PC.

## Install

1. Open the [download page](https://github.com/rdum89/rdWallpapers/releases/latest). Under "Assets", click `rdWallpapers-1.0.0-win-x64.zip`.
2. Right-click the downloaded zip and choose **Extract All**.
3. Open the extracted folder and double-click `rdWallpapers-Setup-1.0.0.exe`.
4. If Windows says "Windows protected your PC", click **More info**, then **Run anyway**. This appears because the app isn't signed.
5. Click **Choose folder** and choose a folder of pictures.

You need 64-bit Windows 10 (version 1809 or later) or Windows 11. You don't need to be an administrator.

## Good to know

- To open rdWallpapers again, click its icon near the clock.
- Uninstalling puts your old wallpaper back. If you have deleted that picture, you get the standard Windows one.
- Some PCs need a free extension from the Microsoft Store for WebP or WebM files.
- Help with common problems is in `START HERE.txt`, inside the zip.

## How it works

Two programs, so little stays running:

| Program | Job |
|---|---|
| `rdwallpapers.exe` | A C++ program in the notification area. It draws and changes the wallpaper. |
| `rdwallpapers-ui.exe` | The settings window, made with Tauri. It runs only while it is open. |

Settings, thumbnails and the log are in the `data` folder next to the programs, in `%LOCALAPPDATA%\Programs\rdWallpapers`.

## Build it yourself

You need Visual Studio 2022 with C++ tools, [vcpkg](https://vcpkg.io), Node.js, Rust and Inno Setup 6.

```powershell
vcpkg install --triplet x64-windows
npm ci --prefix ui
.\installer\build.ps1
```

The setup file is written to `installer\Output`. See [CONTRIBUTING.md](CONTRIBUTING.md) for tests.

## Support

Enjoying the app? You can [support me on Ko-fi](https://ko-fi.com/rdum89). Totally optional!

## Licence

[MIT](LICENSE): free to use, change and share if you keep the copyright notice. The open-source parts it uses are listed in [THIRD-PARTY-NOTICES.txt](installer/THIRD-PARTY-NOTICES.txt).
