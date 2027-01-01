#include "deck.hpp"
#include "tick.hpp"

#include <algorithm>
#include <fstream>
#include <iterator>
#include <limits>
#include <cstddef>
#include <stdexcept>
#include <system_error>
#include <utility>

#include <nlohmann/json.hpp>
#include <windows.h>

namespace rdwallpapers::core {
namespace {

using json = nlohmann::json;
constexpr int kDeckStateVersion = 1;

std::string path_to_utf8(const std::filesystem::path& path) {
    const auto encoded = path.u8string();
    return {reinterpret_cast<const char*>(encoded.data()), encoded.size()};
}

std::filesystem::path path_from_utf8(const std::string& value) {
    std::u8string encoded;
    encoded.reserve(value.size());
    for (const unsigned char ch : value) encoded.push_back(static_cast<char8_t>(ch));
    return std::filesystem::path(encoded);
}

std::string wide_to_utf8(const std::wstring& value) {
    if (value.empty()) return {};
    const int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(),
                                         static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (size <= 0) throw std::runtime_error("Cannot encode monitor ID as UTF-8");
    std::string result(static_cast<std::size_t>(size), '\0');
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()),
                            result.data(), size, nullptr, nullptr) != size) {
        throw std::runtime_error("Cannot encode monitor ID as UTF-8");
    }
    return result;
}

std::wstring utf8_to_wide(const std::string& value) {
    if (value.empty()) return {};
    const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
                                         static_cast<int>(value.size()), nullptr, 0);
    if (size <= 0) throw std::runtime_error("Cannot decode monitor ID from UTF-8");
    std::wstring result(static_cast<std::size_t>(size), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()),
                            result.data(), size) != size) {
        throw std::runtime_error("Cannot decode monitor ID from UTF-8");
    }
    return result;
}

const char* playback_name(PlaybackState state) {
    switch (state) {
    case PlaybackState::playing: return "playing";
    case PlaybackState::paused: return "paused";
    case PlaybackState::stopped: return "stopped";
    }
    throw std::runtime_error("Unknown playback state");
}

PlaybackState parse_playback_state(const std::string& value) {
    if (value == "playing") return PlaybackState::playing;
    if (value == "paused") return PlaybackState::paused;
    if (value == "stopped") return PlaybackState::stopped;
    throw std::runtime_error("Unsupported playback state");
}

} // namespace

std::vector<DeckItem> make_deck_items(std::vector<LibraryItem> images,
                                      const OverrideMap& overrides) {
    std::vector<DeckItem> items;
    items.reserve(images.size());
    for (auto& image : images) {
        DeckItem item;
        item.image = std::move(image);
        const auto found = overrides.find(override_key(item.image.path));
        if (found != overrides.end()) {
            item.fit_mode = found->second.fit_mode;
            item.border_preset = found->second.border_preset;
            item.allow_sub1440p_on_4k = found->second.allow_sub1440p_on_4k;
            item.force_panoramic = found->second.force_panoramic;
            item.span_both_screens = found->second.span_both_screens;
            item.excluded = found->second.excluded;
            item.offset_x = found->second.offset_x;
            item.offset_y = found->second.offset_y;
        }
        items.push_back(std::move(item));
    }
    return items;
}

ShuffledDeck::ShuffledDeck(std::uint32_t random_seed) : random_(random_seed) {}

ShuffledDeck::Key ShuffledDeck::key_for(const std::filesystem::path& path) {
    return override_key(path);
}

bool ShuffledDeck::panoramic(const DeckItem& item) {
    if (item.span_both_screens.has_value()) return *item.span_both_screens;
    return item.force_panoramic || item.fit_mode == "span" || (item.image.height != 0 &&
        static_cast<double>(item.image.width) / item.image.height >= 2.4);
}

bool ShuffledDeck::eligible(const DeckItem& item, const DisplayInfo& display) {
    if (item.excluded || panoramic(item)) return false;
    // Animations follow the same size rule as stills: they fill the screen and are cropped evenly.
    const std::uint32_t min_width = display.width > 0 ? std::min(display.width, 2560u) : 2560u;
    const std::uint32_t min_height = display.height > 0 ? std::min(display.height, 1440u) : 1440u;
    const bool small = item.image.width < min_width || item.image.height < min_height;
    return !small || display.primary || item.allow_sub1440p_on_4k;
}

std::optional<std::filesystem::path> ShuffledDeck::current_on(const std::wstring& display_id) const {
    const auto shown = current_.find(display_id);
    if (shown == current_.end()) return std::nullopt;
    const auto* item = in_library(shown->second);
    if (!item) return std::nullopt;
    return item->image.path;
}

