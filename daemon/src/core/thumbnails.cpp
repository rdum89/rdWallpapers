#include "thumbnails.hpp"

#include "compositor.hpp"
#include "media_foundation.hpp"
#include "overrides.hpp"
#include "tick.hpp"
#include "wic_util.hpp"

#include <windows.h>
#include <mfapi.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cwchar>
#include <cwctype>
#include <fstream>
#include <map>
#include <mutex>
#include <numbers>
#include <optional>
#include <set>
#include <sstream>
#include <system_error>
#include <thread>

namespace rdwallpapers::core {
namespace {

std::string utf8(const std::filesystem::path& path) {
    const auto encoded = path.u8string();
    return {reinterpret_cast<const char*>(encoded.data()), encoded.size()};
}

bool made_by_thumbnail_name(const std::wstring& name) {
    if (name.size() != 1 + 16 + 4 || name[0] != L't') return false;
    if (!name.ends_with(L".jpg") && !name.ends_with(L".png")) return false;  // .png in old versions
    return name.find_first_not_of(L"0123456789abcdef", 1) == 17;
}

bool is_video_file(const std::filesystem::path& path) {
    auto ext = path.extension().wstring();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](wchar_t ch) { return std::towlower(ch); });
    return ext == L".mp4" || ext == L".webm";
}

struct MfScope {
    HRESULT hr = start_media_foundation();
    ~MfScope() {
        if (SUCCEEDED(hr)) MFShutdown();
    }
};

double linear(std::uint32_t channel) {
    const double value = channel / 255.0;
    return value <= 0.04045 ? value / 12.92 : std::pow((value + 0.055) / 1.055, 2.4);
}

nlohmann::json index_entry(const std::wstring& name, const PictureColour& colour) {
    return {{"file", utf8(name)},
            {"hue", std::round(colour.hue * 10.0) / 10.0},
            {"chroma", std::round(colour.chroma * 1000.0) / 1000.0},
            {"light", std::round(colour.light * 1000.0) / 1000.0}};
}

// Entries of an earlier index by thumbnail file name, so finished pictures keep their colour.
std::map<std::string, nlohmann::json> read_entries(const std::filesystem::path& index_path) {
    std::map<std::string, nlohmann::json> entries;
    std::ifstream input(index_path, std::ios::binary);
    if (!input) return entries;
    const auto data = nlohmann::json::parse(input, nullptr, /*allow_exceptions=*/false);
    if (!data.is_object() || !data.contains("items") || !data.at("items").is_object()) return entries;
    for (const auto& [path, entry] : data.at("items").items()) {
        if (entry.is_object() && entry.contains("file") && entry.at("file").is_string())
            entries[entry.at("file").get<std::string>()] = entry;
    }
    return entries;
}

}  // namespace

std::wstring thumbnail_name(const LibraryItem& item) {
    std::uint64_t hash = 14695981039346656037ull;  // FNV-1a
    const auto mix = [&](std::uint64_t value, int bytes) {
        for (int i = 0; i < bytes; ++i) hash = (hash ^ ((value >> (8 * i)) & 0xFF)) * 1099511628211ull;
    };
    // Windows paths ignore case, so hash the invariant upper-case form.
    std::wstring key = override_key(item.path);
    if (!key.empty()) {
        const int needed = LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_UPPERCASE, key.c_str(),
                                         static_cast<int>(key.size()), nullptr, 0, nullptr, nullptr, 0);
        if (needed > 0) {
            std::wstring upper(static_cast<std::size_t>(needed), L'\0');
            if (LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_UPPERCASE, key.c_str(), static_cast<int>(key.size()),
                              upper.data(), needed, nullptr, nullptr, 0) == needed)
                key = std::move(upper);
        }
    }
    for (const wchar_t ch : key) mix(static_cast<std::uint16_t>(ch), 2);
    mix(static_cast<std::uint64_t>(item.size_bytes), 8);
    mix(static_cast<std::uint64_t>(item.modified_time.time_since_epoch().count()), 8);
    mix(640, 2);  // thumbnail size: a size change gives new names, so old thumbnails are remade
    wchar_t text[24]{};
    std::swprintf(text, 24, L"t%016llx.jpg", static_cast<unsigned long long>(hash));
    return text;
}

