#include "layout.hpp"

#include <algorithm>
#include <cmath>
#include <utility>
#include <cstddef>
#include <set>
#include <stdexcept>

namespace rdwallpapers::core {
namespace {

std::uint32_t scaled(std::uint32_t length, double scale) {
    return static_cast<std::uint32_t>(std::max(1L, std::lround(length * scale)));
}

int half_difference(std::uint32_t outer, std::uint32_t inner) {
    return (static_cast<int>(outer) - static_cast<int>(inner)) / 2;
}

int positioned(int outer, int inner, double offset) {
    if (offset == 0.0) return (outer - inner) / 2;
    const double t = (std::clamp(offset, -1.0, 1.0) + 1.0) * 0.5;
    return static_cast<int>(std::lround(t * static_cast<double>(outer - inner)));
}

Placement placed(Size screen, std::uint32_t width, std::uint32_t height, double offset_x, double offset_y) {
    return {positioned(static_cast<int>(screen.width), static_cast<int>(width), offset_x),
            positioned(static_cast<int>(screen.height), static_cast<int>(height), offset_y), width, height};
}

// Smallest size with the picture's shape that covers the area completely.
Size cover(Size image, Size area) {
    const double scale = std::max(static_cast<double>(area.width) / image.width,
                                  static_cast<double>(area.height) / image.height);
    return {std::max(area.width, scaled(image.width, scale)),
            std::max(area.height, scaled(image.height, scale))};
}

Colour colour_setting(const nlohmann::json& preset, const char* key) {
    const auto colour = parse_colour(preset.at(key).get<std::string>());
    if (!colour) throw std::runtime_error(std::string(key) + " must be a #RRGGBB colour");
    return *colour;
}

}  // namespace

std::optional<FitMode> parse_fit_mode(const std::string& name) {
    if (name == "fill") return FitMode::fill;
    if (name == "fit") return FitMode::fit;
    if (name == "stretch") return FitMode::stretch;
    if (name == "tile") return FitMode::tile;
    if (name == "center") return FitMode::center;
    if (name == "span") return FitMode::span;
    return std::nullopt;
}

Placement place_fit(FitMode mode, Size image, Size screen, double offset_x, double offset_y) {
    if (image.width == 0 || image.height == 0) return {};
    switch (mode) {
    case FitMode::stretch: return {0, 0, screen.width, screen.height};
    case FitMode::tile: return {0, 0, image.width, image.height};
    case FitMode::center: return placed(screen, image.width, image.height, offset_x, offset_y);
    case FitMode::fit: {
        const double scale = std::min(static_cast<double>(screen.width) / image.width,
                                      static_cast<double>(screen.height) / image.height);
        return placed(screen, std::min(screen.width, scaled(image.width, scale)),
                      std::min(screen.height, scaled(image.height, scale)), offset_x, offset_y);
    }
    case FitMode::fill:
    case FitMode::span: break;
    }
    const Size size = cover(image, screen);
    return placed(screen, size.width, size.height, offset_x, offset_y);
}

Placement place_framed(Size image, Size screen, int margin, double offset_x, double offset_y) {
    if (image.width == 0 || image.height == 0) return {};
    const double available_width = std::max(1, static_cast<int>(screen.width) - 2 * margin);
    const double available_height = std::max(1, static_cast<int>(screen.height) - 2 * margin);
    const double scale = std::min({1.0, available_width / image.width, available_height / image.height});
    const auto width = scaled(image.width, scale);
    const auto height = scaled(image.height, scale);
    if (offset_x == 0.0 && offset_y == 0.0) {
        return {half_difference(screen.width, width), half_difference(screen.height, height), width, height};
    }
    const int slack_x = std::max(0, static_cast<int>(screen.width) - 2 * margin - static_cast<int>(width));
    const int slack_y = std::max(0, static_cast<int>(screen.height) - 2 * margin - static_cast<int>(height));
    const int x = slack_x > 0 ? margin + static_cast<int>(std::lround(((std::clamp(offset_x, -1.0, 1.0) + 1.0) * 0.5) * slack_x))
                              : half_difference(screen.width, width);
    const int y = slack_y > 0 ? margin + static_cast<int>(std::lround(((std::clamp(offset_y, -1.0, 1.0) + 1.0) * 0.5) * slack_y))
                              : half_difference(screen.height, height);
    return {x, y, width, height};
}

// Bounding-box layout: used when screens are not a single aligned row, so a monitor
// stacked vertically or offset diagonally gets the part of the picture it actually sits under,
// rather than a horizontal slice as if every screen were side by side.
std::vector<Placement> place_panoramic_bounding_box(Size image, const std::vector<ScreenRect>& screens,
                                                     int bezel_gap) {
    std::vector<Placement> placements;
    const int gap = std::max(0, bezel_gap);

    // Only apply horizontal bezel gaps between monitors that are actually side by side
    // (non-overlapping horizontal extents with overlapping vertical extents), so stacked
    // monitors with different x origins are not shifted horizontally.
    std::vector<std::size_t> order(screens.size());
    for (std::size_t i = 0; i < screens.size(); ++i) order[i] = i;
    std::stable_sort(order.begin(), order.end(),
                     [&](std::size_t a, std::size_t b) { return screens[a].x < screens[b].x; });

    std::vector<int> column_rank(screens.size(), 0);
    for (std::size_t oi = 0; oi < order.size(); ++oi) {
        const std::size_t i = order[oi];
        const auto& cur = screens[i];
        const int cur_top = cur.y;
        const int cur_bottom = cur.y + static_cast<int>(cur.height);
        for (std::size_t oj = 0; oj < oi; ++oj) {
            const std::size_t j = order[oj];
            const auto& prev = screens[j];
            const int prev_right = prev.x + static_cast<int>(prev.width);
            const int prev_top = prev.y;
            const int prev_bottom = prev.y + static_cast<int>(prev.height);
            const bool side_by_side = prev_right <= cur.x && prev_top < cur_bottom && cur_top < prev_bottom;
            if (side_by_side) {
                column_rank[i] = std::max(column_rank[i], column_rank[j] + 1);
            }
        }
    }

    std::vector<int> shifted_x(screens.size(), 0);
    for (std::size_t i = 0; i < screens.size(); ++i) {
        shifted_x[i] = screens[i].x + column_rank[i] * gap;
    }

    int left = shifted_x[0], top = screens[0].y, right = left, bottom = top;
    for (std::size_t i = 0; i < screens.size(); ++i) {
        left = std::min(left, shifted_x[i]);
        top = std::min(top, screens[i].y);
        right = std::max(right, shifted_x[i] + static_cast<int>(screens[i].width));
        bottom = std::max(bottom, screens[i].y + static_cast<int>(screens[i].height));
    }
    const Size area{static_cast<std::uint32_t>(right - left), static_cast<std::uint32_t>(bottom - top)};
    const Size size = cover(image, area);
    const int crop_x = static_cast<int>(size.width - area.width) / 2;
    const int crop_y = static_cast<int>(size.height - area.height) / 2;

    for (std::size_t i = 0; i < screens.size(); ++i) {
        placements.push_back({-(crop_x + shifted_x[i] - left), -(crop_y + screens[i].y - top),
                              size.width, size.height});
    }
    return placements;
}

std::vector<Placement> place_panoramic(Size image, const std::vector<ScreenRect>& screens, int bezel_gap) {
    std::vector<Placement> placements;
    if (screens.empty() || image.width == 0 || image.height == 0) return placements;
    for (const auto& screen : screens) {
        if (screen.width == 0 || screen.height == 0) return placements;
    }

    // The normalized-height strip layout below only makes sense for screens side by side in a
    // single horizontal row; mixed-resolution monitors routinely have different top edges there
    // (Windows aligns them by various anchors, not just the top), so row membership is decided by
    // horizontal extent, not y: if any two screens' x-ranges overlap, they are stacked or diagonal
    // rather than side by side, and the bounding-box layout maps each to the part of the picture it
    // actually sits under instead.
    std::vector<std::size_t> by_x(screens.size());
    for (std::size_t i = 0; i < screens.size(); ++i) by_x[i] = i;
    std::stable_sort(by_x.begin(), by_x.end(),
                     [&](std::size_t a, std::size_t b) { return screens[a].x < screens[b].x; });
    bool single_row = true;
    for (std::size_t i = 0; i + 1 < by_x.size(); ++i) {
        const auto& left = screens[by_x[i]];
        const auto& right = screens[by_x[i + 1]];
        if (left.x + static_cast<int>(left.width) > right.x) {
            single_row = false;
            break;
        }
    }
    if (!single_row) return place_panoramic_bounding_box(image, screens, bezel_gap);

    // Order screens left-to-right by their Windows virtual desktop position, preserving input order on ties.
    std::vector<std::size_t> order(screens.size());
    for (std::size_t i = 0; i < screens.size(); ++i) order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
        if (screens[a].x != screens[b].x) return screens[a].x < screens[b].x;
        return screens[a].y < screens[b].y;
    });

    // Normalize every monitor to height 1.0 (keeping each screen's aspect ratio) so mixed-resolution
    // displays (e.g. 2560x1440 + 3840x2160) share matching vertical framing and scale.
    std::uint32_t max_height = 0;
    for (const auto& screen : screens) max_height = std::max(max_height, screen.height);
    const double gap_norm = static_cast<double>(std::max(0, bezel_gap)) / static_cast<double>(max_height);

    std::vector<double> screen_x_norm(screens.size(), 0.0);
    double cursor = 0.0;
    for (std::size_t pos = 0; pos < order.size(); ++pos) {
        const std::size_t idx = order[pos];
        if (pos > 0) cursor += gap_norm;
        screen_x_norm[idx] = cursor;
        cursor += static_cast<double>(screens[idx].width) / static_cast<double>(screens[idx].height);
    }

    const double total_w = cursor;
    constexpr double total_h = 1.0;
    const double scale_norm = std::max(total_w / static_cast<double>(image.width),
                                       total_h / static_cast<double>(image.height));
    const double scaled_w_norm = static_cast<double>(image.width) * scale_norm;
    const double scaled_h_norm = static_cast<double>(image.height) * scale_norm;
    const double crop_x_norm = std::max(0.0, (scaled_w_norm - total_w) * 0.5);
    const double crop_y_norm = std::max(0.0, (scaled_h_norm - total_h) * 0.5);

    placements.reserve(screens.size());
    for (std::size_t i = 0; i < screens.size(); ++i) {
        const double px_per_unit = static_cast<double>(screens[i].height);
        const int x = -static_cast<int>(std::llround((crop_x_norm + screen_x_norm[i]) * px_per_unit));
        const int y = -static_cast<int>(std::llround(crop_y_norm * px_per_unit));
        const auto min_w = static_cast<std::uint32_t>(static_cast<int>(screens[i].width) - x);
        const auto min_h = static_cast<std::uint32_t>(static_cast<int>(screens[i].height) - y);
        const auto width = std::max(min_w, static_cast<std::uint32_t>(
                                               std::max(1LL, std::llround(scaled_w_norm * px_per_unit))));
        const auto height = std::max(min_h, static_cast<std::uint32_t>(
                                                std::max(1LL, std::llround(scaled_h_norm * px_per_unit))));
        placements.push_back({x, y, width, height});
    }
    return placements;
}

