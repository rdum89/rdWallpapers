#pragma once

#include "overrides.hpp"
#include "scanner.hpp"

#include <cstdint>
#include <filesystem>
#include <map>
#include <random>
#include <set>
#include <string>
#include <optional>
#include <vector>

namespace rdwallpapers::core {

struct DeckItem {
    LibraryItem image;
    std::optional<std::string> fit_mode;
    std::optional<std::string> border_preset;
    bool excluded = false;
    bool force_panoramic = false;
    std::optional<bool> span_both_screens;
    bool allow_sub1440p_on_4k = false;
    double offset_x = 0.0;
    double offset_y = 0.0;
};

// Applies per-path overrides to scanned items using Windows case-insensitive path matching.
std::vector<DeckItem> make_deck_items(std::vector<LibraryItem> images,
                                      const OverrideMap& overrides);

struct DisplayInfo {
    std::wstring id;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    bool primary = false;
};

struct DeckAssignment {
    std::filesystem::path image;
    std::vector<std::wstring> display_ids;
    bool panoramic = false;
};

enum class PlaybackState { playing, paused, stopped };

struct DeckRuntimeState {
    PlaybackState playback = PlaybackState::playing;
    std::optional<std::string> next_change_utc;
};

class ShuffledDeck {
public:
    explicit ShuffledDeck(std::uint32_t random_seed);

    // Keeps existing unshown order, removes deleted items, and inserts new items randomly.
    void reconcile(std::vector<DeckItem> items);

    // Returns images to apply for this synchronized tick. Displays without an eligible item
    // receive no assignment and should keep their current wallpaper.
    std::vector<DeckAssignment> next(const std::vector<DisplayInfo>& displays);

    // Call after reconcile() so restored paths can be matched to the current library. A missing
    // file leaves the current in-memory state unchanged. Malformed state is reported and left
    // untouched so the caller can decide whether to start a fresh deck.
    std::optional<std::string> load_state(const std::filesystem::path& path, DeckRuntimeState& runtime);
    std::optional<std::string> save_state(const std::filesystem::path& path, const DeckRuntimeState& runtime) const;

    std::uint64_t cycle() const noexcept { return cycle_; }
    bool cycle_complete() const noexcept { return shown_.size() >= order_.size(); }
    void reshuffle() { begin_cycle(); }

    // The library picture this display last got, if it is still in the library. It can be one that is left out
    // of the slideshow and was chosen by hand.
    std::optional<std::filesystem::path> current_on(const std::wstring& display_id) const;

    // Records a manually applied wallpaper on one display without advancing the deck order.
    void set_current(const std::wstring& display_id, const std::filesystem::path& path);

    // Where a picture may be shown right now, ignoring its exclusion and the deck order:
    // a panoramic picture spans every display; another goes to each display it suits.
    static std::vector<DeckAssignment> preview(const DeckItem& item, const std::vector<DisplayInfo>& displays);

    // Whether a picture or moving wallpaper goes across all screens when there is more than one.
    static bool panoramic(const DeckItem& item);

private:
    using Key = std::wstring;
    using KeySet = std::set<Key, CaseInsensitivePathLess>;
    using ItemMap = std::map<Key, DeckItem, CaseInsensitivePathLess>;
    using LastShownMap = std::map<Key, std::uint64_t, CaseInsensitivePathLess>;

    static Key key_for(const std::filesystem::path& path);
    static bool eligible(const DeckItem& item, const DisplayInfo& display);
    void begin_cycle();
    void mark_shown(const Key& key, const std::vector<std::wstring>& display_ids);
    const DeckItem* find_unshown(const DisplayInfo& display, const KeySet& selected) const;
    const DeckItem* least_recent_eligible(const DisplayInfo& display, const KeySet& selected,
                                          bool allow_blocked = false) const;

    // A picture in the library, whether or not it is left out of the slideshow.
    const DeckItem* in_library(const Key& key) const;

    ItemMap items_;
    ItemMap left_out_;  // never dealt, but one can be on a display
    std::vector<Key> order_;
    KeySet shown_;
    std::map<std::wstring, Key> current_;
    LastShownMap last_shown_;
    KeySet cycle_start_blocked_;
    bool cycle_started_ = false;
    std::mt19937 random_;
    std::uint64_t cycle_ = 0;
    std::uint64_t tick_ = 0;
};

} // namespace rdwallpapers::core
