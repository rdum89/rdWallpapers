#pragma once

#include <filesystem>
#include <map>
#include <optional>
#include <string>

namespace rdwallpapers::core {

struct ItemOverride {
    std::optional<std::string> fit_mode;
    std::optional<std::string> border_preset;
    bool allow_sub1440p_on_4k = false;
    bool force_panoramic = false;
    std::optional<bool> span_both_screens;
    bool excluded = false;
    double offset_x = 0.0;  // normalized [-1.0, 1.0], 0 = centred
    double offset_y = 0.0;  // normalized [-1.0, 1.0], 0 = centred
};

struct CaseInsensitivePathLess {
    bool operator()(const std::wstring& left, const std::wstring& right) const noexcept;
};

using OverrideMap = std::map<std::wstring, ItemOverride, CaseInsensitivePathLess>;

struct OverridesLoadResult {
    OverrideMap overrides;
    bool loaded_from_file = false;
    std::optional<std::string> error;
};

// Keys retain their original spelling but compare without case, matching the accepted schema.
std::wstring override_key(const std::filesystem::path& path);

// Invalid files are reported and left untouched. Missing files return an empty map.
OverridesLoadResult load_overrides(const std::filesystem::path& path);

// Writes all overrides through a sibling temporary file, then replaces the target.
std::optional<std::string> save_overrides(const std::filesystem::path& path,
                                          const OverrideMap& overrides);

} // namespace rdwallpapers::core
