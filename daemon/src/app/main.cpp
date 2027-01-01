// rdwallpapers: run with --daemon (or no arguments) for the static slideshow tray.
//
//   --list      show monitors and current wallpapers; changes nothing
//   --preview   prepare the next pictures in data\cache\preview; changes no wallpaper or deck state
//   --once      record the current wallpaper (first time only), then apply the next pictures
//   --next      advance the running daemon to the next pictures (or start it and advance)
//   --restore   put the recorded wallpaper back
//   --accept-unrestorable   let --once continue when the old wallpaper cannot be put back
//
// data\ is next to the exe. Library pictures are only read. rdwallpapers is a Windows (GUI) program
// Messages go to data\rdwallpapers.log, and to the terminal for one-shot commands. PowerShell
// waits for it only when its output is piped, for example `rdwallpapers --list | Out-Host`.
//
// The settings window talks to the running daemon: it posts "rdWallpapers.Reload.v1", or
// "rdWallpapers.Command.v1" with a Command in wParam, to the window of class rdWallpapers.Daemon.Window, and
// sends WM_COPYDATA (dwData kPreviewTag, UTF-16 path) to preview one picture. The daemon describes
// itself in data\status.json.

#include "animator.hpp"
#include "log.hpp"
#include "wallpaper.hpp"

#include "core/compositor.hpp"
#include "core/config.hpp"
#include "core/deck.hpp"
#include "core/overrides.hpp"
#include "core/scanner.hpp"
#include "core/thumbnails.hpp"
#include "core/tick.hpp"
#include "core/wic_util.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <ctime>
#include <deque>
#include <format>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <random>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <dwmapi.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <wtsapi32.h>
#include <vector>

namespace fs = std::filesystem;
using namespace rdwallpapers;
namespace wlog = rdwallpapers::app::log;

namespace {

std::string utf8(const fs::path& path) {
    const auto encoded = path.u8string();
    return {reinterpret_cast<const char*>(encoded.data()), encoded.size()};
}

std::string utf8(const std::wstring& text) { return utf8(fs::path(text)); }

std::wstring wide(const std::string& text) {
    if (text.empty()) return {};
    const int length = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring result(static_cast<std::size_t>(std::max(length, 0)), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), length);
    return result;
}

fs::path exe_folder() {
    std::wstring buffer(32768, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (length == 0 || length >= buffer.size()) throw std::runtime_error("Cannot find the program folder");
    buffer.resize(length);
    return fs::path(buffer).parent_path();
}

// The refresh rate of the monitor at `rect`, matched by its rectangle; 0 when unknown.
struct RateSearch {
    RECT want{};
    DWORD hz = 0;
};
BOOL CALLBACK find_rate(HMONITOR monitor, HDC, LPRECT, LPARAM data) {
    auto* search = reinterpret_cast<RateSearch*>(data);
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    if (!GetMonitorInfoW(monitor, &info) || !EqualRect(&info.rcMonitor, &search->want)) return TRUE;
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    if (EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &mode)) search->hz = mode.dmDisplayFrequency;
    return FALSE;
}
unsigned refresh_rate(const core::ScreenRect& rect) {
    RateSearch search;
    search.want = {rect.x, rect.y, rect.x + static_cast<LONG>(rect.width), rect.y + static_cast<LONG>(rect.height)};
    EnumDisplayMonitors(nullptr, nullptr, find_rate, reinterpret_cast<LPARAM>(&search));
    return search.hz > 1 ? search.hz : 0;  // 0 and 1 mean "hardware default"
}

void list(const app::DesktopWallpaper& desktop) {
    for (const auto& monitor : desktop.monitors()) {
        std::printf("monitor %ux%u at (%d,%d)%s\n  id: %s\n  wallpaper: %s%s\n", monitor.rect.width,
                    monitor.rect.height, monitor.rect.x, monitor.rect.y, monitor.primary() ? " primary" : "",
                    utf8(monitor.id).c_str(), monitor.wallpaper.empty() ? "(none)" : utf8(monitor.wallpaper).c_str(),
                    app::restorable(monitor.wallpaper) ? "" : "  [could not be restored]");
    }
    std::printf("Windows slideshow active: %s\n", desktop.slideshow_active() ? "yes" : "no");
}

void restore(app::DesktopWallpaper& desktop, const fs::path& backup_file) {
    desktop.restore(app::load_backup(backup_file));
    fs::remove(backup_file);  // the next trial records the wallpaper afresh
    wlog::info("previous wallpaper restored");
}

// Records the wallpaper in place before the first change. An existing record is never overwritten.
bool keep_backup(const app::DesktopWallpaper& desktop, const fs::path& file, bool accept_unrestorable) {
    if (fs::exists(file)) return true;
    bool complete = !desktop.slideshow_active();
    auto backup = desktop.current();
    for (auto& [id, wallpaper] : backup.wallpapers) {
        if (app::restorable(wallpaper)) continue;
        // Windows keeps some pictures in its own folder and overwrites them, so keep a copy to go back to.
        std::error_code ec;
        const fs::path original(wallpaper);
        bool copied = false;
        if (!wallpaper.empty() && fs::is_regular_file(original, ec)) {
            const auto extension = original.has_extension() ? original.extension().wstring() : L".jpg";
            const auto copy = file.parent_path() / "previous" / (core::cache_prefix(id) + extension);
            fs::create_directories(copy.parent_path(), ec);
            copied = fs::copy_file(original, copy, fs::copy_options::overwrite_existing, ec) && !ec;
            if (copied) wallpaper = copy.wstring();
        }
        complete = complete && copied;
    }
    if (!complete && !accept_unrestorable) {
        wlog::warn("Stopped: the current background cannot be fully restored (slideshow, solid colour or "
                   "Windows-managed picture). Set a picture background, or run rdwallpapers --once "
                   "--accept-unrestorable.");
        return false;
    }
    if (!complete) {
        wlog::info("Note: the previous background used a slideshow, solid colour or Windows-managed picture; "
                   "--restore may require re-selecting it manually.");
    }
    app::save_backup(file, backup);
    return true;
}

using PictureMap = std::map<std::wstring, fs::path>;  // monitor id -> library picture

struct Session {
    fs::path data = exe_folder() / "data";
    core::Config config;
    core::ShuffledDeck deck{std::random_device{}()};
    core::DeckRuntimeState runtime;
    std::vector<core::LibraryItem> scanned_items;
    std::map<std::wstring, core::DeckItem, core::CaseInsensitivePathLess> by_path;
    PictureMap showing;        // what each screen shows now (library picture)
    PictureMap before;         // what it showed before the last change, for "previous"
    PictureMap showing_files;  // prepared cache PNG currently applied per monitor
    PictureMap before_files;   // prepared cache PNG before the last change per monitor
    std::uint64_t last_stamp = 0;
    std::uint64_t library_revision = 0;
    std::size_t cloud_only = 0;   // files the last scan left out, for the settings window
    std::size_t unreadable = 0;
    std::stop_token stop;                    // ends a scan when the program is closing
    std::function<void(bool)> on_scan;       // called before and after the folders are read

    // The examples that come with the app, next to the program. They are always in the library.
    static fs::path bundled_folder() { return exe_folder() / "wallpapers"; }
    // The examples wait to be chosen, so the slideshow keeps to the person's own pictures. This is done once,
    // also after an update that brings them, so that someone can put them in the slideshow.
    void leave_bundled_out() const {
        std::error_code ec;
        const auto done = data / "examples-added";
        if (fs::exists(done, ec) || !fs::is_directory(bundled_folder(), ec)) return;
        auto loaded = core::load_overrides(data / "overrides.json");
        if (loaded.error) return;  // reported, and set aside, elsewhere
        for (fs::directory_iterator it(bundled_folder(), ec), end; !ec && it != end; it.increment(ec))
            loaded.overrides[core::override_key(it->path())].excluded = true;
        fs::create_directories(data, ec);
        if (const auto error = core::save_overrides(data / "overrides.json", loaded.overrides)) {
            wlog::warn(*error);
            return;
        }
        std::ofstream(done).put('1');
    }
    bool has_slideshow_pictures() const {
        return std::any_of(by_path.begin(), by_path.end(), [](const auto& entry) { return !entry.second.excluded; });
    }

    void rebuild_deck(const core::Config& loaded_config, const core::OverrideMap& overrides) {
        auto items = core::make_deck_items(scanned_items, overrides);
        std::map<std::wstring, core::DeckItem, core::CaseInsensitivePathLess> index;
        for (const auto& item : items) index[core::override_key(item.image.path)] = item;
        deck.reconcile(std::move(items));
        config = loaded_config;
        by_path = std::move(index);
    }