Size thumbnail_size(Size image, std::uint32_t long_side) {
    if (image.width == 0 || image.height == 0) return {1, 1};
    const std::uint32_t longest = std::max(image.width, image.height);
    if (longest <= long_side) return image;
    const auto scale = [&](std::uint32_t value) {
        const auto scaled = static_cast<std::uint32_t>((static_cast<std::uint64_t>(value) * long_side + longest / 2) / longest);
        return std::max<std::uint32_t>(scaled, 1);
    };
    return {scale(image.width), scale(image.height)};
}

PictureColour main_colour(const Canvas& picture) {
    PictureColour result;
    if (picture.width == 0 || picture.height == 0) return result;
    constexpr int bins = 36;
    std::array<double, bins> weight{};
    double chroma_sum = 0.0, light_sum = 0.0;
    std::size_t count = 0;
    const std::uint32_t step = std::max<std::uint32_t>(1, picture.width / 96);
    for (std::uint32_t y = 0; y < picture.height; y += step) {
        for (std::uint32_t x = 0; x < picture.width; x += step) {
            const std::uint32_t pixel = picture.pixels[static_cast<std::size_t>(y) * picture.width + x];
            const double r = linear((pixel >> 16) & 0xFF), g = linear((pixel >> 8) & 0xFF), b = linear(pixel & 0xFF);
            // sRGB to OKLab.
            const double l = std::cbrt(0.4122214708 * r + 0.5363325363 * g + 0.0514459929 * b);
            const double m = std::cbrt(0.2119034982 * r + 0.6806995451 * g + 0.1073969566 * b);
            const double s = std::cbrt(0.0883024619 * r + 0.2817188376 * g + 0.6299787005 * b);
            const double light = 0.2104542553 * l + 0.7936177850 * m - 0.0040720468 * s;
            const double a_axis = 1.9779984951 * l - 2.4285922050 * m + 0.4505937099 * s;
            const double b_axis = 0.0259040371 * l + 0.7827717662 * m - 0.8086757660 * s;
            const double chroma = std::hypot(a_axis, b_axis);
            double hue = std::atan2(b_axis, a_axis) * 180.0 / std::numbers::pi;
            if (hue < 0.0) hue += 360.0;
            weight[static_cast<std::size_t>(hue / 10.0) % bins] += chroma * chroma * (0.25 + light);
            chroma_sum += chroma;
            light_sum += light;
            ++count;
        }
    }
    // The strongest hue counting its neighbours, placed between them by their weight.
    int best = 0;
    double best_score = -1.0;
    for (int i = 0; i < bins; ++i) {
        const double score = weight[i] + 0.6 * (weight[(i + bins - 1) % bins] + weight[(i + 1) % bins]);
        if (score > best_score) {
            best_score = score;
            best = i;
        }
    }
    const double left = weight[(best + bins - 1) % bins], right = weight[(best + 1) % bins];
    const double total = left + weight[best] + right;
    const double shift = total > 0.0 ? 10.0 * (right - left) / total : 0.0;
    result.hue = std::fmod(best * 10.0 + 5.0 + shift + 360.0, 360.0);
    result.chroma = chroma_sum / static_cast<double>(count);
    result.light = light_sum / static_cast<double>(count);
    return result;
}

