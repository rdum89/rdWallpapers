#pragma once

// Thin wrapper over IDesktopWallpaper, plus the record used to put the old wallpaper back.
// The caller must have COM initialised. Functions throw std::runtime_error on failure.

#include "core/layout.hpp"

#include <filesystem>
#include <map>
#include <string>
#include <vector>

struct IDesktopWallpaper;

namespace rdwallpapers::app {

struct Monitor {
    std::wstring id;
    core::ScreenRect rect;
    std::wstring wallpaper;  // empty when none is set

    bool primary() const { return rect.x == 0 && rect.y == 0; }
};

struct Backup {
    int position = 0;
    std::map<std::wstring, std::wstring> wallpapers;  // monitor id -> picture path
};

class DesktopWallpaper {
public:
    DesktopWallpaper();
    ~DesktopWallpaper();
    DesktopWallpaper(const DesktopWallpaper&) = delete;
    DesktopWallpaper& operator=(const DesktopWallpaper&) = delete;

    std::vector<Monitor> monitors() const;  // attached monitors only
    core::Colour background() const;
    bool slideshow_active() const;
    Backup current() const;

    // Prepared pictures match their monitor's size, so "fill" shows them 1:1.
    void use_fill_position();
    void set(const std::wstring& monitor_id, const std::filesystem::path& picture);
    void restore(const Backup& backup);

private:
    IDesktopWallpaper* api_ = nullptr;
};

// False when Windows may overwrite or lose the picture once another one is set.
bool restorable(const std::wstring& wallpaper);

void save_backup(const std::filesystem::path& file, const Backup& backup);
Backup load_backup(const std::filesystem::path& file);

}  // namespace rdwallpapers::app
