# rdWallpapers

[![Support on Ko-fi](https://img.shields.io/badge/Support-Ko--fi-FF5E5B?style=flat-square&logo=ko-fi&logoColor=white)](https://ko-fi.com/rdworks)
[![Support on Buy Me a Coffee](https://img.shields.io/badge/Support-Buy%20Me%20a%20Coffee-FFDD00?style=flat-square&logo=buymeacoffee&logoColor=black)](https://buymeacoffee.com/rdworks)
[![Licence: MIT](https://img.shields.io/badge/Licence-MIT-blue?style=flat-square)](LICENSE)

Picture and video wallpapers for one screen or several.

Part of [rd | works](https://rd-works.github.io). No ads, no accounts, no tracking. Built with AI, tested by me.

![Setting one wide picture across two screens, then a moving wallpaper](assets/demo.gif)

## Download

Get `rdWallpapers-1.1.0-win-x64.zip` from the [Releases](https://github.com/rd-works/rdWallpapers/releases/latest) page. It works on 64-bit Windows 10 (version 1809 or later) and Windows 11, and doesn't need an administrator.

1. Right-click the zip and choose **Extract All**.
2. Open the extracted folder and double-click `rdWallpapers-Setup-1.1.0.exe`.

**If Windows shows a warning:** Windows may say "Windows protected your PC" the first time you open it. That's because I don't have a paid signing certificate, which tells Windows who made an app. Signing costs money, so tips on [Ko-fi](https://ko-fi.com/rdworks) or [Buy Me a Coffee](https://buymeacoffee.com/rdworks) can go towards it. Choose **More info**, then **Run anyway**. If Smart App Control is on, Windows may block it without offering that choice.

**To check your download is the real file first,** open PowerShell in its folder and run `Get-FileHash .\rdWallpapers-*.zip`. The result should match the `sha256` code next to the file on the [release page](https://github.com/rd-works/rdWallpapers/releases/latest).

## What it does

- **See it first:** Your screens are shown to scale at the top of the window. Click a picture to try it on them before you set it.
- **Made for more than one screen:** Set a picture on one screen, or spread one wide picture or moving wallpaper across all of them.
- **Moving wallpapers:** Plays MP4, WebM, GIF and WebP files behind your desktop icons.
- **Slideshow:** Changes your wallpaper as often as every minute or as rarely as every week, or never.
- **Small pictures look right:** They get a picture frame instead of being stretched.
- **Light on your PC:** Moving wallpapers stop when a window covers the screen, during full-screen games and in battery saver.
- **Private:** No account, no ads and no tracking. Your pictures stay on your PC.

![The rdWallpapers window, with one wide picture shown across two screens](assets/screenshot.png)

### Examples included

Six examples come with the app, so you can try it before you add your own pictures:

- Hokusai's *The Great Wave* in 1080p, 1440p and 4K, and one for two screens with his *Red Fuji* beside it.
- *Growing Pipes*, a moving wallpaper in the style of a 1990s screensaver. It was made for this app and fits one screen or two. `Growing Pipes.mp4` plays on any PC. `Growing Pipes 4K screens.webm` is sharp on two 4K screens, and needs a newer graphics card to play smoothly.

Both prints come from The Metropolitan Museum of Art ([The Great Wave](https://www.metmuseum.org/art/collection/search/45434), [Red Fuji](https://www.metmuseum.org/art/collection/search/57007)), which marks them as public domain.

### Compared with Windows

Windows has picture slideshows. rdWallpapers adds moving wallpapers, lets you preview a picture on your screens first, and can spread one moving wallpaper across all of them.

**Light on your PC:** moving wallpapers stop when a window covers the screen, during full-screen games and in battery saver.

## Using it

1. Click **Choose folder** and choose a folder of pictures.
2. Click a picture to see it on your screens.
3. Click **Set on screen 1**, **Set on screen 2** or **Set across both**.

Right-click the icon near the clock for **Open rdWallpapers**, **Next picture** and **Exit**.

## Good to know

Some PCs need a free extension from the Microsoft Store for WebP or WebM files. `START HERE.txt`, inside the zip, covers other common problems.

### Uninstall

Uninstalling puts your old wallpaper back. If you have deleted that picture, you get the standard Windows one.

## Support

rdWallpapers is free. If it's been useful, you can support it on [Ko-fi](https://ko-fi.com/rdworks) or [Buy Me a Coffee](https://buymeacoffee.com/rdworks). It's completely optional.

## Technical details

### How it works

Two programs, so little stays running:

| Program | Job |
|---|---|
| `rdwallpapers.exe` | A C++ program in the notification area. It draws and changes the wallpaper. |
| `rdwallpapers-ui.exe` | The settings window, made with Tauri. It runs only while it is open. |

Settings, thumbnails and the log are in the `data` folder next to the programs, in `%LOCALAPPDATA%\Programs\rdWallpapers`.

### Build from source

You need Visual Studio 2022 with C++ tools, [vcpkg](https://vcpkg.io), Node.js, Rust and Inno Setup 6.

```powershell
vcpkg install --triplet x64-windows
npm ci --prefix ui
.\installer\build.ps1
```

The setup file is written to `installer\Output`. See [CONTRIBUTING.md](CONTRIBUTING.md) for tests.

### Licence and credits

Licensed under the [MIT License](LICENSE). The licences of the open-source parts are listed in [THIRD-PARTY-NOTICES.txt](installer/THIRD-PARTY-NOTICES.txt).
