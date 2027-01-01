#include "wallpaper.hpp"
#include "log.hpp"
#include "../core/tick.hpp"

#include <algorithm>
#include <cwctype>
#include <fstream>
#include <stdexcept>

#include <nlohmann/json.hpp>
#include <windows.h>
#include <objbase.h>
#include <shobjidl.h>

namespace rdwallpapers::app {
namespace {

using json = nlohmann::json;

void check(HRESULT result, const char* action) {
    if (FAILED(result)) {
        throw std::runtime_error(std::string(action) + " failed (HRESULT " +
                                 std::to_string(static_cast<unsigned long>(result)) + ")");
    }
}

std::wstring take(LPWSTR text) {
    const std::wstring result = text ? text : L"";
    CoTaskMemFree(text);
    return result;
}

std::string to_utf8(const std::wstring& value) {
    const auto encoded = std::filesystem::path(value).u8string();
    return {reinterpret_cast<const char*>(encoded.data()), encoded.size()};
}

std::wstring from_utf8(const std::string& value) {
    return std::filesystem::path(std::u8string(value.begin(), value.end())).wstring();
}

// The picture Windows itself comes with, or nothing if it is not there.
std::wstring windows_picture() {
    wchar_t folder[MAX_PATH]{};
    const UINT length = GetWindowsDirectoryW(folder, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) return {};
    const auto picture = std::filesystem::path(folder) / L"Web" / L"Wallpaper" / L"Windows" / L"img0.jpg";
    std::error_code ec;
    return std::filesystem::is_regular_file(picture, ec) ? picture.wstring() : std::wstring{};
}

}  // namespace

DesktopWallpaper::DesktopWallpaper() {
    check(CoCreateInstance(CLSID_DesktopWallpaper, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&api_)),
          "Opening the desktop wallpaper service");
}

DesktopWallpaper::~DesktopWallpaper() {
    if (api_) api_->Release();
}

std::vector<Monitor> DesktopWallpaper::monitors() const {
    UINT count = 0;
    check(api_->GetMonitorDevicePathCount(&count), "Counting monitors");
    std::vector<Monitor> result;
    for (UINT i = 0; i < count; ++i) {
        LPWSTR raw_id = nullptr;
        check(api_->GetMonitorDevicePathAt(i, &raw_id), "Reading a monitor ID");
        Monitor monitor;
        monitor.id = take(raw_id);
        RECT rect{};
        // The list can include monitors that are no longer attached; those have no rectangle.
        if (monitor.id.empty() || api_->GetMonitorRECT(monitor.id.c_str(), &rect) != S_OK) continue;
        if (rect.right <= rect.left || rect.bottom <= rect.top) continue;
        monitor.rect = {rect.left, rect.top, static_cast<std::uint32_t>(rect.right - rect.left),
                        static_cast<std::uint32_t>(rect.bottom - rect.top)};
        LPWSTR raw_wallpaper = nullptr;
        check(api_->GetWallpaper(monitor.id.c_str(), &raw_wallpaper), "Reading the current wallpaper");
        monitor.wallpaper = take(raw_wallpaper);
        result.push_back(std::move(monitor));
    }
    return result;
}

core::Colour DesktopWallpaper::background() const {
    COLORREF colour = 0;
    check(api_->GetBackgroundColor(&colour), "Reading the background colour");
    return {GetRValue(colour), GetGValue(colour), GetBValue(colour)};
}

bool DesktopWallpaper::slideshow_active() const {
    DESKTOP_SLIDESHOW_STATE state{};
    check(api_->GetStatus(&state), "Reading the slideshow state");
    return (state & DSS_SLIDESHOW) != 0;
}

Backup DesktopWallpaper::current() const {
    Backup backup;
    DESKTOP_WALLPAPER_POSITION position{};
    check(api_->GetPosition(&position), "Reading the fit setting");
    backup.position = static_cast<int>(position);
    for (const auto& monitor : monitors()) backup.wallpapers[monitor.id] = monitor.wallpaper;
    return backup;
}

void DesktopWallpaper::use_fill_position() {
    check(api_->SetPosition(DWPOS_FILL), "Setting the fit mode");
}

void DesktopWallpaper::set(const std::wstring& monitor_id, const std::filesystem::path& picture) {
    check(api_->SetWallpaper(monitor_id.c_str(), std::filesystem::absolute(picture).c_str()),
          "Setting the wallpaper");
}

void DesktopWallpaper::restore(const Backup& backup) {
    std::string first_error;
    for (const auto& monitor : monitors()) {
        const auto found = backup.wallpapers.find(monitor.id);
        // Empty means a plain colour. A picture that has been deleted since, or a screen that was added
        // later, has nothing to go back to, so it gets the picture Windows comes with.
        std::wstring picture = found == backup.wallpapers.end() ? windows_picture() : found->second;
        std::error_code ec;
        if (!picture.empty() && !std::filesystem::is_regular_file(picture, ec)) {
            log::info("The previous wallpaper no longer exists; using the one Windows comes with");
            picture = windows_picture();
        }
        try {
            if (picture.empty()) {
                check(api_->SetWallpaper(monitor.id.c_str(), L""), "Restoring solid-colour desktop");
            } else {
                set(monitor.id, picture);
            }
        } catch (const std::exception& e) {
            log::warn(std::string("Failed to restore wallpaper on one monitor: ") + e.what());
            if (first_error.empty()) first_error = e.what();
        }
    }
    try {
        check(api_->SetPosition(static_cast<DESKTOP_WALLPAPER_POSITION>(backup.position)),
              "Restoring the fit setting");
    } catch (const std::exception& e) {
        log::warn(std::string("Failed to restore wallpaper fit position: ") + e.what());
        if (first_error.empty()) first_error = e.what();
    }
    if (!first_error.empty()) throw std::runtime_error(first_error);
}

bool restorable(const std::wstring& wallpaper) {
    std::wstring lower = wallpaper;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](wchar_t ch) { return std::towlower(ch); });
    std::error_code ec;
    return !lower.empty() && lower.find(L"\\appdata\\") == std::wstring::npos &&
           std::filesystem::is_regular_file(wallpaper, ec);
}

void save_backup(const std::filesystem::path& file, const Backup& backup) {
    json data = {{"position", backup.position}, {"wallpapers", json::object()}};
    for (const auto& [id, wallpaper] : backup.wallpapers) data["wallpapers"][to_utf8(id)] = to_utf8(wallpaper);
    if (file.has_parent_path()) std::filesystem::create_directories(file.parent_path());
    if (const auto error = core::replace_file(file, data.dump(2) + "\n", /*durable=*/true)) {
        throw std::runtime_error("Cannot save the wallpaper backup: " + *error);
    }
}

Backup load_backup(const std::filesystem::path& file) {
    std::ifstream input(file, std::ios::binary);
    if (!input) throw std::runtime_error("There is no wallpaper backup to restore");
    const auto data = json::parse(input);
    Backup backup;
    backup.position = data.at("position").get<int>();
    for (const auto& [id, wallpaper] : data.at("wallpapers").items()) {
        backup.wallpapers[from_utf8(id)] = from_utf8(wallpaper.get<std::string>());
    }
    return backup;
}

}  // namespace rdwallpapers::app