    bool refresh(bool force_scan = true, bool generate_thumbnails = true) {
        const auto loaded = core::load_config(data / "config.json");
        if (loaded.error) throw std::runtime_error("config.json: " + *loaded.error);
        if (loaded.note) wlog::info("config.json: " + *loaded.note);
        const auto overrides = core::load_overrides(data / "overrides.json");
        if (overrides.error) throw std::runtime_error("overrides.json: " + *overrides.error);

        bool scanned = false;
        const bool folders_changed = loaded.config.library_folders != config.library_folders;
        if (force_scan || folders_changed || scanned_items.empty()) {
            scanned = true;
            struct Announce {
                const std::function<void(bool)>& tell;
                explicit Announce(const std::function<void(bool)>& hook) : tell(hook) { if (tell) tell(true); }
                ~Announce() { if (tell) tell(false); }
            };
            auto scan = [&] {
                const Announce announce(on_scan);
                auto folders = loaded.config.library_folders;
                std::error_code ec;
                if (fs::is_directory(bundled_folder(), ec)) folders.push_back(bundled_folder());
                return core::scan_library(folders, data / "cache" / "library.json", stop);
            }();
            if (scan.stopped) throw std::runtime_error("closing while looking for pictures");
            cloud_only = scan.cloud_only;
            unreadable = scan.unreadable;
            wlog::info(std::format("library: {} pictures, {} problems, {} only online", scan.items.size(),
                                   scan.issues.size(), scan.cloud_only));
            for (std::size_t i = 0; i < scan.issues.size() && i < 10; ++i) {
                wlog::info("  " + utf8(scan.issues[i].path) + ": " + scan.issues[i].reason);
            }
            core::ThumbnailReport thumbs{};
            if (generate_thumbnails) {
                thumbs = core::update_thumbnails(scan.items, data / "cache" / "thumbs", core::Colour{0x24, 0x17, 0x31});
                if (thumbs.made || thumbs.failed || thumbs.deleted)
                    wlog::info(std::format("thumbnails: {} made, {} failed, {} removed", thumbs.made, thumbs.failed, thumbs.deleted));
            }
            const bool library_changed =
                library_revision == 0 || folders_changed || thumbs.made > 0 || thumbs.deleted > 0 ||
                scan.items != scanned_items;
            scanned_items = std::move(scan.items);
            if (library_changed) ++library_revision;
        }
        rebuild_deck(loaded.config, overrides.overrides);
        return scanned;
    }
    // Leaves out a picture that cannot be prepared, until the next rescan.
    void drop(const fs::path& image) {
        const auto key = core::override_key(image);
        by_path.erase(key);
        std::erase_if(scanned_items, [&](const core::LibraryItem& item) { return core::override_key(item.path) == key; });
        std::vector<core::DeckItem> items;
        for (const auto& [k, item] : by_path) items.push_back(item);
        deck.reconcile(std::move(items));
    }
    // Puts damaged settings aside so the program can start with fresh ones. The old files are kept.
    bool set_damaged_aside() {
        const auto damaged = [](const fs::path& file, const auto& load) {
            // Another program can hold the file for a moment, so a file counts as damaged only when it opens.
            for (int attempt = 0; attempt < 3; ++attempt) {
                if (!load(file).error) return false;
                Sleep(200);
            }
            return std::ifstream(file, std::ios::binary).good();
        };
        bool any = false;
        const auto check = [&](const fs::path& file, const auto& load) {
            if (!damaged(file, load) || !core::set_aside(file)) return;
            wlog::warn(utf8(file.filename()) + " was damaged; it was renamed and fresh settings are used");
            any = true;
        };
        check(data / "config.json", core::load_config);
        check(data / "overrides.json", core::load_overrides);
        return any;
    }
    void start(bool generate_thumbnails = true, bool recover = false) {
        leave_bundled_out();
        refresh(true, generate_thumbnails);
        if (recover) {
            // The slideshow order can always be made again, so a damaged one must not stop the program.
            if (const auto error = deck.load_state(data / "deck_state.json", runtime)) {
                wlog::warn("deck_state.json: " + *error + "; starting a new order");
                core::set_aside(data / "deck_state.json");
            }
            return;
        }
        if (const auto error = deck.load_state(data / "deck_state.json", runtime))
            throw std::runtime_error("deck_state.json: " + *error);
    }
    void persist() const {
        if (const auto error = deck.save_state(data / "deck_state.json", runtime))
            throw std::runtime_error("deck_state.json: " + *error);
    }
};

// Renders pictures for the current monitors into one cache folder and applies them together.
struct Preparer {
    Session& session;
    std::vector<app::Monitor> monitors;
    fs::path folder;
    std::uint64_t stamp;
    core::Colour background;
    std::vector<std::pair<std::wstring, fs::path>> prepared;  // monitor id, prepared file
    std::vector<app::Animator::Assignment> animated;
    PictureMap sources;                                         // monitor id, library picture
    bool cannot_save = false;
    std::optional<fs::path> failed_media;  // set by apply when an animated file cannot start

    Preparer(app::DesktopWallpaper& desktop, Session& owner, bool apply)
        : session(owner),
          monitors(desktop.monitors()),
          folder(owner.data / "cache" / (apply ? "wallpaper" : "preview")),
          stamp(std::max<std::uint64_t>(
              static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::system_clock::now().time_since_epoch()).count()),
              owner.last_stamp + 1)),
          background(desktop.background()) {
        owner.last_stamp = stamp;
    }

    std::vector<core::DisplayInfo> displays() const {
        std::vector<core::DisplayInfo> result;
        for (const auto& m : monitors) result.push_back({m.id, m.rect.width, m.rect.height, m.primary()});
        return result;
    }
    // Removes the files of an attempt that will not be applied.
    void discard() {
        std::error_code ignored;
        for (const auto& [id, file] : prepared) fs::remove(file, ignored);
        prepared.clear();
        animated.clear();
        sources.clear();
    }
    void save(const std::wstring& id, const core::Canvas& canvas, const fs::path& source) {
        const fs::path file = folder / core::cache_name(core::cache_prefix(id), stamp, L".bmp");
        if (const auto error = core::save_bmp(file, canvas)) {
            wlog::warn("Cannot save a prepared picture: " + *error);
            cannot_save = true;
            return;
        }
        wlog::info("  prepared " + utf8(file));
        prepared.emplace_back(id, file);
        sources[id] = source;
    }
    // Returns false when this picture cannot be prepared.
    bool prepare(const core::DeckAssignment& assignment) {
        wlog::info(utf8(assignment.image) + (assignment.panoramic ? " (panoramic)" : ""));
        std::vector<app::Monitor> targets;
        for (const auto& id : assignment.display_ids) {
            const auto found = std::find_if(monitors.begin(), monitors.end(),
                                            [&](const app::Monitor& m) { return m.id == id; });
            if (found != monitors.end()) targets.push_back(*found);
        }
        const auto rejected = [&](const std::string& error) {
            wlog::warn("Cannot prepare " + utf8(assignment.image.filename()) + ": " + error);
            return false;
        };
        const auto& config = session.config;
        const auto& item = session.by_path.at(core::override_key(assignment.image));
        // On one screen there is nothing to span, so the picture's own fit, frame and position apply.
        const bool across = assignment.panoramic && targets.size() > 1;
        if (across && !item.image.animated) {
            std::vector<core::ScreenRect> screens;
            for (const auto& target : targets) screens.push_back(target.rect);
            const auto result = core::render_panoramic(assignment.image, screens, config.bezel_offset_px,
                                                       background);
            if (result.error) return rejected(*result.error);
            for (std::size_t i = 0; i < result.canvases.size(); ++i)
                save(targets[i].id, result.canvases[i], assignment.image);
            return true;
        }
        if (item.image.animated) {
            std::error_code ec;
            if (!fs::is_regular_file(assignment.image, ec)) return rejected("file not found");
            for (const auto& target : targets) {
                animated.push_back({target.id, target.rect, assignment.image, across, config.bezel_offset_px});
                sources[target.id] = assignment.image;
            }
            return true;
        }
        for (const auto& target : targets) {
            const core::Size screen{target.rect.width, target.rect.height};
            const auto rendering = core::choose_rendering(item, screen, config);
            core::RenderResult result;
            if (rendering.framed) {
                const auto style = core::make_frame_style(rendering.preset, config.border_presets);
                if (style.error) result.error = style.error;
                else result = core::render_framed(assignment.image, screen, style.style, item.offset_x, item.offset_y);
            } else {
                result = core::render_fitted(assignment.image, screen, rendering.fit, background, item.offset_x,
                                             item.offset_y);
            }
            if (result.error) return rejected(*result.error);
            save(target.id, result.canvas, assignment.image);
        }
        return true;
    }
    // Sets every prepared picture, after recording the old wallpaper. False when refused.
    bool apply(app::DesktopWallpaper& desktop, bool accept_unrestorable, app::Animator* animator = nullptr,
               bool record_history = true) {
        failed_media.reset();
        if (prepared.empty() && animated.empty()) {
            wlog::warn("No screen received a picture.");
            return false;
        }
        if (!keep_backup(desktop, session.data / "wallpaper_backup.json", accept_unrestorable)) {
            discard();
            return false;
        }
        if (!animated.empty()) {
            if (!animator) {
                wlog::warn("Animated wallpapers require the daemon.");
                discard();
                return false;
            }
            if (auto failed = animator->start_group(animated)) {
                wlog::warn("Cannot play " + utf8(failed->filename()) + " as a wallpaper.");
                discard();
                failed_media = std::move(failed);
                return false;
            }
        }
        if (!prepared.empty()) {
            desktop.use_fill_position();
            std::vector<std::wstring> covered;
            for (const auto& [id, file] : prepared) {
                desktop.set(id, file);
                covered.push_back(id);
            }
            if (animator) animator->stop(covered);
            for (const auto& [id, file] : prepared) core::prune_cache(folder, core::cache_prefix(id), 3);
        }
        if (record_history) {
            session.before = session.showing;
            session.before_files = session.showing_files;
        }
        for (const auto& [id, source] : sources) session.showing[id] = source;
        for (const auto& [id, file] : prepared) session.showing_files[id] = file;
        for (const auto& moving : animated) session.showing_files.erase(moving.monitor_id);
        return true;
    }
};

// Returns 0 when applied (or prepared, for a preview). A refusal is reported with wlog::warn.
int tick(app::DesktopWallpaper& desktop, bool apply, bool accept_unrestorable, Session& session, bool scheduled = false,
         app::Animator* animator = nullptr) {
    Preparer work(desktop, session, apply);
    const auto displays = work.displays();

    // The deck is committed only after applying, so preview and a rejected backup leave it untouched.
    // A picture that cannot be prepared is dropped and the same tick is chosen again, which keeps the
    // screens in step. The limit stops a general fault from emptying the deck.
    constexpr int max_dropped = 5;
    auto deck = session.deck;
    for (int dropped = 0;; ++dropped) {
        deck = session.deck;
        const auto assignments = deck.next(displays);
        if (assignments.empty()) {
            wlog::warn("There is no picture in the slideshow that suits your screens.");
            return 1;
        }
        std::optional<fs::path> bad;
        for (const auto& assignment : assignments) {
            if (!work.prepare(assignment)) {
                bad = assignment.image;
                break;
            }
        }
        if (work.cannot_save) {  // a disk problem, not the picture's fault
            work.discard();
            return 1;
        }
        if (!bad) {
            if (!apply) break;
            if (work.apply(desktop, accept_unrestorable, animator)) break;
            if (!work.failed_media) return 1;  // refused for another reason, such as the backup
            bad = work.failed_media;           // apply has already discarded the prepared files
        } else {
            work.discard();
        }
        if (dropped == max_dropped) {
            wlog::warn(std::format("Gave up after {} pictures in a row could not be prepared.", max_dropped + 1));
            return 1;
        }
        wlog::info("  skipping it until the next rescan");
        session.drop(*bad);
    }

    if (!apply) {
        wlog::info("preview only: wallpaper and deck state unchanged");
        return 0;
    }
    session.deck = std::move(deck);
    if (!scheduled) session.persist();
    wlog::info("applied; run --restore to put the previous wallpaper back");
    return 0;
}

