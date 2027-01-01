#pragma once

// Library thumbnails for the settings window. Source pictures are only read.

#include "layout.hpp"
#include "scanner.hpp"

#include <cstddef>
#include <filesystem>
#include <functional>
#include <stop_token>
#include <string>
#include <vector>

namespace rdwallpapers::core {

struct Canvas;

// "t<16 hex digits>.jpg", from the path (ignoring case), size and modified time, so a changed
// file gets a new thumbnail.
std::wstring thumbnail_name(const LibraryItem& item);

// The picture's shape with its long side at most `long_side` (never enlarged, at least 1 px).
Size thumbnail_size(Size image, std::uint32_t long_side = 640);

// The picture's main colour in OKLCH: `hue` in degrees, average `chroma` and `light`.
struct PictureColour {
    double hue = 0.0;
    double chroma = 0.0;
    double light = 0.0;
};
PictureColour main_colour(const Canvas& picture);

struct ThumbnailReport {
    std::size_t made = 0;
    std::size_t failed = 0;
    std::size_t deleted = 0;
};

// Makes missing thumbnails in `folder` on a few threads, deletes thumbnail files no item uses, and writes
// `folder\index.json`: {"version": 2, "total": n, "done": n, "items": {"<picture path>":
// {"file": "<name>", "hue": n, "chroma": n, "light": n}}}. While pictures are still being made the
// index is rewritten every second or so and `progress` is called after each write. A picture that
// cannot be decoded is left out of the index. Files that thumbnail_name did not make are untouched.
// A stop request ends the batch after the pictures in hand; the finished ones are kept.
ThumbnailReport update_thumbnails(const std::vector<LibraryItem>& items, const std::filesystem::path& folder,
                                  Colour background, std::stop_token stop = {},
                                  const std::function<void()>& progress = {});

}  // namespace rdwallpapers::core
