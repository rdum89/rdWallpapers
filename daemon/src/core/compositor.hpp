#pragma once

// Renders library pictures into screen-sized images. Source files are only ever read.

#include "layout.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace rdwallpapers::core {

struct Canvas {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::vector<std::uint32_t> pixels;  // 0xAARRGGBB, row by row from the top

    Colour at(std::uint32_t x, std::uint32_t y) const;
};

struct RenderResult {
    Canvas canvas;
    std::optional<std::string> error;
};

// `background` shows where the picture does not reach, and through transparent areas.
RenderResult render_fitted(const std::filesystem::path& source, Size screen, FitMode mode, Colour background,
                           double offset_x = 0.0, double offset_y = 0.0);

RenderResult render_framed(const std::filesystem::path& source, Size screen, const FrameStyle& style,
                           double offset_x = 0.0, double offset_y = 0.0);

struct PanoramaResult {
    std::vector<Canvas> canvases;  // same order as the screens
    std::optional<std::string> error;
};

PanoramaResult render_panoramic(const std::filesystem::path& source, const std::vector<ScreenRect>& screens,
                                int bezel_gap, Colour background);

// Extracts the first video frame via Media Foundation and fits it onto `screen` (for thumbnails).
RenderResult render_video_frame(const std::filesystem::path& source, Size screen, Colour background);

// A small copy of a picture for the settings window. Large JPEGs are decoded at a reduced size.
RenderResult render_thumbnail(const std::filesystem::path& source, Size target, Colour background);

// JPEG at `quality` (0 to 1), written like save_png.
std::optional<std::string> save_jpeg(const std::filesystem::path& target, const Canvas& canvas, float quality);

// Writes through a temporary file, then replaces the target.
std::optional<std::string> save_png(const std::filesystem::path& target, const Canvas& canvas,
                                    bool write_through = true);
std::optional<std::string> save_bmp(const std::filesystem::path& target, const Canvas& canvas);

}  // namespace rdwallpapers::core