// Shows one library picture now on every screen it suits. The deck is unchanged.
bool show_picture(app::DesktopWallpaper& desktop, Session& session, const fs::path& picture, app::Animator& animator) {
    const auto found = session.by_path.find(core::override_key(picture));
    if (found == session.by_path.end()) {
        wlog::warn("Cannot preview " + utf8(picture.filename()) + ": it is not in the library.");
        return false;
    }
    Preparer work(desktop, session, true);
    const auto assignments = core::ShuffledDeck::preview(found->second, work.displays());
    if (assignments.empty()) {
        wlog::warn("Cannot preview " + utf8(picture.filename()) + ": it suits none of these screens.");
        return false;
    }
    for (const auto& assignment : assignments) {
        if (!work.prepare(assignment) || work.cannot_save) {
            work.discard();
            return false;
        }
    }
    if (!work.apply(desktop, true, &animator)) return false;
    wlog::info("previewed " + utf8(picture));
    return true;
}

// Applies one library picture to a specific monitor ID or spans across all screens ("*span*").
bool assign_picture(app::DesktopWallpaper& desktop, Session& session, const fs::path& picture,
                    const std::wstring& target, app::Animator& animator) {
    const auto found = session.by_path.find(core::override_key(picture));
    if (found == session.by_path.end()) {
        wlog::warn("Cannot apply " + utf8(picture.filename()) + ": it is not in the library.");
        return false;
    }
    const auto& item = found->second;
    Preparer work(desktop, session, true);
    const auto displays = work.displays();
    core::DeckAssignment assignment;
    assignment.image = item.image.path;
    if (target == L"*span*") {
        if (displays.empty()) {
            wlog::warn("Cannot span " + utf8(picture.filename()) + ": no displays detected.");
            return false;
        }
        for (const auto& display : displays) assignment.display_ids.push_back(display.id);
        assignment.panoramic = true;
    } else {
        const auto display = std::find_if(displays.begin(), displays.end(),
                                          [&](const core::DisplayInfo& d) { return d.id == target; });
        if (display == displays.end()) {
            wlog::warn("Cannot apply " + utf8(picture.filename()) + ": selected display is no longer connected.");
            return false;
        }
        assignment.display_ids = {target};
        assignment.panoramic = false;
    }
    if (!work.prepare(assignment) || work.cannot_save) {
        work.discard();
        return false;
    }
    if (!work.apply(desktop, true, &animator)) return false;
    for (const auto& [id, source] : work.sources) session.deck.set_current(id, source);
    session.persist();
    wlog::info("applied " + utf8(picture) + (assignment.panoramic ? " (spanned)" : " (manual)"));
    return true;
}

// The picture in `showing` that goes across all the screens, if every screen has the same one.
const core::DeckItem* spanning_item(const Session& session, const std::vector<app::Monitor>& monitors,
                                    const PictureMap& showing) {
    if (monitors.size() < 2) return nullptr;
    const core::DeckItem* shared = nullptr;
    for (const auto& monitor : monitors) {
        const auto shown = showing.find(monitor.id);
        if (shown == showing.end()) return nullptr;
        const auto found = session.by_path.find(core::override_key(shown->second));
        if (found == session.by_path.end() || (shared && shared != &found->second)) return nullptr;
        shared = &found->second;
    }
    return core::ShuffledDeck::panoramic(*shared) ? shared : nullptr;
}

std::vector<app::Animator::Assignment> play_across(const fs::path& media, const std::vector<app::Monitor>& monitors,
                                                   int gap) {
    std::vector<app::Animator::Assignment> result;
    for (const auto& monitor : monitors) result.push_back({monitor.id, monitor.rect, media, true, gap});
    return result;
}

// Re-renders the currently displayed wallpaper(s) after config/overrides reload.
bool reapply_current(app::DesktopWallpaper& desktop, Session& session, app::Animator& animator) {
    if (session.showing.empty()) return true;
    Preparer work(desktop, session, true);
    const auto displays = work.displays();
    if (displays.empty()) return true;

    if (const auto* whole = spanning_item(session, work.monitors, session.showing)) {
        const int gap = session.config.bezel_offset_px;
        if (whole->image.animated && animator.plays_across(whole->image.path, gap)) return true;
        core::DeckAssignment assignment;
        assignment.image = whole->image.path;
        for (const auto& d : displays) assignment.display_ids.push_back(d.id);
        assignment.panoramic = true;
        if (!work.prepare(assignment) || work.cannot_save) {
            work.discard();
            return false;
        }
        return work.apply(desktop, true, &animator, false);
    }

    for (const auto& d : displays) {
        const auto showing_it = session.showing.find(d.id);
        if (showing_it == session.showing.end()) continue;
        const auto item_it = session.by_path.find(core::override_key(showing_it->second));
        if (item_it == session.by_path.end() || item_it->second.image.animated) continue;
        core::DeckAssignment assignment;
        assignment.display_ids = {d.id};
        assignment.image = item_it->second.image.path;
        assignment.panoramic = false;
        if (!work.prepare(assignment) || work.cannot_save) {
            work.discard();
            return false;
        }
    }
    if (work.prepared.empty()) return true;
    return work.apply(desktop, true, &animator, false);
}

bool has_restorable_previous(const std::vector<app::Monitor>& monitors, const Session& session) {
    if (session.before.empty()) return false;
    std::error_code ec;
    for (const auto& monitor : monitors) {
        const auto prev_src = session.before.find(monitor.id);
        if (prev_src == session.before.end()) continue;
        const auto curr_src = session.showing.find(monitor.id);
        if (curr_src != session.showing.end() && curr_src->second == prev_src->second) continue;

        const auto prev_file = session.before_files.find(monitor.id);
        if (prev_file != session.before_files.end() && fs::is_regular_file(prev_file->second, ec)) return true;

        const auto item_it = session.by_path.find(core::override_key(prev_src->second));
        if (item_it != session.by_path.end() && item_it->second.image.animated &&
            fs::is_regular_file(prev_src->second, ec))
            return true;
    }
    return false;
}

// Puts back the pictures shown before the last change. One step only; the deck is not rewound.
bool show_previous(app::DesktopWallpaper& desktop, Session& session, app::Animator& animator) {
    if (session.before.empty()) {
        wlog::warn("There is no earlier picture to go back to.");
        return false;
    }
    std::vector<std::pair<std::wstring, fs::path>> earlier_static;
    std::vector<app::Animator::Assignment> earlier_anim;
    std::error_code ec;
    const auto monitors = desktop.monitors();
    auto pictures = session.showing;  // as it will be afterwards
    for (const auto& monitor : monitors) {
        const auto prev_src = session.before.find(monitor.id);
        if (prev_src == session.before.end()) continue;
        const auto curr_src = session.showing.find(monitor.id);
        if (curr_src != session.showing.end() && curr_src->second == prev_src->second) continue;

        const auto prev_file = session.before_files.find(monitor.id);
        if (prev_file != session.before_files.end() && fs::is_regular_file(prev_file->second, ec)) {
            earlier_static.emplace_back(monitor.id, prev_file->second);
            pictures[monitor.id] = prev_src->second;
            continue;
        }
        const auto item_it = session.by_path.find(core::override_key(prev_src->second));
        if (item_it != session.by_path.end() && item_it->second.image.animated &&
            fs::is_regular_file(prev_src->second, ec)) {
            earlier_anim.push_back({monitor.id, monitor.rect, prev_src->second});
            pictures[monitor.id] = prev_src->second;
        }
    }
    // One that went across all the screens goes across them again, also where it is still playing.
    if (const auto* whole = spanning_item(session, monitors, pictures);
        whole && whole->image.animated && !earlier_anim.empty())
        earlier_anim = play_across(whole->image.path, monitors, session.config.bezel_offset_px);
    if (earlier_static.empty() && earlier_anim.empty()) {
        wlog::warn("There is no earlier picture to go back to.");
        return false;
    }
    if (const auto failed = animator.start_group(earlier_anim)) {
        wlog::warn("Cannot resume " + utf8(failed->filename()) + " as a wallpaper.");
        return false;
    }
    const auto record_restore = [&](const std::wstring& id) {
        for (auto [current, previous] : {std::pair{&session.showing, &session.before},
                                         std::pair{&session.showing_files, &session.before_files}}) {
            auto old = current->extract(id);
            auto restored = previous->extract(id);
            if (!restored.empty()) current->insert(std::move(restored));
            if (!old.empty()) previous->insert(std::move(old));
        }
    };
    for (const auto& moving : earlier_anim) record_restore(moving.monitor_id);
    if (!earlier_static.empty()) {
        desktop.use_fill_position();
        std::vector<std::wstring> covered;
        for (const auto& [id, file] : earlier_static) {
            desktop.set(id, file);
            covered.push_back(id);
            record_restore(id);
        }
        animator.stop(covered);
    }
    wlog::info("showing the previous pictures");
    return true;
}

constexpr UINT tray_icon_id = 32768;
bool register_tray_icon(HWND owner, UINT callback, HICON icon) {
    NOTIFYICONDATAW entry{};
    entry.cbSize = sizeof(entry);
    entry.hWnd = owner;
    entry.uID = tray_icon_id;
    entry.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    wcscpy_s(entry.szTip, L"rdWallpapers");
    entry.hIcon = icon;
    entry.uCallbackMessage = callback;
    // While Windows is starting, adding can report a failure although the icon is there.
    return Shell_NotifyIconW(NIM_ADD, &entry) || Shell_NotifyIconW(NIM_MODIFY, &entry);
}

bool remove_tray_icon(HWND owner) {
    NOTIFYICONDATAW entry{};
    entry.cbSize = sizeof(entry);
    entry.hWnd = owner;
    entry.uID = tray_icon_id;
    return Shell_NotifyIconW(NIM_DELETE, &entry) != FALSE;
}

