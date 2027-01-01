#pragma once

// Per-monitor animated wallpaper host behind desktop icons (WorkerW + D3D11 + Media Foundation / WIC).
// Each animated monitor runs on its own thread and swap chain so mismatched refresh rates do not stutter.
// Stopping a monitor destroys its surface and decoder completely (zero idle cost on static wallpapers).

#include "core/layout.hpp"

#include <atomic>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

namespace rdwallpapers::app {

class Animator {
public:
    Animator();
    ~Animator();

    Animator(const Animator&) = delete;
    Animator& operator=(const Animator&) = delete;

    // Starts or replaces animated playback on `monitor_id` covering `rect` (virtual desktop coordinates).
    // The picture fills the screen and is cropped evenly when the shape differs.
    // Returns false if the first frame could not be shown, or did not appear within ten seconds.
    bool start(const std::wstring& monitor_id, core::ScreenRect rect, const std::filesystem::path& media_path);

    // Keep existing players if any display fails to present its first frame.
    using Assignment = std::tuple<std::wstring, core::ScreenRect, std::filesystem::path>;
    std::optional<std::filesystem::path> start_group(const std::vector<Assignment>& assignments);

    // Stops animated playback on one monitor and tears down its window/decoder.
    void stop(const std::wstring& monitor_id);

    // Stops all active animated wallpapers and tears down all surfaces.
    void stop_all();

    // Pauses or resumes all active players (game auto-pause or user Pause).
    // When paused, decoders are released while the last frame stays frozen on screen.
    void set_paused(bool paused);

    // Resumes the players whose screen can be seen and pauses the ones `covered` reports as hidden.
    void resume_visible(const std::function<bool(const core::ScreenRect&)>& covered);

    // Joins and removes any players whose playback thread exited after startup; returns their media paths.
    std::vector<std::filesystem::path> reap_finished();

    bool any_active() const;

private:
    struct Player;
    std::map<std::wstring, std::shared_ptr<Player>> players_;
    bool paused_ = false;
};

}  // namespace rdwallpapers::app