const DeckItem* ShuffledDeck::in_library(const Key& key) const {
    for (const auto* items : {&items_, &left_out_}) {
        const auto found = items->find(key);
        if (found != items->end()) return &found->second;
    }
    return nullptr;
}

void ShuffledDeck::set_current(const std::wstring& display_id, const std::filesystem::path& path) {
    const auto key = key_for(path);
    if (in_library(key)) current_[display_id] = key;
}

std::vector<DeckAssignment> ShuffledDeck::preview(const DeckItem& item, const std::vector<DisplayInfo>& displays) {
    DeckItem candidate = item;
    candidate.excluded = false;
    std::vector<DeckAssignment> result;
    if (panoramic(candidate)) {
        std::vector<std::wstring> ids;
        for (const auto& display : displays) ids.push_back(display.id);
        if (!ids.empty()) result.push_back({candidate.image.path, ids, true});
        return result;
    }
    for (const auto& display : displays) {
        if (eligible(candidate, display)) result.push_back({candidate.image.path, {display.id}, false});
    }
    return result;
}

void ShuffledDeck::reconcile(std::vector<DeckItem> items) {
    ItemMap replacement;
    ItemMap left_out;
    for (auto& item : items) {
        const auto key = key_for(item.image.path);
        (item.excluded ? left_out : replacement)[key] = std::move(item);
    }

    std::erase_if(order_, [&](const Key& key) { return !replacement.contains(key); });
    for (auto it = shown_.begin(); it != shown_.end();) {
        if (!replacement.contains(*it)) it = shown_.erase(it);
        else ++it;
    }
    for (auto it = current_.begin(); it != current_.end();) {
        if (!replacement.contains(it->second) && !left_out.contains(it->second)) it = current_.erase(it);
        else ++it;
    }
    for (auto it = last_shown_.begin(); it != last_shown_.end();) {
        if (!replacement.contains(it->first)) it = last_shown_.erase(it);
        else ++it;
    }

    std::vector<Key> added;
    for (const auto& [key, item] : replacement) {
        (void)item;
        if (!items_.contains(key)) added.push_back(key);
    }
    if (!added.empty()) {
        const auto first_unshown = std::find_if(order_.begin(), order_.end(), [&](const Key& existing) {
            return !shown_.contains(existing);
        });
        const auto begin = static_cast<std::size_t>(std::distance(order_.begin(), first_unshown));
        const auto old_size = order_.size();
        order_.reserve(old_size + added.size());
        for (auto& key : added) order_.push_back(std::move(key));
        for (std::size_t i = old_size; i < order_.size(); ++i) {
            std::uniform_int_distribution<std::size_t> position(begin, i);
            std::swap(order_[i], order_[position(random_)]);
        }
    }
    items_ = std::move(replacement);
    left_out_ = std::move(left_out);
}

void ShuffledDeck::begin_cycle() {
    std::shuffle(order_.begin(), order_.end(), random_);
    shown_.clear();
    ++cycle_;

    KeySet on_screen;
    for (const auto& [display, key] : current_) {
        (void)display;
        on_screen.insert(key);
    }
    cycle_start_blocked_ = on_screen;
    cycle_started_ = false;
    const auto first_new = std::find_if(order_.begin(), order_.end(), [&](const Key& key) {
        return !on_screen.contains(key);
    });
    if (first_new != order_.end() && first_new != order_.begin()) {
        std::rotate(order_.begin(), first_new, order_.end());
    }
}

void ShuffledDeck::mark_shown(const Key& key, const std::vector<std::wstring>& display_ids) {
    shown_.insert(key);
    last_shown_[key] = ++tick_;
    for (const auto& display : display_ids) current_[display] = key;
}

const DeckItem* ShuffledDeck::find_unshown(const DisplayInfo& display, const KeySet& selected) const {
    for (const auto& key : order_) {
        if (shown_.contains(key) || selected.contains(key) || (!cycle_started_ && cycle_start_blocked_.contains(key))) continue;
        const auto found = items_.find(key);
        if (found != items_.end() && eligible(found->second, display)) return &found->second;
    }
    return nullptr;
}

const DeckItem* ShuffledDeck::least_recent_eligible(const DisplayInfo& display, const KeySet& selected,
                                                    bool allow_blocked) const {
    const DeckItem* best = nullptr;
    std::uint64_t best_tick = std::numeric_limits<std::uint64_t>::max();
    for (const auto& [key, item] : items_) {
        if (!eligible(item, display) || selected.contains(key) ||
            (!allow_blocked && !cycle_started_ && cycle_start_blocked_.contains(key))) continue;
        const auto it = last_shown_.find(key);
        const auto last = it == last_shown_.end() ? 0 : it->second;
        if (!best || last < best_tick) {
            best = &item;
            best_tick = last;
        }
    }
    return best;
}

