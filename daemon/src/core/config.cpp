#include "config.hpp"
#include "tick.hpp"

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <stdexcept>
#include <system_error>

#include <nlohmann/json.hpp>

namespace rdwallpapers::core {
namespace {

using json = nlohmann::json;

json defaults_json() {
    return {
        {"library_folders", json::array()},
        {"interval_seconds", 1800},
        {"auto_pause_on_game", true},
        {"game_process_blacklist", json::array()},
        {"bezel_offset_px", 0},
        {"default_border_preset", "picture_frame"},
        {"border_presets", {
            {"solid", {{"bg_color", "#1E1A2E"}}},
            {"sampled_edge", {{"darken_percent", 15}}},
            {"picture_frame", {{"style", "wood"}, {"mat_color", "#FFF6FA"}, {"bg_color", "#262038"}}},
            {"clean_matte", {{"border_color", "#FF7EB6"}, {"thickness_px", 2}, {"bg_color", "#1E1A2E"}}}
        }},
        {"start_with_windows", true}
    };
}

std::filesystem::path path_from_utf8(const std::string& value) {
    std::u8string encoded;
    encoded.reserve(value.size());
    for (const unsigned char ch : value) encoded.push_back(static_cast<char8_t>(ch));
    return std::filesystem::path(encoded);
}

std::string path_to_utf8(const std::filesystem::path& value) {
    const auto encoded = value.u8string();
    return {reinterpret_cast<const char*>(encoded.data()), encoded.size()};
}

Config parse_config(const json& source, std::optional<std::string>* note = nullptr) {
    if (!source.is_object()) throw std::runtime_error("config root must be an object");
    auto merged = defaults_json();
    for (auto it = source.begin(); it != source.end(); ++it) {
        if (it.key() == "border_presets") {
            if (!it.value().is_object()) throw std::runtime_error("border_presets must be an object");
            auto& presets = merged["border_presets"];
            for (auto pit = it.value().begin(); pit != it.value().end(); ++pit) {
                if (presets.contains(pit.key()) && presets[pit.key()].is_object() && pit.value().is_object()) {
                    for (auto fit = pit.value().begin(); fit != pit.value().end(); ++fit) {
                        presets[pit.key()][fit.key()] = fit.value();
                    }
                } else {
                    presets[pit.key()] = pit.value();
                }
            }
        } else {
            merged[it.key()] = it.value();
        }
    }

    Config out;
    if (!merged.at("library_folders").is_array()) {
        throw std::runtime_error("library_folders must be an array");
    }
    for (const auto& folder : merged.at("library_folders")) {
        if (!folder.is_string()) throw std::runtime_error("library_folders entries must be strings");
        out.library_folders.push_back(path_from_utf8(folder.get<std::string>()));
    }
    const auto interval = merged.at("interval_seconds").get<std::int64_t>();
    out.interval_seconds = static_cast<int>(
        std::clamp<std::int64_t>(interval, kMinIntervalSeconds, kMaxIntervalSeconds));
    if (note && out.interval_seconds != interval) {
        *note = "interval_seconds " + std::to_string(interval) + " is out of range; using " +
                std::to_string(out.interval_seconds);
    }
    out.auto_pause_on_game = merged.at("auto_pause_on_game").get<bool>();
    if (!merged.at("game_process_blacklist").is_array()) {
        throw std::runtime_error("game_process_blacklist must be an array");
    }
    for (const auto& process : merged.at("game_process_blacklist")) {
        if (!process.is_string()) throw std::runtime_error("game_process_blacklist entries must be strings");
        out.game_process_blacklist.push_back(process.get<std::string>());
    }
    out.bezel_offset_px = merged.at("bezel_offset_px").get<int>();
    out.default_border_preset = merged.at("default_border_preset").get<std::string>();
    if (!merged.at("border_presets").is_object()) {
        throw std::runtime_error("border_presets must be an object");
    }
    out.border_presets = merged.at("border_presets");
    out.start_with_windows = merged.at("start_with_windows").get<bool>();
    return out;
}

json serialize_config(const Config& config) {
    json folders = json::array();
    for (const auto& folder : config.library_folders) folders.push_back(path_to_utf8(folder));
    json blacklist = json::array();
    for (const auto& process : config.game_process_blacklist) blacklist.push_back(process);
    auto value = defaults_json();
    value["library_folders"] = std::move(folders);
    value["interval_seconds"] = config.interval_seconds;
    value["auto_pause_on_game"] = config.auto_pause_on_game;
    value["game_process_blacklist"] = std::move(blacklist);
    value["bezel_offset_px"] = config.bezel_offset_px;
    value["default_border_preset"] = config.default_border_preset;
    if (config.border_presets.is_object() && !config.border_presets.empty()) {
        value["border_presets"] = config.border_presets;
    }
    value["start_with_windows"] = config.start_with_windows;
    return value;
}

} // namespace

ConfigLoadResult load_config(const std::filesystem::path& path) {
    ConfigLoadResult result;
    result.config = parse_config(defaults_json());
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        if (ec) result.error = "Cannot inspect config file: " + ec.message();
        return result;
    }
    try {
        std::ifstream input(path, std::ios::binary);
        if (!input) throw std::runtime_error("Cannot open config file");
        const auto parsed = json::parse(input);
        result.config = parse_config(parsed, &result.note);
        result.loaded_from_file = true;
    } catch (const std::exception& error) {
        result.error = error.what();
        result.note.reset();
    }
    return result;
}

std::optional<std::string> save_config(const std::filesystem::path& path, const Config& config) {
    try {
        if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path());
        return replace_file(path, serialize_config(config).dump(2) + "\n", /*durable=*/true);
    } catch (const std::exception& error) {
        return error.what();
    }
}

} // namespace rdwallpapers::core
