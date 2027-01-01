#pragma once

// Pure geometry and frame styling for static pictures. No Windows or file access.

#include <cstdint>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <vector>

namespace rdwallpapers::core {

struct Size {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};

// Where the (scaled) picture goes on a screen-sized canvas. x and y may be negative: the part
// outside the canvas is cropped.
struct Placement {
    int x = 0;
    int y = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};

// A monitor in Windows' virtual desktop coordinates.
struct ScreenRect {
    int x = 0;
    int y = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};

enum class FitMode { fill, fit, stretch, tile, center, span };

std::optional<FitMode> parse_fit_mode(const std::string& name);

// For span use place_panoramic. For tile, this is the first (top left) copy.
// offset_x / offset_y are normalized [-1, 1] (0 = centred).
Placement place_fit(FitMode mode, Size image, Size screen, double offset_x = 0.0, double offset_y = 0.0);

// 1:1 and positioned within screen minus frame margin, shrunk (never enlarged) until picture and frame fit.
Placement place_framed(Size image, Size screen, int margin, double offset_x = 0.0, double offset_y = 0.0);

// One placement per screen. When every screen shares the same top edge (a single row), screens are
// ordered left-to-right and normalized to equal height (preserving each screen's aspect ratio), with
// `bezel_gap` hidden pixels (scaled to the tallest screen's height) between adjacent screens.
// Otherwise (screens stacked or offset diagonally), falls back to the bounding-box layout: the
// picture fills the rectangle enclosing all screens, with `bezel_gap` hidden pixels between screens
// that are side by side.
std::vector<Placement> place_panoramic(Size image, const std::vector<ScreenRect>& screens, int bezel_gap);

// A part of a picture, in the picture's own pixels.
struct Crop {
    std::uint32_t x = 0;
    std::uint32_t y = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};

// The same layout as place_panoramic, as the part of the picture each screen shows.
std::vector<Crop> panoramic_crops(Size image, const std::vector<ScreenRect>& screens, int bezel_gap);

struct Colour {
    std::uint8_t red = 0;
    std::uint8_t green = 0;
    std::uint8_t blue = 0;
    bool operator==(const Colour&) const = default;
};

// Accepts "#RRGGBB".
std::optional<Colour> parse_colour(const std::string& text);

struct Band {
    int width = 0;
    Colour colour;
    bool bevel = false;
};

struct FrameStyle {
    std::vector<Band> bands;  // from the picture outwards
    Colour background;
    bool sample_edge = false;  // take the background from the picture's edge pixels
    int darken_percent = 0;

    int margin() const;
};

struct FrameStyleResult {
    FrameStyle style;
    std::optional<std::string> error;
};

// Builds one of the four presets from config.json's "border_presets".
FrameStyleResult make_frame_style(const std::string& preset, const nlohmann::json& border_presets);

}  // namespace rdwallpapers::core