std::vector<DeckAssignment> ShuffledDeck::next(const std::vector<DisplayInfo>& connected) {
    std::vector<DeckAssignment> assignments;
    if (items_.empty() || connected.empty()) return assignments;
    // Small pictures normally stay on the main screen. When the library has nothing large enough for another
    // screen, that screen takes them too, framed, instead of never changing.
    auto displays = connected;
    for (auto& display : displays) {
        if (std::none_of(items_.begin(), items_.end(),
                         [&](const auto& entry) { return eligible(entry.second, display); }))
            display.primary = true;
    }
    if (shown_.size() >= order_.size()) begin_cycle();

    for (const auto& key : order_) {
        if (shown_.contains(key)) continue;
        const auto found = items_.find(key);
        if (found == items_.end()) continue;
        if (!panoramic(found->second)) break;
        if (!cycle_started_ && cycle_start_blocked_.contains(key)) break;
        std::vector<std::wstring> display_ids;
        for (const auto& display : displays) display_ids.push_back(display.id);
        assignments.push_back({found->second.image.path, display_ids, true});
        mark_shown(key, display_ids);
        cycle_started_ = true;
        return assignments;
    }

    KeySet selected;
    for (const auto& display : displays) {
        auto* item = find_unshown(display, selected);
        if (!item) item = least_recent_eligible(display, selected);
        if (!item) item = least_recent_eligible(display, {});
        // Everything this display could show is already on screen: repeat rather than stall.
        if (!item) item = least_recent_eligible(display, selected, true);
        if (!item) item = least_recent_eligible(display, {}, true);
        if (!item) continue;
        const auto key = key_for(item->image.path);
        selected.insert(key);
        assignments.push_back({item->image.path, {display.id}, false});
        mark_shown(key, {display.id});
    }
    if (!assignments.empty()) {
        cycle_started_ = true;
    } else {
        // Fallback for panoramic-only libraries where the only panoramic(s) were blocked at cycle start.
        for (const auto& key : order_) {
            if (shown_.contains(key)) continue;
            const auto found = items_.find(key);
            if (found == items_.end() || !panoramic(found->second)) continue;
            std::vector<std::wstring> display_ids;
            for (const auto& display : displays) display_ids.push_back(display.id);
            assignments.push_back({found->second.image.path, display_ids, true});
            mark_shown(key, display_ids);
            cycle_started_ = true;
            return assignments;
        }
    }

    for (const auto& key : order_) {
        if (shown_.contains(key)) continue;
        const auto found = items_.find(key);
        // Panoramics span all displays, so eligible() rejects them; they wait for their own tick.
        if (found == items_.end() || panoramic(found->second)) continue;
        const auto eligible_somewhere = std::any_of(displays.begin(), displays.end(), [&](const DisplayInfo& display) {
            return eligible(found->second, display);
        });
        if (!eligible_somewhere) shown_.insert(key);
    }
    return assignments;
}