void set_tray_tip(HWND owner, const std::wstring& text) {
    NOTIFYICONDATAW entry{};
    entry.cbSize = sizeof(entry);
    entry.hWnd = owner;
    entry.uID = tray_icon_id;
    entry.uFlags = NIF_TIP;
    wcsncpy_s(entry.szTip, text.c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &entry);
}

// Opens the settings window, which brings itself to the front when it is already open.
bool open_settings(HWND owner) {
    const auto path = exe_folder() / L"rdwallpapers-ui.exe";
    std::error_code ec;
    return fs::is_regular_file(path, ec) &&
           reinterpret_cast<INT_PTR>(
               ShellExecuteW(owner, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) > 32;
}

void show_balloon(HWND owner, const std::wstring& text) {
    NOTIFYICONDATAW entry{};
    entry.cbSize = sizeof(entry);
    entry.hWnd = owner;
    entry.uID = tray_icon_id;
    entry.uFlags = NIF_INFO;
    entry.dwInfoFlags = NIIF_WARNING;
    wcscpy_s(entry.szInfoTitle, L"rdWallpapers");
    wcsncpy_s(entry.szInfo, text.c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &entry);
}

using Clock = std::chrono::system_clock;
using core::Deadline;
constexpr UINT tray_event = WM_APP + 1;
constexpr UINT arm_event = WM_APP + 2;      // from the worker: wParam 1 = arm in lParam ms, 0 = stop
constexpr UINT balloon_event = WM_APP + 3;  // from the worker: show pending_balloon
constexpr UINT fatal_event = WM_APP + 4;    // from the worker: cannot continue
constexpr UINT game_arm_event = WM_APP + 5; // from the worker: wParam 1 = arm 2s game poll, 0 = stop
constexpr UINT tip_event = WM_APP + 6;      // from the worker: show pending_tip
constexpr UINT display_retry_event = WM_APP + 7;  // from the worker: no usable monitors yet, look again
constexpr UINT_PTR timer_id = 1;
constexpr UINT_PTR game_timer_id = 2;
constexpr UINT_PTR display_timer_id = 3;
constexpr UINT_PTR icon_timer_id = 4;
// GUID_CONSOLE_DISPLAY_STATE from winnt.h, which only declares it.
constexpr GUID kDisplayState{0x6fe69556, 0x704a, 0x47a0, {0x8f, 0x24, 0xc2, 0x8d, 0x93, 0x6f, 0xda, 0x47}};
constexpr UINT kIconRetryMs = 3000;
constexpr int kStartTries = 30;  // two seconds apart
// Windows sends several display messages while a screen connects or wakes, and can report no monitors
// in between. Wait for quiet, then look again every two seconds for about a minute.
constexpr UINT kDisplaySettleMs = 1500;
constexpr UINT kDisplayRetryMs = 2000;
constexpr int kDisplayRetries = 30;
constexpr ULONG_PTR kPreviewTag = 0x57504C31;  // "WPL1"
constexpr ULONG_PTR kAssignTag = 0x57504C32;   // "WPL2": "<monitor_id or *span*>\n<path>"
constexpr wchar_t owner_class[] = L"rdWallpapers.Daemon.Window";
enum Action : UINT { next_image = 1, settings, exit_daemon };
// wParam of "rdWallpapers.Command.v1".
enum class Command : WPARAM { previous = 1, play, pause, stop, next, reshuffle, rescan };

Deadline now_utc() { return std::chrono::floor<std::chrono::seconds>(Clock::now()); }

// The user's own clock format, for the tray tooltip.
std::wstring local_time(Deadline when) {
    const std::time_t seconds = Clock::to_time_t(when);
    std::tm local{};
    if (localtime_s(&local, &seconds) != 0) return {};
    SYSTEMTIME time{};
    time.wHour = static_cast<WORD>(local.tm_hour);
    time.wMinute = static_cast<WORD>(local.tm_min);
    wchar_t text[64]{};
    if (!GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, TIME_NOSECONDS, &time, nullptr, text, 64)) return {};
    return text;
}

const char* playback_name(core::PlaybackState state) {
    switch (state) {
    case core::PlaybackState::playing: return "playing";
    case core::PlaybackState::paused: return "paused";
    case core::PlaybackState::stopped: return "stopped";
    }
    return "stopped";
}

bool same_displays(const std::vector<core::DisplayInfo>& a, const std::vector<core::DisplayInfo>& b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (a[i].id != b[i].id || a[i].width != b[i].width || a[i].height != b[i].height || a[i].primary != b[i].primary)
            return false;
    }
    return true;
}

bool is_game_active(const core::Config& config) {
    if (!config.auto_pause_on_game) return false;
    QUERY_USER_NOTIFICATION_STATE state = QUNS_ACCEPTS_NOTIFICATIONS;
    if (SUCCEEDED(SHQueryUserNotificationState(&state))) {
        if (state == QUNS_BUSY || state == QUNS_RUNNING_D3D_FULL_SCREEN || state == QUNS_PRESENTATION_MODE)
            return true;
    }
    if (config.game_process_blacklist.empty()) return false;
    std::vector<std::wstring> targets;
    targets.reserve(config.game_process_blacklist.size());
    for (const auto& name : config.game_process_blacklist) {
        if (!name.empty()) targets.push_back(wide(name));
    }
    if (targets.empty()) return false;
    const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    bool matched = false;
    if (Process32FirstW(snap, &entry)) {
        do {
            for (const auto& target : targets) {
                if (_wcsicmp(entry.szExeFile, target.c_str()) == 0) {
                    matched = true;
                    break;
                }
            }
        } while (!matched && Process32NextW(snap, &entry));
    }
    CloseHandle(snap);
    return matched;
}