std::vector<Crop> panoramic_crops(Size image, const std::vector<ScreenRect>& screens, int bezel_gap) {
    std::vector<Crop> crops;
    const auto placements = place_panoramic(image, screens, bezel_gap);
    for (std::size_t i = 0; i < placements.size(); ++i) {
        const auto& placed = placements[i];
        // From screen pixels back to picture pixels. Each part keeps at least one pixel inside the picture.
        const auto part = [](int offset, std::uint32_t screen, std::uint32_t scaled, std::uint32_t full) {
            const double ratio = static_cast<double>(full) / static_cast<double>(scaled);
            const auto from = std::clamp<long long>(std::llround(-static_cast<double>(offset) * ratio), 0, full - 1LL);
            const auto size = std::clamp<long long>(std::llround(static_cast<double>(screen) * ratio), 1, full - from);
            return std::pair{static_cast<std::uint32_t>(from), static_cast<std::uint32_t>(size)};
        };
        const auto [x, width] = part(placed.x, screens[i].width, placed.width, image.width);
        const auto [y, height] = part(placed.y, screens[i].height, placed.height, image.height);
        crops.push_back({x, y, width, height});
    }
    return crops;
}

std::optional<Colour> parse_colour(const std::string& text) {
    if (text.size() != 7 || text[0] != '#' ||
        text.find_first_not_of("0123456789abcdefABCDEF", 1) != std::string::npos) {
        return std::nullopt;
    }
    const auto value = std::stoul(text.substr(1), nullptr, 16);
    return Colour{static_cast<std::uint8_t>(value >> 16), static_cast<std::uint8_t>(value >> 8),
                  static_cast<std::uint8_t>(value)};
}