std::optional<std::string> ShuffledDeck::load_state(const std::filesystem::path& path,
                                                    DeckRuntimeState& runtime) {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        if (ec) return "Cannot inspect deck state: " + ec.message();
        return std::nullopt;
    }

    try {
        std::ifstream input(path, std::ios::binary);
        if (!input) throw std::runtime_error("Cannot open deck state");
        const auto data = json::parse(input);
        if (!data.is_object() || data.value("version", 0) != kDeckStateVersion ||
            !data.contains("cycle") || !data.contains("cycle_started") || !data.contains("order") ||
            !data.contains("shown") || !data.contains("last_shown") || !data.contains("current") ||
            !data.contains("next_change_utc") || !data.contains("state") ||
            !data.at("order").is_array() || !data.at("shown").is_array() ||
            !data.at("last_shown").is_object() || !data.at("current").is_object()) {
            throw std::runtime_error("Unsupported deck state format");
        }

        std::vector<Key> restored_order;
        KeySet restored_order_set;
        for (const auto& value : data.at("order")) {
            if (!value.is_string()) throw std::runtime_error("Deck order entries must be strings");
            const auto key = key_for(path_from_utf8(value.get<std::string>()));
            if (items_.contains(key) && restored_order_set.insert(key).second) restored_order.push_back(key);
        }
        std::vector<Key> newly_scanned;
        for (const auto& key : order_) {
            if (items_.contains(key) && restored_order_set.insert(key).second) newly_scanned.push_back(key);
        }

        KeySet restored_shown;
        for (const auto& value : data.at("shown")) {
            if (!value.is_string()) throw std::runtime_error("Shown entries must be strings");
            const auto key = key_for(path_from_utf8(value.get<std::string>()));
            if (restored_order_set.contains(key)) restored_shown.insert(key);
        }

        LastShownMap restored_last_shown;
        std::uint64_t restored_tick = 0;
        for (auto it = data.at("last_shown").begin(); it != data.at("last_shown").end(); ++it) {
            const auto key = key_for(path_from_utf8(it.key()));
            if (!items_.contains(key)) continue;
            const auto tick = it.value().get<std::uint64_t>();
            restored_last_shown[key] = tick;
            restored_tick = std::max(restored_tick, tick);
        }

        std::map<std::wstring, Key> restored_current;
        for (auto it = data.at("current").begin(); it != data.at("current").end(); ++it) {
            if (!it.value().is_string()) throw std::runtime_error("Current display entries must be paths");
            const auto key = key_for(path_from_utf8(it.value().get<std::string>()));
            if (in_library(key)) restored_current[utf8_to_wide(it.key())] = key;
        }

        DeckRuntimeState restored_runtime;
        if (!data.at("next_change_utc").is_null()) {
            if (!data.at("next_change_utc").is_string()) throw std::runtime_error("next_change_utc must be text or null");
            restored_runtime.next_change_utc = data.at("next_change_utc").get<std::string>();
        }
        restored_runtime.playback = parse_playback_state(data.at("state").get<std::string>());
        const auto restored_cycle = data.at("cycle").get<std::uint64_t>();
        const auto restored_cycle_started = data.at("cycle_started").get<bool>();

        if (!newly_scanned.empty()) {
            const auto first_unshown = std::find_if(restored_order.begin(), restored_order.end(), [&](const Key& key) {
                return !restored_shown.contains(key);
            });
            const std::size_t begin = static_cast<std::size_t>(first_unshown - restored_order.begin());
            const auto old_size = restored_order.size();
            restored_order.reserve(old_size + newly_scanned.size());
            for (auto& key : newly_scanned) restored_order.push_back(std::move(key));
            for (std::size_t i = old_size; i < restored_order.size(); ++i) {
                std::uniform_int_distribution<std::size_t> position(begin, i);
                std::swap(restored_order[i], restored_order[position(random_)]);
            }
        }

        order_ = std::move(restored_order);
        shown_ = std::move(restored_shown);
        last_shown_ = std::move(restored_last_shown);
        current_ = std::move(restored_current);
        cycle_ = restored_cycle;
        tick_ = restored_tick;
        cycle_started_ = restored_cycle_started;
        cycle_start_blocked_.clear();
        if (!cycle_started_) {
            for (const auto& [display, key] : current_) {
                (void)display;
                cycle_start_blocked_.insert(key);
            }
        }
        runtime = std::move(restored_runtime);
    } catch (const std::exception& error) {
        return error.what();
    }
    return std::nullopt;
}

std::optional<std::string> ShuffledDeck::save_state(const std::filesystem::path& path,
                                                    const DeckRuntimeState& runtime) const {
    try {
        json data = {
            {"version", kDeckStateVersion},
            {"cycle", cycle_},
            {"cycle_started", cycle_started_},
            {"order", json::array()},
            {"shown", json::array()},
            {"last_shown", json::object()},
            {"current", json::object()},
            {"next_change_utc", runtime.next_change_utc ? json(*runtime.next_change_utc) : json(nullptr)},
            {"state", playback_name(runtime.playback)}
        };
        for (const auto& key : order_) {
            const auto found = items_.find(key);
            if (found != items_.end()) data["order"].push_back(path_to_utf8(found->second.image.path));
        }
        for (const auto& key : shown_) {
            const auto found = items_.find(key);
            if (found != items_.end()) data["shown"].push_back(path_to_utf8(found->second.image.path));
        }
        for (const auto& [key, tick] : last_shown_) {
            const auto found = items_.find(key);
            if (found != items_.end()) data["last_shown"][path_to_utf8(found->second.image.path)] = tick;
        }
        for (const auto& [display, key] : current_) {
            if (const auto* item = in_library(key)) data["current"][wide_to_utf8(display)] = path_to_utf8(item->image.path);
        }

        if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path());
        return replace_file(path, data.dump(2) + "\n", /*durable=*/true);
    } catch (const std::exception& error) {
        return error.what();
    }
}

} // namespace rdwallpapers::core
