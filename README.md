# rdWallpapers

[![Support on Ko-fi](https://img.shields.io/badge/Ko--fi-Support%20on%20Ko--fi-FF5E5B?logo=ko-fi&logoColor=white)](https://ko-fi.com/rdum89)
[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)

Lightweight Windows wallpaper app that gives every screen a picture or moving wallpaper that suits it, and stays out of the way.

![Setting one wide picture across two screens, then a moving wallpaper](assets/demo.gif)

![The rdWallpapers window, with one wide picture shown across two screens](assets/screenshot.png)

## Download

Get `rdWallpapers-1.1.0-win-x64.zip` from the [Releases](https://github.com/rdum89/rdWallpapers/releases/latest) page. It works on 64-bit Windows 10 (version 1809 or later) and Windows 11, and doesn't need an administrator.

1. Right-click the zip and choose **Extract All**.
2. Open the extracted folder and double-click `rdWallpapers-Setup-1.1.0.exe`.
3. If Windows says "Windows protected your PC", click **More info**, then **Run anyway**. This appears because the app isn't signed.

## Features

- **See it first:** Your screens are shown to scale at the top of the window. Click a picture to try it on them before you set it.
- **Made for more than one screen:** Set a picture on one screen, or spread one wide picture or moving wallpaper across all of them.
- **Moving wallpapers:** Plays MP4, WebM, GIF and WebP files behind your desktop icons.
- **Slideshow:** Changes your wallpaper as often as every minute or as rarely as every week, or never.
- **Small pictures look right:** They get a picture frame instead of being stretched.
- **Light on your PC:** Moving wallpapers stop when a window covers the screen, during full-screen games and in battery saver.
- **Private:** No account, no ads and no tracking. Your pictures stay on your PC.

## Compared with Windows

Windows has picture slideshows. rdWallpapers adds moving wallpapers, lets you preview a picture on your screens first, and can spread one moving wallpaper across all of them. Lively Wallpaper is a good free alternative that can also use web pages as wallpaper.

**Light on your PC:** moving wallpapers stop when a window covers the screen, during full-screen games and in battery saver.

## Examples included

Six examples come with the app, so you can try it before you add your own pictures:

- Hokusai's *The Great Wave* in 1080p, 1440p and 4K, and one for two screens with his *Red Fuji* beside it.
- *Growing Pipes*, a moving wallpaper in the style of a 1990s screensaver. It was made for this app and fits one screen or two. `Growing Pipes.mp4` plays on any PC. `Growing Pipes 4K screens.webm` is sharp on two 4K screens, and needs a newer graphics card to play smoothly.

Both prints come from The Metropolitan Museum of Art ([The Great Wave](https://www.metmuseum.org/art/collection/search/45434), [Red Fuji](https://www.metmuseum.org/art/collection/search/57007)), which marks them as public domain.

## Usage

1. Click **Choose folder** and choose a folder of pictures.
2. Click a picture to see it on your screens.
3. Click **Set on screen 1**, **Set on screen 2** or **Set across both**.

Right-click the icon near the clock for **Open rdWallpapers**, **Next picture** and **Exit**.

Uninstalling puts your old wallpaper back. If you have deleted that picture, you get the standard Windows one. Some PCs need a free extension from the Microsoft Store for WebP or WebM files. `START HERE.txt`, inside the zip, covers other common problems.

## How it works

Two programs, so little stays running:

| Program | Job |
|---|---|
| `rdwallpapers.exe` | A C++ program in the notification area. It draws and changes the wallpaper. |
| `rdwallpapers-ui.exe` | The settings window, made with Tauri. It runs only while it is open. |

Settings, thumbnails and the log are in the `data` folder next to the programs, in `%LOCALAPPDATA%\Programs\rdWallpapers`.

## Build & Test

You need Visual Studio 2022 with C++ tools, [vcpkg](https://vcpkg.io), Node.js, Rust and Inno Setup 6.

```powershell
vcpkg install --triplet x64-windows
npm ci --prefix ui
.\installer\build.ps1
```

The setup file is written to `installer\Output`. See [CONTRIBUTING.md](CONTRIBUTING.md) for tests.

## Third-Party Notices

The licences of the open-source parts are listed in [THIRD-PARTY-NOTICES.txt](installer/THIRD-PARTY-NOTICES.txt).

## Support

rdWallpapers is free and open-source: no paywalls, no catch. If you enjoy it, you can leave a tip on Ko-fi. Totally optional; even a ⭐ on the repo helps!

[![Support on Ko-fi](https://img.shields.io/badge/Ko--fi-Buy%20me%20a%20coffee-FF5E5B?logo=ko-fi&logoColor=white)](https://ko-fi.com/rdum89)
