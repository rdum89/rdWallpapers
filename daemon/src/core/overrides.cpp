#include "overrides.hpp"
#include "tick.hpp"

#include <algorithm>
#include <fstream>
#include <stdexcept>
#include <system_error>
#include <utility>

#include <nlohmann/json.hpp>
#include <windows.h>

namespace rdwallpapers::core {
namespace {

using json = nlohmann::json;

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

std::optional<std::string> optional_text(const json& value, const char* key) {
    if (!value.contains(key) || value.at(key).is_null()) return std::nullopt;
    if (!value.at(key).is_string()) throw std::runtime_error(std::string(key) + " must be text");
    return value.at(key).get<std::string>();
}

bool optional_bool(const json& value, const char* key) {
    if (!value.contains(key)) return false;
    if (!value.at(key).is_boolean()) throw std::runtime_error(std::string(key) + " must be true or false");
    return value.at(key).get<bool>();
}

std::optional<bool> optional_tristate(const json& value, const char* key) {
    if (!value.contains(key) || value.at(key).is_null()) return std::nullopt;
    if (!value.at(key).is_boolean()) throw std::runtime_error(std::string(key) + " must be true or false");
    return value.at(key).get<bool>();
}

double optional_offset(const json& value, const char* key) {
    if (!value.contains(key) || value.at(key).is_null()) return 0.0;
    if (!value.at(key).is_number()) throw std::runtime_error(std::string(key) + " must be a number");
    return std::clamp(value.at(key).get<double>(), -1.0, 1.0);
}

void validate_fit_mode(const std::optional<std::string>& fit_mode) {
    if (!fit_mode) return;
    if (*fit_mode != "fill" && *fit_mode != "fit" && *fit_mode != "stretch" &&
        *fit_mode != "tile" && *fit_mode != "center" && *fit_mode != "span") {
        throw std::runtime_error("fit_mode must be fill, fit, stretch, tile, center, or span");
    }
}

} // namespace

std::wstring override_key(const std::filesystem::path& path) {
    return path.lexically_normal().native();
}

bool CaseInsensitivePathLess::operator()(const std::wstring& left,
                                         const std::wstring& right) const noexcept {
    const auto comparison = CompareStringOrdinal(left.c_str(), -1, right.c_str(), -1, TRUE);
    if (comparison == CSTR_LESS_THAN) return true;
    if (comparison == CSTR_GREATER_THAN || comparison == CSTR_EQUAL) return false;
    return left < right;
}

OverridesLoadResult load_overrides(const std::filesystem::path& path) {
    OverridesLoadResult result;
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        if (ec) result.error = "Cannot inspect overrides file: " + ec.message();
        return result;
    }

    try {
        std::ifstream input(path, std::ios::binary);
        if (!input) throw std::runtime_error("Cannot open overrides file");
        const auto data = json::parse(input);
        if (!data.is_object()) throw std::runtime_error("overrides root must be an object");

        for (auto it = data.begin(); it != data.end(); ++it) {
            if (!it.value().is_object()) {
                throw std::runtime_error("override for " + it.key() + " must be an object");
            }
            ItemOverride item;
            item.fit_mode = optional_text(it.value(), "fit_mode");
            validate_fit_mode(item.fit_mode);
            item.border_preset = optional_text(it.value(), "border_preset");
            item.allow_sub1440p_on_4k = optional_bool(it.value(), "allow_sub1440p_on_4k");
            item.force_panoramic = optional_bool(it.value(), "force_panoramic");
            item.span_both_screens = optional_tristate(it.value(), "span_both_screens");
            item.excluded = optional_bool(it.value(), "excluded");
            item.offset_x = optional_offset(it.value(), "offset_x");
            item.offset_y = optional_offset(it.value(), "offset_y");
            result.overrides[override_key(path_from_utf8(it.key()))] = std::move(item);
        }
        result.loaded_from_file = true;
    } catch (const std::exception& error) {
        result.overrides.clear();
        result.error = error.what();
    }
    return result;
}

std::optional<std::string> save_overrides(const std::filesystem::path& path,
                                          const OverrideMap& overrides) {
    try {
        json data = json::object();
        for (const auto& [key, item] : overrides) {
            validate_fit_mode(item.fit_mode);
            if (key.empty()) throw std::runtime_error("override path must not be empty");
            json value = json::object();
            if (item.fit_mode) value["fit_mode"] = *item.fit_mode;
            if (item.border_preset) value["border_preset"] = *item.border_preset;
            value["allow_sub1440p_on_4k"] = item.allow_sub1440p_on_4k;
            value["force_panoramic"] = item.force_panoramic;
            if (item.span_both_screens) value["span_both_screens"] = *item.span_both_screens;
            value["excluded"] = item.excluded;
            if (item.offset_x != 0.0) value["offset_x"] = std::clamp(item.offset_x, -1.0, 1.0);
            if (item.offset_y != 0.0) value["offset_y"] = std::clamp(item.offset_y, -1.0, 1.0);
            data[path_to_utf8(std::filesystem::path(key))] = std::move(value);
        }

        if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path());
        return replace_file(path, data.dump(2) + "\n", /*durable=*/true);
    } catch (const std::exception& error) {
        return error.what();
    }
}

} // namespace rdwallpapers::core
