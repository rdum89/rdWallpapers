#pragma once

#include <filesystem>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <vector>

namespace rdwallpapers::core {

struct Config {
    std::vector<std::filesystem::path> library_folders;
    int interval_seconds = 1800;
    bool auto_pause_on_game = true;
    std::vector<std::string> game_process_blacklist;
    int bezel_offset_px = 0;
    std::string default_border_preset = "picture_frame";
    nlohmann::json border_presets;
    bool start_with_windows = true;
};

// The slideshow interval's limits.
inline constexpr int kMinIntervalSeconds = 60;
inline constexpr int kMaxIntervalSeconds = 7 * 24 * 60 * 60;

struct ConfigLoadResult {
    Config config;
    bool loaded_from_file = false;
    std::optional<std::string> error;
    std::optional<std::string> note;  // a value that was brought into range
};

// Invalid files are reported and left untouched. Missing files return defaults.
ConfigLoadResult load_config(const std::filesystem::path& path);

// Writes a complete configuration through a sibling temporary file, then replaces the target.
// Returns an error string on failure.
std::optional<std::string> save_config(const std::filesystem::path& path, const Config& config);

} // namespace rdwallpapers::core