// Whether a window hides the whole wallpaper on one screen, so nobody would see it move. A maximised window
// counts although the taskbar can let a little of the wallpaper through.
bool screen_covered(const core::ScreenRect& rect) {
    struct Search {
        RECT screen;
        HMONITOR monitor;
        bool covered = false;
    };
    Search search{{rect.x, rect.y, rect.x + static_cast<LONG>(rect.width), rect.y + static_cast<LONG>(rect.height)}, nullptr};
    search.monitor = MonitorFromRect(&search.screen, MONITOR_DEFAULTTONULL);
    if (!search.monitor) return false;
    EnumWindows([](HWND window, LPARAM param) -> BOOL {
        auto& s = *reinterpret_cast<Search*>(param);
        if (!IsWindowVisible(window) || IsIconic(window)) return TRUE;
        RECT area{};
        const bool maximised = IsZoomed(window) && MonitorFromWindow(window, MONITOR_DEFAULTTONULL) == s.monitor;
        if (!maximised && (!GetWindowRect(window, &area) || area.left > s.screen.left || area.top > s.screen.top ||
                           area.right < s.screen.right || area.bottom < s.screen.bottom))
            return TRUE;
        // Not see-through overlays, windows Windows itself hides, or the desktop.
        const auto style = GetWindowLongPtrW(window, GWL_EXSTYLE);
        if (style & WS_EX_TRANSPARENT) return TRUE;
        if (style & WS_EX_LAYERED) {
            BYTE alpha = 0;
            DWORD flags = 0;
            if (!GetLayeredWindowAttributes(window, nullptr, &alpha, &flags) || (flags & LWA_COLORKEY) ||
                ((flags & LWA_ALPHA) && alpha < 255))
                return TRUE;
        }
        DWORD cloaked = 0;
        if (SUCCEEDED(DwmGetWindowAttribute(window, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) return TRUE;
        wchar_t name[64]{};
        GetClassNameW(window, name, 64);
        if (!wcscmp(name, L"Progman") || !wcscmp(name, L"WorkerW")) return TRUE;
        s.covered = true;
        return FALSE;
    }, reinterpret_cast<LPARAM>(&search));
    return search.covered;
}

bool battery_saver_on() {
    SYSTEM_POWER_STATUS power{};
    return GetSystemPowerStatus(&power) && power.SystemStatusFlag == 1;
}

// The tray thread owns the window, icon, menu and timer. One worker thread owns the session, the
// desktop calls and the deadline, and runs jobs in order, so the menu stays responsive.
struct Daemon {
    struct PrefetchedTick {
        core::ShuffledDeck next_deck;
        std::vector<std::pair<std::wstring, fs::path>> prepared;
        std::vector<app::Animator::Assignment> animated;
        PictureMap sources;
        std::vector<core::DisplayInfo> displays;
        fs::path folder;
    };

    enum class Kind {
        startup,
        clock,
        game_check,
        display_change,
        next,
        play,
        pause,
        stop,
        previous,
        reshuffle,
        rescan,
        reload,
        preview,
        assign,
        thumbs_done
    };
    struct Job {
        Kind kind;
        fs::path picture;     // preview / assign
        std::wstring target;  // assign: monitor id or "*span*"
    };

    Session& session;
    std::atomic<HWND> window{nullptr};
    UINT reload_msg{}, command_msg{}, taskbar_msg{};
    bool icon_added = false;
    bool wts_registered = false;
    std::atomic<bool> failed{false};
    std::atomic<bool> session_locked{false};
    std::atomic<bool> display_off{false};
    HPOWERNOTIFY power_notice = nullptr;
    std::atomic<bool> can_go_back{false};  // for the menu
    int display_retries = 0;               // tray thread only
    std::wstring tip = L"rdWallpapers";         // tray thread only; kept for when Explorer restarts

    std::mutex lock;
    HANDLE wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);  // a job is waiting, or stopping
    std::deque<Job> jobs;
    bool stopping = false;
    std::wstring pending_balloon;
    std::wstring pending_tip;
    std::thread worker;

    // Background thumbnail thread (keeps worker responsive during scans).
    std::mutex thumb_lock;
    std::condition_variable thumb_wake;
    std::optional<std::vector<core::LibraryItem>> pending_thumb_items;
    std::stop_source thumb_stop;
    std::stop_source scan_stop;
    std::thread thumb_worker;

    // Worker only.
    std::optional<Deadline> due;
    std::string last_problem;  // the reason last shown in a balloon; cleared by a successful change
    bool advance_on_start = false;
    bool game_deferred = false;
    bool change_when_ready = false;  // a change came due while no screen was available
    bool anim_game_paused = false;
    bool anim_paused = false;
    bool game_poll_armed = false;
    bool scanning = false;
    int start_tries = 0;
    std::optional<PrefetchedTick> prefetched;
    app::Animator animator;

    explicit Daemon(Session& owned, bool advance_immediately = false)
        : session(owned), advance_on_start(advance_immediately) {}
    ~Daemon() {
        stop_worker();
        if (wake) CloseHandle(wake);
        if (HWND h = window.load(std::memory_order_acquire)) DestroyWindow(h);
    }

    void post_window(UINT msg, WPARAM wp = 0, LPARAM lp = 0) const {
        if (HWND h = window.load(std::memory_order_acquire)) PostMessageW(h, msg, wp, lp);
    }

    // ---- tray thread ----
    void post(Kind kind, fs::path picture = {}, std::wstring target = {}) {
        {
            std::lock_guard guard(lock);
            if (stopping) return;
            // A Next, clock, game check, display change or rescan that is still waiting covers a second one.
            if ((kind == Kind::next || kind == Kind::clock || kind == Kind::game_check ||
                 kind == Kind::display_change || kind == Kind::rescan || kind == Kind::thumbs_done) &&
                std::any_of(jobs.begin(), jobs.end(), [&](const Job& job) { return job.kind == kind; }))
                return;
            jobs.push_back({kind, std::move(picture), std::move(target)});
        }
        SetEvent(wake);
    }
    void enqueue_thumbnails(const std::vector<core::LibraryItem>& items) {
        {
            std::lock_guard guard(thumb_lock);
            if (thumb_stop.stop_requested()) return;
            pending_thumb_items = items;
        }
        thumb_wake.notify_one();
    }
    void run_thumb_worker() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        for (;;) {
            std::vector<core::LibraryItem> batch;
            {
                std::unique_lock guard(thumb_lock);
                thumb_wake.wait(guard, [&] { return thumb_stop.stop_requested() || pending_thumb_items.has_value(); });
                if (thumb_stop.stop_requested()) return;
                batch = std::move(*pending_thumb_items);
                pending_thumb_items.reset();
            }
            try {
                const auto thumbs =
                    core::update_thumbnails(batch, session.data / "cache" / "thumbs", core::Colour{0x24, 0x17, 0x31},
                                            thumb_stop.get_token(), [this] { post(Kind::thumbs_done); });
                if (thumbs.made || thumbs.failed || thumbs.deleted) {
                    wlog::info(std::format("thumbnails: {} made, {} failed, {} removed", thumbs.made, thumbs.failed,
                                           thumbs.deleted));
                }
                if (thumbs.made > 0 || thumbs.deleted > 0) {
                    post(Kind::thumbs_done);
                }
            } catch (const std::exception& e) {
                wlog::warn(std::string("Background thumbnails failed: ") + e.what());
            }
        }
    }
    void stop_worker() {
        {
            std::lock_guard guard(thumb_lock);
            thumb_stop.request_stop();  // ends a batch after the pictures in hand
            pending_thumb_items.reset();
        }
        thumb_wake.notify_one();
        scan_stop.request_stop();
        {
            std::lock_guard guard(lock);
            stopping = true;
        }
        SetEvent(wake);
        if (worker.joinable()) worker.join();  // lets a change in progress finish
        if (thumb_worker.joinable()) thumb_worker.join();
    }
    void add_icon() {
        HICON icon = static_cast<HICON>(LoadImageW(
            GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1), IMAGE_ICON,
            GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON),
            LR_DEFAULTCOLOR | LR_SHARED));
        if (!icon) icon = LoadIconW(nullptr, IDI_APPLICATION);
        icon_added = register_tray_icon(window.load(std::memory_order_acquire), tray_event, icon);
        if (!icon_added) {  // the taskbar is not ready yet, which is common just after signing in
            SetTimer(window, icon_timer_id, kIconRetryMs, nullptr);
            return;
        }
        set_tray_tip(window.load(std::memory_order_acquire), tip);
    }
    void menu() {
        HMENU popup = CreatePopupMenu();
        if (!popup) return;
        AppendMenuW(popup, MF_STRING, settings, L"Open rdWallpapers");
        SetMenuDefaultItem(popup, settings, FALSE);
        AppendMenuW(popup, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(popup, MF_STRING, next_image, L"Next picture");
        AppendMenuW(popup, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(popup, MF_STRING, exit_daemon, L"Exit");
        POINT at{};
        GetCursorPos(&at);
        SetForegroundWindow(window);
        const UINT selection = TrackPopupMenu(popup, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON,
                                              at.x, at.y, 0, window, nullptr);
        DestroyMenu(popup);
        PostMessageW(window, WM_NULL, 0, 0);
        if (selection) PostMessageW(window, WM_COMMAND, selection, 0);
    }
    void command(UINT id) {
        switch (id) {
        case next_image: post(Kind::next); break;
        case settings:
            if (!open_settings(window))
                MessageBoxW(window, L"Part of rdWallpapers is missing. Install it again.", L"rdWallpapers", MB_OK);
            break;
        case exit_daemon: PostMessageW(window, WM_CLOSE, 0, 0); break;
        }
    }
    void remote(WPARAM code) {
        switch (static_cast<Command>(code)) {
        case Command::previous: post(Kind::previous); break;
        case Command::play: post(Kind::play); break;
        case Command::pause: post(Kind::pause); break;
        case Command::stop: post(Kind::stop); break;
        case Command::next: post(Kind::next); break;
        case Command::reshuffle: post(Kind::reshuffle); break;
        case Command::rescan: post(Kind::rescan); break;
        default: wlog::warn(std::format("Unknown command {} from the settings window", code));
        }
    }
    void arm(WPARAM on, LPARAM ms) {
        KillTimer(window, timer_id);
        if (!on) return;
        if (!SetTimer(window, timer_id, static_cast<UINT>(ms), nullptr)) {
            wlog::warn("Cannot arm the wallpaper timer");
        }
    }
    void arm_game_poll(WPARAM on) {
        KillTimer(window, game_timer_id);
        if (!on) return;
        SetTimer(window, game_timer_id, 2000, nullptr);
    }

    void arm_display(UINT ms) {
        // SetTimer with the same id starts the wait again, so a burst of messages is handled once.
        if (!SetTimer(window, display_timer_id, ms, nullptr)) post(Kind::display_change);
    }
    void displays_changed() {
        display_retries = 0;
        arm_display(kDisplaySettleMs);
    }

    // ---- worker thread ----
    bool playing() const { return session.runtime.playback == core::PlaybackState::playing; }
    void fresh() {
        due = core::next_deadline(session.runtime.playback, now_utc(), session.config.interval_seconds);
        session.runtime.next_change_utc = due ? std::optional{core::format_deadline(*due)} : std::nullopt;
    }
    void set_playback(core::PlaybackState state) {
        if (session.runtime.playback == state) return;
        session.runtime.playback = state;
        fresh();
        session.persist();
    }
    void request_timer() {
        LPARAM ms = 0;
        const bool on = playing() && due;
        if (on) {
            if (game_deferred) {
                ms = 30000;
            } else {
                const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(*due - Clock::now()).count();
                ms = static_cast<LPARAM>(std::clamp<long long>(left, 1, USER_TIMER_MAXIMUM));
            }
        }
        post_window(arm_event, on ? 1 : 0, ms);
    }
    void describe() {
        std::wstring text = L"rdWallpapers\n";
        if (!playing()) {
            text += L"Your wallpaper stays as it is";
        } else if (game_deferred) {
            text += L"Waiting for a full-screen app to close";
        } else if (const auto at = due ? local_time(*due) : std::wstring{}; !at.empty()) {
            text += L"Next picture at " + at;
        } else {
            text += L"Slideshow is on";
        }
        {
            std::lock_guard guard(lock);
            if (text == pending_tip) return;
            pending_tip = std::move(text);
        }
        post_window(tip_event);
    }
    // Runs one step, reporting a failure instead of letting it end the daemon.
    template <typename Step>
    static bool attempt(const char* what, Step step) {
        try {
            step();
            return true;
        } catch (const std::exception& e) {
            wlog::warn(std::string(what) + " failed: " + e.what());
            return false;
        }
    }
    void problem(std::string reason, bool asked) {
        if (reason.empty()) reason = "The wallpaper was not changed.";
        // A scheduled tick repeats a known reason quietly; a request always answers.
        if (!asked && reason == last_problem) return;
        last_problem = reason;
        {
            std::lock_guard guard(lock);
            pending_balloon = wide(reason);
        }
        post_window(balloon_event, 0, 0);
    }
    // Runs a wallpaper change and reports a refusal.
    template <typename Change>
    void change(bool asked, Change step) {
        wlog::take_warning();
        bool applied = false;
        attempt("Wallpaper change", [&] { applied = step(); });
        if (applied) last_problem.clear();
        else problem(wlog::take_warning(), asked);
    }
    void clear_prefetch() {
        if (!prefetched) return;
        std::error_code ignored;
        for (const auto& [id, file] : prefetched->prepared) {
            const auto showing = session.showing_files.find(id);
            if (showing != session.showing_files.end() && showing->second == file) continue;
            fs::remove(file, ignored);
        }
        prefetched.reset();
    }
    bool sync_animator_pause() {
        const auto ended = animator.reap_finished();
        if (!ended.empty()) {
            problem("Animated wallpaper stopped playing: " + utf8(ended.front().filename()), false);
        }
        if (!animator.any_active()) {
            anim_game_paused = false;
            anim_paused = false;
            return !ended.empty();
        }
        const bool locked = session_locked.load(std::memory_order_acquire) ||
                            display_off.load(std::memory_order_acquire);
        // Turning the slideshow off keeps the pictures on screen, so a moving one keeps moving.
        const bool game = !locked && is_game_active(session.config);
        const bool should_pause = locked || game || battery_saver_on();
        if (game != anim_game_paused) {
            anim_game_paused = game;
            wlog::info(game ? "paused animated wallpaper: fullscreen app/game active"
                            : "resumed animated wallpaper: fullscreen app/game ended");
        }
        if (should_pause != anim_paused) {
            anim_paused = should_pause;
            if (!game && locked) {
                wlog::info("paused animated wallpaper: locked or screen off");
            } else if (!should_pause && !game) {
                wlog::info("resumed animated wallpaper");
            }
        }
        if (should_pause) animator.set_paused(true);
        else animator.resume_visible(screen_covered);
        return !ended.empty();
    }
    bool try_apply_prefetch(app::DesktopWallpaper& desktop) {
        if (!prefetched) return false;
        std::vector<core::DisplayInfo> current_displays;
        for (const auto& m : desktop.monitors())
            current_displays.push_back({m.id, m.rect.width, m.rect.height, m.primary()});
        std::error_code ec;
        bool valid = (!prefetched->prepared.empty() || !prefetched->animated.empty()) &&
                     same_displays(current_displays, prefetched->displays);
        for (const auto& [id, file] : prefetched->prepared) {
            if (!valid) break;
            if (!fs::is_regular_file(file, ec)) valid = false;
        }
        for (const auto& moving : prefetched->animated) {
            if (!valid) break;
            if (!fs::is_regular_file(moving.media, ec)) valid = false;
        }
        if (!valid) {
            clear_prefetch();
            return false;
        }
        if (!keep_backup(desktop, session.data / "wallpaper_backup.json", true)) {
            clear_prefetch();
            return false;
        }
        if (const auto failed = animator.start_group(prefetched->animated)) {
            wlog::warn("Cannot play " + utf8(failed->filename()) + " as a wallpaper.");
            clear_prefetch();
            wlog::info("  skipping it until the next rescan");
            session.drop(*failed);
            return false;
        }
        if (!prefetched->prepared.empty()) {
            desktop.use_fill_position();
            std::vector<std::wstring> covered;
            for (const auto& [id, file] : prefetched->prepared) {
                desktop.set(id, file);
                covered.push_back(id);
            }
            animator.stop(covered);
            for (const auto& [id, file] : prefetched->prepared)
                core::prune_cache(prefetched->folder, core::cache_prefix(id), 3);
        }
        session.before = session.showing;
        session.before_files = session.showing_files;
        for (const auto& [id, source] : prefetched->sources) session.showing[id] = source;
        for (const auto& [id, file] : prefetched->prepared) session.showing_files[id] = file;
        for (const auto& moving : prefetched->animated) session.showing_files.erase(moving.monitor_id);
        session.deck = std::move(prefetched->next_deck);
        prefetched.reset();
        wlog::info("applied prefetched wallpaper");
        return true;
    }
    void prefetch_next(app::DesktopWallpaper& desktop) {
        if (prefetched || session.by_path.empty() || session.deck.cycle_complete()) return;
        if (is_game_active(session.config)) return;
        {
            std::lock_guard guard(lock);
            if (stopping || !jobs.empty()) return;
        }
        Preparer work(desktop, session, true);
        const auto displays = work.displays();
        constexpr int max_dropped = 5;
        auto deck = session.deck;
        for (int dropped = 0;; ++dropped) {
            deck = session.deck;
            const auto assignments = deck.next(displays);
            if (assignments.empty()) return;
            std::optional<fs::path> bad;
            for (const auto& assignment : assignments) {
                if (!work.prepare(assignment)) {
                    bad = assignment.image;
                    break;
                }
            }
            if (work.cannot_save) {
                work.discard();
                return;
            }
            if (!bad) break;
            work.discard();
            if (dropped == max_dropped) return;
            session.drop(*bad);
        }
        prefetched = PrefetchedTick{std::move(deck), std::move(work.prepared), std::move(work.animated),
                                    std::move(work.sources), displays, work.folder};
    }
    void advance(app::DesktopWallpaper& desktop, bool asked) {
        if (!asked && !session.has_slideshow_pictures()) {  // nothing to do, and not a problem
            fresh();
            attempt("Saving deck state", [&] { session.persist(); });
            return;
        }
        // Screens can be missing while they wake; display_change makes the change once they are back.
        // The new deadline keeps the old one from firing in a tight loop meanwhile.
        bool ready = false;
        attempt("Reading displays", [&] { ready = !desktop.monitors().empty(); });
        change_when_ready = !ready;
        if (!ready) {
            fresh();
            attempt("Saving deck state", [&] { session.persist(); });
            return;
        }
        // A damaged settings file keeps the library already loaded.
        if (session.deck.cycle_complete()) {
            clear_prefetch();
            bool scanned = false;
            attempt("Rescan", [&] { scanned = session.refresh(true, /*generate_thumbnails=*/false); });
            if (scanned) enqueue_thumbnails(session.scanned_items);
        }
        change(asked, [&] {
            if (try_apply_prefetch(desktop)) return true;
            return tick(desktop, true, true, session, true, &animator) == 0;
        });
        // Start the interval after rendering. Persist the deck and deadline together;
        // a failed/empty tick must not retrigger the old deadline in a tight loop.
        fresh();
        attempt("Saving deck state", [&] { session.persist(); });
    }
    void restart_animations(app::DesktopWallpaper& desktop) {
        std::error_code ec;
        const auto monitors = desktop.monitors();
        if (const auto* whole = spanning_item(session, monitors, session.showing);
            whole && whole->image.animated && fs::is_regular_file(whole->image.path, ec)) {
            if (animator.start_group(play_across(whole->image.path, monitors, session.config.bezel_offset_px)))
                problem("Cannot resume animated wallpaper " + utf8(whole->image.path.filename()), false);
            return;
        }
        for (const auto& monitor : monitors) {
            const auto it = session.showing.find(monitor.id);
            if (it == session.showing.end()) continue;
            const auto item_it = session.by_path.find(core::override_key(it->second));
            if (item_it != session.by_path.end() && item_it->second.image.animated &&
                fs::is_regular_file(it->second, ec)) {
                if (animator.start_group({{monitor.id, monitor.rect, it->second}}))
                    problem("Cannot resume animated wallpaper " + utf8(it->second.filename()), false);
            }
        }
    }
    void run_job(const Job& job, app::DesktopWallpaper& desktop) {
        switch (job.kind) {
        case Kind::startup:
            if (session.set_damaged_aside())
                problem("Your settings were damaged, so rdWallpapers started with fresh ones. The old file was kept.", true);
            session.start(/*generate_thumbnails=*/false, /*recover=*/true);
            enqueue_thumbnails(session.scanned_items);
            for (const auto& monitor : desktop.monitors()) {
                if (const auto shown = session.deck.current_on(monitor.id)) session.showing[monitor.id] = *shown;
            }
            if (advance_on_start) {
                advance(desktop, true);
            } else {
                bool advanced = false;
                if (playing()) {
                    attempt("Reading the next change time",
                            [&] { due = core::parse_deadline(session.runtime.next_change_utc); });
                    if (!due) { fresh(); session.persist(); }
                    if ((due && *due <= now_utc()) || (session.showing.empty() && session.has_slideshow_pictures())) {
                        if (is_game_active(session.config)) {
                            game_deferred = true;
                            wlog::info("deferred startup wallpaper change while fullscreen app/game is active");
                        } else {
                            advance(desktop, false);
                            advanced = true;
                        }
                    }
                }
                if (!advanced) {
                    restart_animations(desktop);
                    // Uninstalling puts the old wallpaper back and removes its record. Installed again with the
                    // settings kept, the desktop no longer has the pictures this remembers, so set them again.
                    std::error_code ec;
                    if (!session.showing.empty() && !fs::exists(session.data / "wallpaper_backup.json", ec))
                        change(false, [&] { return reapply_current(desktop, session, animator); });
                }
            }
            break;
        case Kind::clock:
            if (playing() && due && (game_deferred || *due <= now_utc())) {
                if (is_game_active(session.config)) {
                    if (!game_deferred)
                        wlog::info("deferred scheduled wallpaper change while fullscreen app/game is active");
                    game_deferred = true;
                } else {
                    game_deferred = false;
                    advance(desktop, false);
                }
            }
            break;
        case Kind::game_check:
            break;
        case Kind::display_change: {
            const auto monitors = desktop.monitors();
            if (monitors.empty()) break;  // write_status asks to look again
            clear_prefetch();
            animator.stop_all();
            // A screen that came back keeps its picture. A new one gets a picture now, by moving every
            // screen on together.
            for (const auto& monitor : monitors) {
                if (session.showing.contains(monitor.id)) continue;
                if (const auto shown = session.deck.current_on(monitor.id)) session.showing[monitor.id] = *shown;
            }
            const bool new_screen = std::any_of(monitors.begin(), monitors.end(), [&](const app::Monitor& monitor) {
                return !session.showing.contains(monitor.id);
            });
            if ((new_screen || change_when_ready) && playing() && session.has_slideshow_pictures() && !is_game_active(session.config)) {
                game_deferred = false;
                advance(desktop, false);
                if (!animator.any_active()) restart_animations(desktop);  // the change may have failed
                break;
            }
            restart_animations(desktop);
            if (!session.showing.empty()) {
                change(false, [&] { return reapply_current(desktop, session, animator); });
            }
            break;
        }
        case Kind::next:
            game_deferred = false;
            advance(desktop, true);
            break;
        case Kind::play:
            game_deferred = false;
            set_playback(core::PlaybackState::playing);
            break;
        case Kind::pause:
            game_deferred = false;
            if (playing()) set_playback(core::PlaybackState::paused);
            break;
        case Kind::stop:
            game_deferred = false;
            set_playback(core::PlaybackState::stopped);
            break;
        case Kind::previous: change(true, [&] { return show_previous(desktop, session, animator); }); break;
        case Kind::reshuffle:
            clear_prefetch();
            session.deck.reshuffle();
            session.persist();
            break;
        case Kind::rescan:
        case Kind::reload: {
            clear_prefetch();
            const auto old_interval = session.config.interval_seconds;
            const auto old_bezel = session.config.bezel_offset_px;
            const auto old_default_border = session.config.default_border_preset;
            const auto old_border_presets = session.config.border_presets;
            struct ShownVisual {
                std::optional<std::string> fit_mode;
                std::optional<std::string> border_preset;
                bool allow_sub1440p_on_4k = false;
                bool force_panoramic = false;
                std::optional<bool> span_both_screens;
                double offset_x = 0.0;
                double offset_y = 0.0;
                bool operator==(const ShownVisual&) const = default;
            };
            auto snapshot_shown = [&]() {
                std::map<std::wstring, ShownVisual> snap;
                for (const auto& [id, src] : session.showing) {
                    const auto it = session.by_path.find(core::override_key(src));
                    if (it == session.by_path.end()) continue;
                    const auto& item = it->second;
                    snap[id] = {item.fit_mode, item.border_preset, item.allow_sub1440p_on_4k,
                                item.force_panoramic, item.span_both_screens, item.offset_x, item.offset_y};
                }
                return snap;
            };
            const auto old_shown_visual = snapshot_shown();
            const bool rescan = job.kind == Kind::rescan;
            bool scanned = false;
            if (!attempt(rescan ? "Rescan" : "Reload",
                         [&] { scanned = session.refresh(rescan, /*generate_thumbnails=*/false); }))
                break;
            if (scanned) enqueue_thumbnails(session.scanned_items);
            if (playing() && session.showing.empty() && session.has_slideshow_pictures()) {
                game_deferred = is_game_active(session.config);
                if (!game_deferred) {
                    advance(desktop, false);
                    break;
                }
            }
            if (old_interval != session.config.interval_seconds) fresh();
            const bool visual_changed =
                old_bezel != session.config.bezel_offset_px ||
                old_default_border != session.config.default_border_preset ||
                old_border_presets != session.config.border_presets ||
                old_shown_visual != snapshot_shown();
            if (!rescan && visual_changed && !session.showing.empty()) {
                change(true, [&] { return reapply_current(desktop, session, animator); });
            }
            session.persist();
            break;
        }
        case Kind::thumbs_done:
            ++session.library_revision;
            break;
        case Kind::preview:
            clear_prefetch();
            // Read the override the settings window has just saved without rescanning the whole library.
            if (!attempt("Reload", [&] { session.refresh(false, /*generate_thumbnails=*/false); })) break;
            if (!session.by_path.contains(core::override_key(job.picture))) {
                bool scanned = false;
                if (!attempt("Rescan", [&] { scanned = session.refresh(true, /*generate_thumbnails=*/false); })) break;
                if (scanned) enqueue_thumbnails(session.scanned_items);
            }
            change(true, [&] { return show_picture(desktop, session, job.picture, animator); });
            break;
        case Kind::assign:
            clear_prefetch();
            if (!attempt("Reload", [&] { session.refresh(false, /*generate_thumbnails=*/false); })) break;
            if (!session.by_path.contains(core::override_key(job.picture))) {
                bool scanned = false;
                if (!attempt("Rescan", [&] { scanned = session.refresh(true, /*generate_thumbnails=*/false); })) break;
                if (scanned) enqueue_thumbnails(session.scanned_items);
            }
            change(true, [&] { return assign_picture(desktop, session, job.picture, job.target, animator); });
            break;
        }
    }
    // data\status.json for the settings window.
    void write_status(app::DesktopWallpaper& desktop) {
        const auto monitors = desktop.monitors();
        if (monitors.empty()) post_window(display_retry_event);
        can_go_back = has_restorable_previous(monitors, session);
        nlohmann::json status = {
            {"version", 1},
            {"pid", GetCurrentProcessId()},
            {"library_revision", session.library_revision},
            {"updated_utc", core::format_deadline(now_utc())},
            {"state", playback_name(session.runtime.playback)},
            {"next_change_utc", session.runtime.next_change_utc ? nlohmann::json(*session.runtime.next_change_utc)
                                                                 : nlohmann::json(nullptr)},
            {"interval_seconds", session.config.interval_seconds},
            {"can_go_back", can_go_back.load()},
            {"scanning", scanning},
            {"cloud_only", session.cloud_only},
            {"unreadable", session.unreadable},
            {"last_problem", last_problem.empty() ? nlohmann::json(nullptr) : nlohmann::json(last_problem)},
            {"monitors", nlohmann::json::array()},
        };
        for (const auto& monitor : monitors) {
            const auto shown = session.showing.find(monitor.id);
            const unsigned hz = refresh_rate(monitor.rect);
            status["monitors"].push_back({
                {"id", utf8(monitor.id)},
                {"x", monitor.rect.x},
                {"y", monitor.rect.y},
                {"width", monitor.rect.width},
                {"height", monitor.rect.height},
                {"primary", monitor.primary()},
                {"refresh_hz", hz ? nlohmann::json(hz) : nlohmann::json(nullptr)},
                {"picture", shown != session.showing.end() ? nlohmann::json(utf8(shown->second)) : nlohmann::json(nullptr)},
            });
        }
        if (const auto error = core::replace_file(session.data / "status.json", status.dump(2) + "\n"))
            wlog::warn("status.json: " + *error);
    }
    // Windows sends messages to a thread that uses COM like this one, and some programs wait for the answer.
    void wait_for_wake(DWORD milliseconds) const {
        MsgWaitForMultipleObjectsEx(1, &wake, milliseconds, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    void work() {
        try {
            if (!wake) throw std::runtime_error("Cannot create the worker's event");
            const core::wic::ComScope com(COINIT_APARTMENTTHREADED);
            if (!com.usable()) throw std::runtime_error("Cannot start COM on the worker thread");
            // Made again for each job, because Windows' side of it ends when Explorer restarts.
            std::optional<app::DesktopWallpaper> desktop;
            session.stop = scan_stop.get_token();
            session.on_scan = [&](bool on) {
                scanning = on;
                if (on && desktop) attempt("Writing status", [&] { write_status(*desktop); });
            };
            for (;;) {
                Job job;
                {
                    std::unique_lock guard(lock);
                    while (!stopping && jobs.empty()) {
                        guard.unlock();
                        wait_for_wake(INFINITE);
                        guard.lock();
                    }
                    if (stopping) {
                        guard.unlock();
                        animator.stop_all();
                        clear_prefetch();
                        return;
                    }
                    job = std::move(jobs.front());
                    jobs.pop_front();
                }
                try {
                    if (job.kind != Kind::game_check || !desktop) {
                        desktop.reset();
                        desktop.emplace();
                    }
                    run_job(job, *desktop);
                } catch (const std::exception& e) {
                    if (scan_stop.stop_requested()) continue;
                    wlog::warn(std::string("Daemon error: ") + e.what());
                    if (job.kind == Kind::startup) {
                        // Just after signing in, the desktop may not be ready yet.
                        if (++start_tries >= kStartTries) throw;
                        const ULONGLONG until = GetTickCount64() + 2000;
                        std::unique_lock guard(lock);
                        for (ULONGLONG now = GetTickCount64(); !stopping && now < until; now = GetTickCount64()) {
                            guard.unlock();
                            wait_for_wake(static_cast<DWORD>(until - now));
                            guard.lock();
                        }
                        jobs.push_front(job);
                        continue;
                    }
                    if (job.kind == Kind::display_change) post_window(display_retry_event);
                }
                if (!desktop) {
                    // The change in hand was lost; try again shortly instead of at once.
                    if (playing() && due && *due <= now_utc()) due = now_utc() + std::chrono::seconds(30);
                    request_timer();
                    continue;
                }
                const bool player_ended = sync_animator_pause();
                const bool anim_active = animator.any_active();
                if (anim_active != game_poll_armed) {
                    game_poll_armed = anim_active;
                    post_window(game_arm_event, anim_active ? 1 : 0, 0);
                }
                if (job.kind != Kind::game_check) {
                    request_timer();
                    describe();
                    attempt("Writing status", [&] { write_status(*desktop); });
                    attempt("Prefetching next wallpaper", [&] { prefetch_next(*desktop); });
                } else if (player_ended) {
                    attempt("Writing status", [&] { write_status(*desktop); });
                }
            }
        } catch (const std::exception& e) {
            wlog::warn(std::string("Daemon stopped: ") + e.what());
            post_window(fatal_event, 0, 0);
        }
    }

    // ---- window ----
    static LRESULT CALLBACK proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept {
        if (msg == WM_NCCREATE) {
            auto* d = static_cast<Daemon*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
            d->window.store(hwnd, std::memory_order_release);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(d));
        }
        auto* d = reinterpret_cast<Daemon*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (!d) return DefWindowProcW(hwnd, msg, wp, lp);
        try {
            if (msg == d->taskbar_msg) { d->add_icon(); d->displays_changed(); return 0; }
            if (msg == d->reload_msg) { d->post(Kind::reload); return 0; }
            if (msg == d->command_msg) { d->remote(wp); return 0; }
            switch (msg) {
            case tray_event:
                if (wp != tray_icon_id) return 0;
                if (lp == WM_LBUTTONUP) d->command(settings);
                else if (lp == WM_RBUTTONUP || lp == WM_CONTEXTMENU) d->menu();
                return 0;
            case arm_event: d->arm(wp, lp); return 0;
            case game_arm_event: d->arm_game_poll(wp); return 0;
            case balloon_event: {
                std::wstring text;
                {
                    std::lock_guard guard(d->lock);
                    text = std::exchange(d->pending_balloon, {});
                }
                if (!text.empty()) show_balloon(hwnd, text);
                return 0;
            }
            case tip_event: {
                {
                    std::lock_guard guard(d->lock);
                    d->tip = d->pending_tip;
                }
                set_tray_tip(hwnd, d->tip);
                return 0;
            }
            case display_retry_event:
                if (d->display_retries < kDisplayRetries) {
                    ++d->display_retries;
                    d->arm_display(kDisplayRetryMs);
                }
                return 0;
            case fatal_event: d->failed = true; DestroyWindow(hwnd); return 0;
            case WM_COPYDATA: {
                const auto* data = reinterpret_cast<const COPYDATASTRUCT*>(lp);
                if (!data || !data->lpData || data->cbData % sizeof(wchar_t) != 0 ||
                    data->cbData == 0 || data->cbData > 32768 * sizeof(wchar_t))
                    return FALSE;
                std::wstring payload(static_cast<const wchar_t*>(data->lpData), data->cbData / sizeof(wchar_t));
                while (!payload.empty() && payload.back() == L'\0') payload.pop_back();
                if (payload.empty()) return FALSE;
                if (data->dwData == kPreviewTag) {
                    d->post(Kind::preview, fs::path(payload));
                    return TRUE;
                }
                if (data->dwData == kAssignTag) {
                    const auto sep = payload.find(L'\n');
                    if (sep == std::wstring::npos || sep == 0 || sep + 1 >= payload.size()) return FALSE;
                    d->post(Kind::assign, fs::path(payload.substr(sep + 1)), payload.substr(0, sep));
                    return TRUE;
                }
                return FALSE;
            }
            case WM_COMMAND: d->command(LOWORD(wp)); return 0;
            case WM_TIMER:
                // SetTimer repeats, so stop it until the worker asks again.
                if (wp == timer_id) { KillTimer(hwnd, timer_id); d->post(Kind::clock); }
                else if (wp == game_timer_id) { d->post(Kind::game_check); }
                else if (wp == icon_timer_id) { KillTimer(hwnd, icon_timer_id); if (!d->icon_added) d->add_icon(); }
                else if (wp == display_timer_id) { KillTimer(hwnd, display_timer_id); d->post(Kind::display_change); }
                return 0;
            case WM_TIMECHANGE: d->post(Kind::clock); return 0;
            case WM_DISPLAYCHANGE: d->displays_changed(); return 0;
            case WM_POWERBROADCAST:
                if (wp == PBT_APMRESUMEAUTOMATIC) d->post(Kind::clock);
                if (wp == PBT_POWERSETTINGCHANGE && lp) {
                    const auto* setting = reinterpret_cast<const POWERBROADCAST_SETTING*>(lp);
                    if (IsEqualGUID(setting->PowerSetting, kDisplayState) && setting->DataLength >= 1) {
                        d->display_off.store(setting->Data[0] == 0, std::memory_order_release);  // 0 = off
                        d->post(Kind::game_check);
                    }
                }
                return TRUE;
            case WM_WTSSESSION_CHANGE:
                if (wp == WTS_SESSION_LOCK) {
                    d->session_locked.store(true, std::memory_order_release);
                    d->post(Kind::game_check);
                } else if (wp == WTS_SESSION_UNLOCK) {
                    d->session_locked.store(false, std::memory_order_release);
                    d->post(Kind::game_check);
                }
                return 0;
            case WM_ENDSESSION:
                if (wp != FALSE) {
                    KillTimer(hwnd, timer_id);
                    KillTimer(hwnd, game_timer_id);
                    KillTimer(hwnd, display_timer_id);
                    if (d->wts_registered) {
                        WTSUnRegisterSessionNotification(hwnd);
                        d->wts_registered = false;
                    }
                    d->stop_worker();
                    if (d->icon_added) {
                        remove_tray_icon(hwnd);
                        d->icon_added = false;
                    }
                }
                return 0;
            case WM_CLOSE: DestroyWindow(hwnd); return 0;
            case WM_DESTROY:
                KillTimer(hwnd, timer_id);
                KillTimer(hwnd, game_timer_id);
                KillTimer(hwnd, display_timer_id);
                if (d->wts_registered) {
                    WTSUnRegisterSessionNotification(hwnd);
                    d->wts_registered = false;
                }
                if (d->power_notice) UnregisterPowerSettingNotification(d->power_notice);
                if (d->icon_added) remove_tray_icon(hwnd);
                PostQuitMessage(d->failed ? 1 : 0); return 0;
            case WM_NCDESTROY:
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0); d->window.store(nullptr, std::memory_order_release); break;
            }
        } catch (const std::exception& e) {
            wlog::warn(std::string("Daemon error: ") + e.what());
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    int run() {
        reload_msg = RegisterWindowMessageW(L"rdWallpapers.Reload.v1");
        command_msg = RegisterWindowMessageW(L"rdWallpapers.Command.v1");
        taskbar_msg = RegisterWindowMessageW(L"TaskbarCreated");
        if (!reload_msg || !command_msg || !taskbar_msg) throw std::runtime_error("Cannot register daemon messages");
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(WNDCLASSEXW);
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = owner_class;
        wc.lpfnWndProc = proc;
        wc.hIcon = static_cast<HICON>(LoadImageW(
            wc.hInstance, MAKEINTRESOURCEW(1), IMAGE_ICON,
            GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON),
            LR_DEFAULTCOLOR | LR_SHARED));
        wc.hIconSm = static_cast<HICON>(LoadImageW(
            wc.hInstance, MAKEINTRESOURCEW(1), IMAGE_ICON,
            GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON),
            LR_DEFAULTCOLOR | LR_SHARED));
        if (!RegisterClassExW(&wc)) throw std::runtime_error("Cannot register daemon window class");
        HWND created = CreateWindowExW(WS_EX_TOOLWINDOW, owner_class, L"rdWallpapers", WS_POPUP, 0, 0, 0, 0,
                                       nullptr, nullptr, wc.hInstance, this);
        if (!created)
            throw std::runtime_error("Cannot create daemon window");
        wts_registered = WTSRegisterSessionNotification(created, NOTIFY_FOR_THIS_SESSION) != FALSE;
        power_notice = RegisterPowerSettingNotification(created, &kDisplayState, DEVICE_NOTIFY_WINDOW_HANDLE);
        add_icon();
        jobs.push_back({Kind::startup, {}});
        thumb_worker = std::thread([this] { run_thumb_worker(); });
        worker = std::thread([this] { work(); });
        MSG msg{};
        BOOL result;
        while ((result = GetMessageW(&msg, nullptr, 0, 0)) > 0) {
            TranslateMessage(&msg); DispatchMessageW(&msg);
        }
        stop_worker();
        return result < 0 ? 1 : static_cast<int>(msg.wParam);
    }
};

// Hold the session-local lease for all commands that can write state, backups or caches.
constexpr wchar_t lease_name[] = L"Local\\rdWallpapers.DeckWriter.v1";
struct WriterLease {
    HANDLE handle{};
    explicit WriterLease(bool needed) {
        if (!needed) return;
        handle = CreateMutexW(nullptr, FALSE, lease_name);
        if (!handle) throw std::runtime_error("Cannot open the rdWallpapers writer lease");
        if (GetLastError() == ERROR_ALREADY_EXISTS) {
            CloseHandle(handle); handle = nullptr;
            throw std::runtime_error("rdWallpapers is already active; exit the tray daemon before using a one-shot writer");
        }
    }
    ~WriterLease() { if (handle) CloseHandle(handle); }
};

// A Windows program has no console. When run from a terminal without redirection, write there.
void use_parent_console() {
    if (GetFileType(GetStdHandle(STD_OUTPUT_HANDLE)) != FILE_TYPE_UNKNOWN) return;
    if (!AttachConsole(ATTACH_PARENT_PROCESS)) return;
    FILE* ignored = nullptr;
    freopen_s(&ignored, "CONOUT$", "w", stdout);
    freopen_s(&ignored, "CONOUT$", "w", stderr);
    SetConsoleOutputCP(CP_UTF8);
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    std::wstring command;
    bool accept_unrestorable = false;
    for (int i = 1; i < argc; ++i) {
        const std::wstring argument = argv[i];
        if (argument == L"--accept-unrestorable") accept_unrestorable = true;
        else if (command.empty()) command = argument;
        else command = L"?";
    }
    if (argc == 1) command = L"--daemon";
    const bool daemon_mode = (command == L"--daemon" || command == L"--next");
    // The daemon stays off the terminal: closing that window would end it.
    if (!daemon_mode) use_parent_console();
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (!daemon_mode && command != L"--list" && command != L"--preview" && command != L"--once" && command != L"--restore") {
        std::printf("usage: rdwallpapers --daemon | --next | --list | --preview | --once [--accept-unrestorable] | --restore\n");
        return 2;
    }

    if (command == L"--next") {
        if (HWND target = FindWindowW(owner_class, nullptr)) {
            const UINT cmd_msg = RegisterWindowMessageW(L"rdWallpapers.Command.v1");
            if (cmd_msg != 0) PostMessageW(target, cmd_msg, static_cast<WPARAM>(Command::next), 0);
            return 0;
        }
    }

    // Starting rdWallpapers again opens its settings. "--daemon" is how the settings window starts it.
    if (daemon_mode && command == L"--daemon" && FindWindowW(owner_class, nullptr)) {
        if (argc == 1) open_settings(nullptr);
        return 0;
    }

    try {
        if (daemon_mode) {
            // Another copy may be starting, with no window yet, or just closing. Wait for it instead of failing.
            for (int i = 0; i < 50; ++i) {
                const HANDLE other = OpenMutexW(SYNCHRONIZE, FALSE, lease_name);
                if (!other) break;
                CloseHandle(other);
                if (HWND target = FindWindowW(owner_class, nullptr)) {
                    if (argc == 1) open_settings(nullptr);
                    else if (command == L"--next")
                        PostMessageW(target, RegisterWindowMessageW(L"rdWallpapers.Command.v1"),
                                     static_cast<WPARAM>(Command::next), 0);
                    return 0;
                }
                Sleep(100);
            }
        }
        WriterLease lease(command != L"--list");
        if (command != L"--list") {
            const fs::path data = exe_folder() / "data";
            std::error_code ignored;
            fs::create_directories(data, ignored);
            wlog::open(data / "rdwallpapers.log");
            wlog::info("rdwallpapers " + utf8(command) + " started");
        }
        const core::wic::ComScope com(COINIT_APARTMENTTHREADED);
        if (!com.usable()) throw std::runtime_error("Cannot start COM");
        if (command == L"--list") {
            app::DesktopWallpaper desktop;
            list(desktop);
            return 0;
        }
        if (command == L"--restore") {
            app::DesktopWallpaper desktop;
            restore(desktop, exe_folder() / "data" / "wallpaper_backup.json");
            return 0;
        }
        Session session;
        if (daemon_mode) {
            Daemon daemon(session, command == L"--next");
            const int code = daemon.run();
            wlog::info(std::format("rdwallpapers stopped ({})", code));
            if (code != 0) {
                MessageBoxW(nullptr, L"rdWallpapers stopped because of an error. Details: data\\rdwallpapers.log",
                            L"rdWallpapers", MB_OK | MB_ICONERROR);
            }
            return code;
        }
        session.start();
        app::DesktopWallpaper desktop;
        session.runtime.next_change_utc.reset();
        return tick(desktop, command == L"--once", accept_unrestorable, session);
    } catch (const std::exception& error) {
        wlog::warn(std::string("error: ") + error.what());
        if (daemon_mode) {
            MessageBoxW(nullptr, wide(std::string("rdWallpapers could not start: ") + error.what()).c_str(),
                        L"rdWallpapers", MB_OK | MB_ICONERROR);
        }
        return 1;
    }
}