int FrameStyle::margin() const {
    int total = 0;
    for (const auto& band : bands) total += band.width;
    return total;
}

FrameStyleResult make_frame_style(const std::string& preset, const nlohmann::json& border_presets) {
    FrameStyleResult result;
    try {
        const auto& settings = border_presets.at(preset);
        auto& style = result.style;
        if (preset == "solid") {
            style.background = colour_setting(settings, "bg_color");
        } else if (preset == "sampled_edge") {
            style.sample_edge = true;
            style.darken_percent = std::clamp(settings.at("darken_percent").get<int>(), 0, 100);
        } else if (preset == "clean_matte") {
            style.background = colour_setting(settings, "bg_color");
            const Colour line = colour_setting(settings, "border_color");
            const int thickness = std::clamp(settings.at("thickness_px").get<int>(), 0, 200);
            style.bands = {{thickness, line}, {16, style.background}, {thickness, line}};
        } else if (preset == "picture_frame") {
            style.background = colour_setting(settings, "bg_color");
            const Colour mat = colour_setting(settings, "mat_color");
            const auto name = settings.at("style").get<std::string>();
            if (name == "museum_mat") {
                style.bands = {{96, mat}, {8, {0x2A, 0x24, 0x20}, true}};
            } else {
                Colour frame;
                if (name == "wood") frame = {0x7A, 0x4E, 0x2D};
                else if (name == "matte_black") frame = {0x1B, 0x1B, 0x1D};
                else if (name == "brushed_gold") frame = {0xB8, 0x96, 0x3E};
                else throw std::runtime_error("Unknown picture frame style: " + name);
                style.bands = {{24, mat}, {40, frame, true}};
            }
        } else {
            throw std::runtime_error("Unknown border preset: " + preset);
        }
    } catch (const std::exception& error) {
        result.style = {};
        result.error = error.what();
    }
    return result;
}

}  // namespace rdwallpapers::core
