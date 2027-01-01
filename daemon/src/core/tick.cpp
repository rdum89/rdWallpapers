#include "tick.hpp"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <fstream>
#include <cwchar>
#include <format>
#include <functional>
#include <sstream>
#include <stdexcept>
#include <system_error>
#include <vector>

namespace rdwallpapers::core {
namespace {

constexpr std::size_t kStampDigits = 20;

bool made_by_cache_name(const std::wstring& name, const std::wstring& prefix) {
    const std::size_t length = prefix.size() + 1 + kStampDigits + 4;
    if (name.size() != length || !name.starts_with(prefix + L"_")) return false;
    if (!name.ends_with(L".png") && !name.ends_with(L".bmp")) return false;
    return name.find_first_not_of(L"0123456789", prefix.size() + 1) == length - 4;
}

std::string utf8_name(const std::filesystem::path& path) {
    const auto u8 = path.filename().u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

}  // namespace

Rendering choose_rendering(const DeckItem& item, Size screen, const Config& config) {
    const auto fit = item.fit_mode ? parse_fit_mode(*item.fit_mode) : std::nullopt;
    const std::uint32_t min_width = screen.width > 0 ? std::min(screen.width, 2560u) : 2560u;
    const std::uint32_t min_height = screen.height > 0 ? std::min(screen.height, 1440u) : 1440u;
    const bool small = item.image.width < min_width || item.image.height < min_height;
    if ((small || item.border_preset.has_value() || (fit && *fit == FitMode::center)) && (!fit || *fit == FitMode::center)) {
        return {true, FitMode::center, item.border_preset.value_or(config.default_border_preset)};
    }
    return {false, fit.value_or(FitMode::fill), {}};
}

std::wstring cache_prefix(const std::wstring& monitor_id) {
    std::uint64_t hash = 14695981039346656037ull;  // FNV-1a, the same in every build
    for (const wchar_t ch : monitor_id) hash = (hash ^ static_cast<std::uint16_t>(ch)) * 1099511628211ull;
    wchar_t text[32]{};
    std::swprintf(text, 32, L"m%016llx", static_cast<unsigned long long>(hash));
    return text;
}

std::wstring cache_name(const std::wstring& prefix, std::uint64_t stamp, std::wstring_view ext) {
    std::wstring digits = std::to_wstring(stamp);
    digits.insert(0, kStampDigits - digits.size(), L'0');
    return prefix + L"_" + digits + std::wstring(ext);
}

std::size_t prune_cache(const std::filesystem::path& folder, const std::wstring& prefix, std::size_t keep) {
    std::vector<std::wstring> names;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
        const auto name = it->path().filename().wstring();
        if (made_by_cache_name(name, prefix)) names.push_back(name);
    }
    std::sort(names.begin(), names.end(), std::greater<>());
    std::size_t deleted = 0;
    for (std::size_t i = keep; i < names.size(); ++i) {
        if (std::filesystem::remove(folder / names[i], ec)) ++deleted;
    }
    return deleted;
}

std::optional<std::string> replace_file(const std::filesystem::path& target, const std::string& content,
                                        bool durable) {
    static std::atomic<std::uint64_t> temp_seq{0};
    const auto seq = temp_seq.fetch_add(1, std::memory_order_relaxed);
    auto temp = target;
    temp += L"." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(seq) + L".tmp";
    {
        std::ofstream output(temp, std::ios::binary | std::ios::trunc);
        if (!output) return "Cannot open " + utf8_name(temp) + " for writing";
        output << content;
        if (!output.flush()) {
            output.close();
            std::error_code ignored;
            std::filesystem::remove(temp, ignored);
            return "Cannot write " + utf8_name(temp);
        }
    }
    if (durable) {
        const HANDLE file = CreateFileW(temp.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        if (file != INVALID_HANDLE_VALUE) {
            FlushFileBuffers(file);
            CloseHandle(file);
        }
    }
    for (int attempt = 1;; ++attempt) {
        if (MoveFileExW(temp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            return std::nullopt;
        const DWORD code = GetLastError();
        if (attempt == 20 || (code != ERROR_ACCESS_DENIED && code != ERROR_SHARING_VIOLATION)) {
            std::error_code ignored;
            std::filesystem::remove(temp, ignored);
            return "Cannot replace " + utf8_name(target) + " (Windows error " + std::to_string(code) + ")";
        }
        Sleep(50);
    }
}

bool set_aside(const std::filesystem::path& file) {
    auto kept = file;
    kept.replace_extension(L".damaged" + file.extension().wstring());
    return MoveFileExW(file.c_str(), kept.c_str(), MOVEFILE_REPLACE_EXISTING) != FALSE;
}

std::string format_deadline(Deadline deadline) { return std::format("{:%FT%TZ}", deadline); }

std::optional<Deadline> parse_deadline(const std::optional<std::string>& text) {
    if (!text) return {};
    std::istringstream input(*text);
    Deadline result{};
    input >> std::chrono::parse("%FT%TZ", result);
    if (input.fail() || input.peek() != std::char_traits<char>::eof())
        throw std::runtime_error("Invalid UTC deadline in deck_state.json");
    return result;
}

std::optional<Deadline> next_deadline(PlaybackState playback, Deadline now, int interval_seconds) {
    if (playback != PlaybackState::playing) return {};
    return now + std::chrono::seconds{interval_seconds};
}

}  // namespace rdwallpapers::core
