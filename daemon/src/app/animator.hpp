#pragma once

// Per-monitor animated wallpaper host behind desktop icons (WorkerW + D3D11 + Media Foundation / WIC).
// Each animated monitor runs on its own thread and swap chain so mismatched refresh rates do not stutter.
// An animation across several monitors is one thread and one decoder with a surface on each, so the
// halves always show the same frame.
// Stopping a monitor destroys its surface and decoder completely (zero idle cost on static wallpapers).

#include "core/layout.hpp"

#include <atomic>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace rdwallpapers::app {

class Animator {
public:
    Animator();
    ~Animator();

    Animator(const Animator&) = delete;
    Animator& operator=(const Animator&) = delete;

    struct Assignment {
        std::wstring monitor_id;
        core::ScreenRect rect;  // virtual desktop coordinates
        std::filesystem::path media;
        bool across = false;  // the monitors with this set share one picture, each showing its own part
        int gap = 0;          // hidden pixels between those monitors
    };
    // Starts or replaces playback on these monitors. The picture fills them and is cropped evenly when the
    // shape differs. If a first frame cannot be shown, or does not appear within ten seconds, the old
    // players carry on and the file that failed is returned.
    std::optional<std::filesystem::path> start_group(const std::vector<Assignment>& assignments);

    // Stops playback on these monitors. An animation that was also on another monitor fills that one instead.
    void stop(const std::vector<std::wstring>& monitor_ids);

    // Whether this file already plays across every animated monitor, with this gap.
    bool plays_across(const std::filesystem::path& media, int gap) const;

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
    bool start(const std::vector<Assignment>& screens);
    std::map<std::wstring, std::shared_ptr<Player>> players_;
    bool paused_ = false;
};

}  // namespace rdwallpapers::app
