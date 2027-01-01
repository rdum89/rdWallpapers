#pragma once

// Decisions made on each slideshow tick that need no Windows desktop access.

#include "config.hpp"
#include "deck.hpp"
#include "layout.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace rdwallpapers::core {

struct Rendering {
    bool framed = false;
    FitMode fit = FitMode::fill;  // used when not framed
    std::string preset;           // used when framed
};

// How a non-panoramic still is drawn on `screen`. A picture smaller than the display's threshold
// (`min(screen.width, 2560) x min(screen.height, 1440)`) is framed at 1:1 unless its override
// asks for a fit mode other than center.
Rendering choose_rendering(const DeckItem& item, Size screen, const Config& config);

// Stable file name prefix for one monitor's prepared pictures.
std::wstring cache_prefix(const std::wstring& monitor_id);

// "<prefix>_<20-digit stamp>.png", so names sort by age.
std::wstring cache_name(const std::wstring& prefix, std::uint64_t stamp, std::wstring_view ext = L".png");

// Deletes all but the `keep` newest files that cache_name made for this prefix.
// Nothing else in the folder is touched. Returns the number deleted.
std::size_t prune_cache(const std::filesystem::path& folder, const std::wstring& prefix, std::size_t keep);

// Replaces `target` with `content` through a temporary file. A reader (the settings window,
// antivirus) can hold the old file open for a moment, so this retries for about a second.
// Returns an error message, or nothing on success. `durable` also waits until the content is on the
// disk, so a power cut cannot leave an empty file; use it for files that cannot be made again.
std::optional<std::string> replace_file(const std::filesystem::path& target, const std::string& content,
                                        bool durable = false);

// Renames a damaged file to "<name>.damaged<extension>", replacing an older one, so that a fresh file can
// take its place without losing the old content. Returns false when the file could not be renamed.
bool set_aside(const std::filesystem::path& file);

// Slideshow deadlines are stored in deck_state.json as UTC "YYYY-MM-DDTHH:MM:SSZ".
using Deadline = std::chrono::sys_seconds;

std::string format_deadline(Deadline deadline);

// Empty when no deadline is stored. Throws std::runtime_error on any other text.
std::optional<Deadline> parse_deadline(const std::optional<std::string>& text);

// Only a playing slideshow has a deadline; it is a full interval from `now` (resume and missed
// ticks both start a fresh interval).
std::optional<Deadline> next_deadline(PlaybackState playback, Deadline now, int interval_seconds);

}  // namespace rdwallpapers::core