ThumbnailReport update_thumbnails(const std::vector<LibraryItem>& items, const std::filesystem::path& folder,
                                  Colour background, std::stop_token stop, const std::function<void()>& progress) {
    ThumbnailReport report;
    std::error_code ec;
    std::filesystem::create_directories(folder, ec);
    if (ec) {
        report.failed = items.size();
        return report;
    }

    std::set<std::wstring> existing_files;
    for (std::filesystem::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code file_ec;
        if (it->is_regular_file(file_ec) && !file_ec) existing_files.insert(it->path().filename().wstring());
    }
    ec.clear();

    const auto index_path = folder / "index.json";
    const auto known = read_entries(index_path);
    nlohmann::json entries = nlohmann::json::object();
    std::set<std::wstring> used;
    std::vector<const LibraryItem*> missing;
    for (const auto& item : items) {
        const auto name = thumbnail_name(item);
        used.insert(name);
        const auto entry = known.find(utf8(name));
        if (existing_files.contains(name) && entry != known.end()) entries[utf8(item.path)] = entry->second;
        else missing.push_back(&item);
    }

    // `lock` guards entries, report and running while the helpers work.
    std::mutex lock;
    std::condition_variable wake;
    std::atomic<std::size_t> next{0};
    std::size_t handled = items.size() - missing.size();
    std::size_t running = 0;

    const auto write_index = [&] {
        nlohmann::json index;
        {
            std::lock_guard guard(lock);
            index = {{"version", 2}, {"total", items.size()}, {"done", handled}, {"items", entries}};
        }
        const std::string serialized = index.dump(1) + "\n";
        if (std::ifstream existing(index_path, std::ios::binary); existing) {
            std::ostringstream buffer;
            buffer << existing.rdbuf();
            if (buffer.str() == serialized) return true;
        }
        return !replace_file(index_path, serialized);
    };

    const auto make_some = [&] {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        {
            const wic::ComScope com;  // held for the whole batch, so it is not restarted per picture
            std::optional<MfScope> mf;
            while (!stop.stop_requested()) {
                const std::size_t at = next.fetch_add(1);
                if (at >= missing.size()) break;
                const LibraryItem& item = *missing[at];
                nlohmann::json entry;
                std::string path;
                try {
                    path = utf8(item.path);  // throws for a name that is not valid Unicode
                    const auto name = thumbnail_name(item);
                    const auto size = thumbnail_size({item.width, item.height});
                    const bool video = is_video_file(item.path);
                    if (video && !mf) mf.emplace();
                    const auto result = video ? render_video_frame(item.path, size, background)
                                              : render_thumbnail(item.path, size, background);
                    if (!result.error && !save_jpeg(folder / name, result.canvas, 0.85f))
                        entry = index_entry(name, main_colour(result.canvas));
                } catch (const std::exception&) {
                    entry = nullptr;
                }
                std::lock_guard guard(lock);
                ++handled;
                if (entry.is_object()) {
                    ++report.made;
                    entries[path] = std::move(entry);
                } else {
                    ++report.failed;
                }
            }
        }
        {
            std::lock_guard guard(lock);
            --running;
        }
        wake.notify_one();
    };

    if (!missing.empty()) {
        // Leaves at least half the processor alone; each helper can hold one full-size picture.
        const std::size_t limit = std::clamp<std::size_t>(std::thread::hardware_concurrency() / 2, 1, 4);
        const std::size_t helpers = std::min(limit, missing.size());
        running = helpers;
        std::vector<std::jthread> threads;
        threads.reserve(helpers);
        for (std::size_t i = 0; i < helpers; ++i) threads.emplace_back(make_some);
        std::size_t written = 0;
        std::unique_lock guard(lock);
        while (!wake.wait_for(guard, std::chrono::milliseconds(1500), [&] { return running == 0; })) {
            if (handled == written) continue;
            written = handled;
            guard.unlock();
            if (write_index() && progress) progress();
            guard.lock();
        }
    }

    // An unfinished batch says nothing about which files are unused.
    if (!stop.stop_requested()) {
        for (const auto& name : existing_files) {
            if (made_by_thumbnail_name(name) && !used.contains(name)) {
                std::error_code ignored;
                if (std::filesystem::remove(folder / name, ignored)) ++report.deleted;
            }
        }
    }
    if (!write_index()) ++report.failed;
    return report;
}

}  // namespace rdwallpapers::core
