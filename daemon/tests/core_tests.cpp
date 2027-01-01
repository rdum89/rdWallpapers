// Unit tests for rdwallpapers_core. No test framework dependency.
// All files are created under RDWALLPAPERS_TEST_DIR, which CMake points inside the build folder.

#include "core/compositor.hpp"
#include "core/config.hpp"
#include "core/deck.hpp"
#include "core/layout.hpp"
#include "core/overrides.hpp"
#include "core/scanner.hpp"
#include "core/thumbnails.hpp"
#include "core/tick.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <stop_token>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <windows.h>

namespace fs = std::filesystem;
using namespace rdwallpapers::core;

namespace {

int failures = 0;

#define CHECK(condition)                                                        \
    do {                                                                        \
        if (!(condition)) {                                                     \
            std::printf("  FAIL line %d: %s\n", __LINE__, #condition);          \
            ++failures;                                                         \
        }                                                                       \
    } while (false)

fs::path fresh_dir(const char* name) {
    const auto dir = fs::path(RDWALLPAPERS_TEST_DIR) / name;
    fs::remove_all(dir);
    fs::create_directories(dir);
    return dir;
}

void write_file(const fs::path& path, const std::string& content) {
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << content;
}

std::string read_file(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

// Minimal 24-bit BMP of the requested size in one colour.
std::string bmp(std::uint32_t width, std::uint32_t height, Colour colour = {}) {
    const std::uint32_t row = (width * 3 + 3) / 4 * 4;
    const std::uint32_t pixels = row * height;
    std::string out = "BM";
    const auto put = [&](std::uint32_t value, int bytes) {
        for (int i = 0; i < bytes; ++i) out.push_back(static_cast<char>((value >> (8 * i)) & 0xFF));
    };
    put(54 + pixels, 4); put(0, 4); put(54, 4);
    put(40, 4); put(width, 4); put(height, 4); put(1, 2); put(24, 2);
    put(0, 4); put(pixels, 4); put(2835, 4); put(2835, 4); put(0, 4); put(0, 4);
    for (std::uint32_t y = 0; y < height; ++y) {
        for (std::uint32_t x = 0; x < width; ++x) {
            out.push_back(static_cast<char>(colour.blue));
            out.push_back(static_cast<char>(colour.green));
            out.push_back(static_cast<char>(colour.red));
        }
        out.append(row - width * 3, '\0');
    }
    return out;
}

// 1x1 GIF with the requested number of frames.
std::string gif(int frames) {
    const unsigned char header[] = {'G', 'I', 'F', '8', '9', 'a', 1, 0, 1, 0, 0x80, 0, 0,
                                    0, 0, 0, 0xFF, 0xFF, 0xFF};
    const unsigned char frame[] = {0x2C, 0, 0, 0, 0, 1, 0, 1, 0, 0, 2, 2, 0x44, 0x01, 0};
    std::string out(reinterpret_cast<const char*>(header), sizeof(header));
    for (int i = 0; i < frames; ++i) out.append(reinterpret_cast<const char*>(frame), sizeof(frame));
    out.push_back(0x3B);
    return out;
}

DeckItem item(const std::wstring& name, std::uint32_t width = 3840, std::uint32_t height = 2160,
              bool animated = false) {
    DeckItem result;
    result.image.path = fs::path(L"C:\\lib") / name;
    result.image.width = width;
    result.image.height = height;
    result.image.animated = animated;
    return result;
}

std::vector<DeckItem> numbered(int count) {
    std::vector<DeckItem> items;
    for (int i = 0; i < count; ++i) items.push_back(item(std::to_wstring(i) + L".png"));
    return items;
}

const std::vector<DisplayInfo> kDisplays = {{L"primary", 2560, 1440, true},
                                            {L"tv", 3840, 2160, false}};

// Names given to one display during `ticks` ticks.
std::set<std::wstring> shown_on(ShuffledDeck& deck, const std::wstring& display, int ticks) {
    std::set<std::wstring> names;
    for (int i = 0; i < ticks; ++i) {
        for (const auto& assignment : deck.next(kDisplays)) {
            for (const auto& id : assignment.display_ids) {
                if (id == display) names.insert(assignment.image.filename().wstring());
            }
        }
    }
    return names;
}

// Collects every image of the current cycle, failing on a repeat. Stops when the next cycle starts.
std::set<std::wstring> rest_of_cycle(ShuffledDeck& deck, std::set<std::wstring> seen = {}) {
    const auto cycle = deck.cycle();
    for (int i = 0; i < 100; ++i) {
        const auto assignments = deck.next(kDisplays);
        if (deck.cycle() != cycle) break;
        for (const auto& assignment : assignments) {
            CHECK(seen.insert(assignment.image.filename().wstring()).second);
        }
    }
    return seen;
}

void config_missing_gives_defaults() {
    const auto dir = fresh_dir("config_missing");
    const auto result = load_config(dir / "config.json");
    CHECK(!result.error);
    CHECK(!result.loaded_from_file);
    CHECK(result.config.interval_seconds == 1800);
    CHECK(result.config.library_folders.empty());
    CHECK(result.config.default_border_preset == "picture_frame");
    CHECK(result.config.border_presets.contains("clean_matte"));
}

void config_damaged_is_reported_and_untouched() {
    const auto file = fresh_dir("config_damaged") / "config.json";
    for (const std::string text : {"{ not json", "[]", "{\"interval_seconds\": \"soon\"}",
                                   "{\"auto_pause_on_game\": \"yes\"}"}) {
        write_file(file, text);
        const auto result = load_config(file);
        CHECK(result.error.has_value());
        CHECK(!result.loaded_from_file);
        CHECK(result.config.interval_seconds == 1800);
        CHECK(read_file(file) == text);
    }
}

// An odd interval is kept, and one out of range is adjusted without losing the other settings.
void config_interval_range() {
    const auto file = fresh_dir("config_interval") / "config.json";
    for (const auto& [seconds, expected] : {std::pair{300, 300}, std::pair{1234, 1234}, std::pair{7, 60},
                                            std::pair{-5, 60}, std::pair{9000000, 604800}}) {
        write_file(file, "{\"bezel_offset_px\": 9, \"interval_seconds\": " + std::to_string(seconds) + "}");
        const auto result = load_config(file);
        CHECK(!result.error && result.loaded_from_file);
        CHECK(result.config.interval_seconds == expected);
        CHECK(result.config.bezel_offset_px == 9);
        CHECK(result.note.has_value() == (seconds != expected));
    }
}

void config_partial_and_round_trip() {
    const auto file = fresh_dir("config_round_trip") / "config.json";
    write_file(file, "{\"interval_seconds\": 3600}");
    auto result = load_config(file);
    CHECK(result.loaded_from_file);
    CHECK(result.config.interval_seconds == 3600);
    CHECK(result.config.start_with_windows);

    result.config.library_folders = {fs::path(L"D:\\Pictures\\caf\u00e9")};
    result.config.bezel_offset_px = 42;
    CHECK(!save_config(file, result.config));
    const auto reloaded = load_config(file);
    CHECK(reloaded.loaded_from_file);
    CHECK(reloaded.config.library_folders == result.config.library_folders);
    CHECK(reloaded.config.bezel_offset_px == 42);
}

void overrides_round_trip_ignores_case() {
    const auto file = fresh_dir("overrides") / "overrides.json";
    OverrideMap overrides;
    overrides[override_key(L"C:\\lib\\A.png")].excluded = true;
    CHECK(!save_overrides(file, overrides));
    const auto loaded = load_overrides(file);
    CHECK(!loaded.error);
    CHECK(loaded.overrides.contains(override_key(L"c:\\LIB\\a.PNG")));

    const auto items = make_deck_items({item(L"a.png").image}, loaded.overrides);
    CHECK(items.size() == 1 && items[0].excluded);

    write_file(file, "{ broken");
    const auto damaged = load_overrides(file);
    CHECK(damaged.error.has_value());
    CHECK(damaged.overrides.empty());
    CHECK(read_file(file) == "{ broken");
}

void scanner_indexes_supported_files() {
    const auto dir = fresh_dir("scan");
    const auto library = dir / "library";
    write_file(library / "a.bmp", bmp(3, 2));
    write_file(library / "sub" / "b.BMP", bmp(4, 5));
    write_file(library / "still.gif", gif(1));
    write_file(library / "moving.gif", gif(2));
    write_file(library / "notes.txt", "not a picture");
    write_file(library / "broken.jpg", "not a picture");

    const auto cache = dir / "cache" / "library.json";
    for (int pass = 0; pass < 2; ++pass) {  // second pass reads the cache
        const auto result = scan_library({library}, cache);
        CHECK(result.items.size() == 4);
        CHECK(result.issues.size() == 1);
        for (const auto& found : result.items) {
            const auto name = found.path.filename().string();
            if (name == "a.bmp") CHECK(found.width == 3 && found.height == 2);
            if (name == "b.BMP") CHECK(found.width == 4 && found.height == 5);
            CHECK(found.animated == (name == "moving.gif"));
        }
        CHECK(fs::exists(cache));
    }

    fs::remove(library / "a.bmp");
    CHECK(scan_library({library}, cache).items.size() == 3);

    // Files kept online are left out without being opened, unless they are already known.
    write_file(library / "online.bmp", bmp(5, 5));
    CHECK(SetFileAttributesW((library / "online.bmp").c_str(), FILE_ATTRIBUTE_OFFLINE));
    auto online = scan_library({library}, cache);
    CHECK(online.items.size() == 3 && online.cloud_only == 1 && online.unreadable == 1);
    CHECK(SetFileAttributesW((library / "online.bmp").c_str(), FILE_ATTRIBUTE_NORMAL));

    // A stopped scan says so and leaves the cache alone.
    const auto cache_before = read_file(cache);
    std::stop_source stopped;
    stopped.request_stop();
    CHECK(scan_library({library}, cache, stopped.get_token()).stopped);
    CHECK(read_file(cache) == cache_before);

    const auto missing = scan_library({dir / "nowhere"}, cache);
    CHECK(missing.items.empty());
    CHECK(!missing.issues.empty());
}

void deck_eligibility() {
    {  // a sub-1440p picture goes to the primary display only on a 1440p+4K setup
        ShuffledDeck deck(1);
        deck.reconcile({item(L"small.png", 1920, 1080), item(L"big.png")});
        CHECK(shown_on(deck, L"tv", 6) == std::set<std::wstring>{L"big.png"});
    }
    {  // unless the library has nothing large enough for the other screen
        ShuffledDeck deck(1);
        deck.reconcile({item(L"small.png", 1920, 1080), item(L"small2.png", 1280, 720), item(L"small3.png", 1600, 900)});
        CHECK((shown_on(deck, L"tv", 30) == std::set<std::wstring>{L"small.png", L"small2.png", L"small3.png"}));
    }
    {  // on a dual-1080p setup, 1920x1080 is eligible on both displays while 720p stays primary-only
        const std::vector<DisplayInfo> dual_1080p = {{L"left", 1920, 1080, true},
                                                     {L"right", 1920, 1080, false}};
        ShuffledDeck deck(1);
        deck.reconcile({item(L"hd.png", 1920, 1080), item(L"tiny.png", 1280, 720)});
        std::set<std::wstring> right_seen;
        for (int i = 0; i < 6; ++i) {
            for (const auto& assignment : deck.next(dual_1080p)) {
                for (const auto& id : assignment.display_ids) {
                    if (id == L"right") right_seen.insert(assignment.image.filename().wstring());
                }
            }
        }
        CHECK(right_seen == std::set<std::wstring>{L"hd.png"});
    }
    {  // unless allowed
        ShuffledDeck deck(1);
        auto small = item(L"small.png", 1920, 1080);
        small.allow_sub1440p_on_4k = true;
        deck.reconcile({small, item(L"big.png")});
        CHECK(shown_on(deck, L"tv", 6).contains(L"small.png"));
    }
    {  // animations follow the same size rule as stills
        ShuffledDeck deck(1);
        deck.reconcile({item(L"qhd.gif", 2560, 1440, true), item(L"uhd.gif", 3840, 2160, true),
                        item(L"odd.gif", 1280, 720, true)});
        CHECK(shown_on(deck, L"primary", 9).contains(L"odd.gif"));
        const auto on_tv = shown_on(deck, L"tv", 9);
        CHECK(on_tv.contains(L"uhd.gif") && !on_tv.contains(L"odd.gif"));
    }
    {  // excluded pictures never appear
        ShuffledDeck deck(1);
        auto excluded = item(L"no.png");
        excluded.excluded = true;
        deck.reconcile({excluded});
        CHECK(deck.next(kDisplays).empty());
    }
    {  // 2.4 or wider, or forced, spans both displays; narrower does not
        for (const auto& [width, height, forced, expected] :
             {std::tuple{5120u, 1440u, false, true}, std::tuple{2400u, 1000u, false, true},
              std::tuple{3440u, 1440u, false, false}, std::tuple{3840u, 2160u, true, true}}) {
            ShuffledDeck deck(1);
            auto wide = item(L"wide.png", width, height);
            wide.force_panoramic = forced;
            deck.reconcile({wide});
            const auto assignments = deck.next(kDisplays);
            CHECK(!assignments.empty() && assignments[0].panoramic == expected);
        }
    }
}

void deck_no_repeats_and_cycle_boundary() {
    for (std::uint32_t seed = 0; seed < 50; ++seed) {
        ShuffledDeck deck(seed);
        deck.reconcile(numbered(10));
        std::set<std::wstring> seen;
        std::set<std::wstring> last;
        for (int tick = 0; tick < 5; ++tick) {
            last.clear();
            for (const auto& assignment : deck.next(kDisplays)) {
                CHECK(seen.insert(assignment.image.filename().wstring()).second);
                last.insert(assignment.image.filename().wstring());
            }
        }
        CHECK(seen.size() == 10);
        CHECK(deck.cycle() == 0);
        const auto first_of_next = deck.next(kDisplays);
        CHECK(deck.cycle() == 1);
        CHECK(first_of_next.size() == 2);
        for (const auto& assignment : first_of_next) {
            CHECK(!last.contains(assignment.image.filename().wstring()));
        }
    }
}

// cycle_complete() drives the end-of-cycle rescan; reshuffle() starts a new order at once.
void deck_cycle_complete_and_reshuffle() {
    for (std::uint32_t seed = 0; seed < 50; ++seed) {
        ShuffledDeck deck(seed);
        deck.reconcile(numbered(10));
        CHECK(!deck.cycle_complete());
        std::set<std::wstring> on_screen;
        for (int tick = 0; tick < 5; ++tick) {
            CHECK(!deck.cycle_complete());
            on_screen.clear();
            for (const auto& assignment : deck.next(kDisplays))
                on_screen.insert(assignment.image.filename().wstring());
        }
        CHECK(deck.cycle_complete());

        deck.reshuffle();
        CHECK(deck.cycle() == 1);
        CHECK(!deck.cycle_complete());
        const auto first = deck.next(kDisplays);
        CHECK(deck.cycle() == 1);  // the reshuffle itself began the cycle
        CHECK(first.size() == 2);
        for (const auto& assignment : first)
            CHECK(!on_screen.contains(assignment.image.filename().wstring()));
    }
    // Reshuffling mid-cycle makes every picture available again.
    ShuffledDeck deck(3);
    deck.reconcile(numbered(10));
    std::set<std::wstring> seen;
    for (const auto& assignment : deck.next(kDisplays)) seen.insert(assignment.image.filename().wstring());
    deck.reshuffle();
    CHECK(rest_of_cycle(deck).size() == 10);
}

// Deadlines in deck_state.json and the resume/missed-tick rule.
void tick_deadline_rules() {
    using namespace std::chrono;
    const Deadline now = sys_days{year{2026} / 11 / 30} + hours{21} + minutes{5} + seconds{9};
    CHECK(format_deadline(now) == "2026-11-30T21:05:09Z");
    CHECK(parse_deadline(std::string("2026-11-30T21:05:09Z")) == now);
    CHECK(!parse_deadline(std::nullopt).has_value());
    for (const char* bad : {"", "2026-11-30T21:05:09", "2026-11-30 21:05:09Z", "2026-11-30T21:05:09Z ", "soon"}) {
        bool threw = false;
        try { (void)parse_deadline(std::string(bad)); } catch (const std::runtime_error&) { threw = true; }
        CHECK(threw);
    }
    CHECK(next_deadline(PlaybackState::playing, now, 1800) == now + seconds{1800});
    CHECK(!next_deadline(PlaybackState::paused, now, 1800).has_value());
    CHECK(!next_deadline(PlaybackState::stopped, now, 1800).has_value());
}

// Preview ignores exclusion and the deck, but still respects which screens suit a picture.
void deck_preview_and_current() {
    auto excluded = item(L"big.png");
    excluded.excluded = true;
    auto shown = ShuffledDeck::preview(excluded, kDisplays);
    CHECK(shown.size() == 2);
    for (const auto& assignment : shown) CHECK(assignment.display_ids.size() == 1 && !assignment.panoramic);

    shown = ShuffledDeck::preview(item(L"small.png", 1920, 1080), kDisplays);
    CHECK(shown.size() == 1 && shown[0].display_ids == std::vector<std::wstring>{L"primary"});

    shown = ShuffledDeck::preview(item(L"wide.png", 7680, 2160), kDisplays);
    CHECK(shown.size() == 1 && shown[0].panoramic && shown[0].display_ids.size() == 2);

    ShuffledDeck deck(4);
    deck.reconcile(numbered(4));
    CHECK(!deck.current_on(L"tv").has_value());
    for (const auto& assignment : deck.next(kDisplays)) {
        for (const auto& id : assignment.display_ids) CHECK(deck.current_on(id) == assignment.image);
    }
    deck.set_current(L"tv", fs::path(L"C:\\lib\\0.png"));
    CHECK(deck.current_on(L"tv") == fs::path(L"C:\\lib\\0.png"));
    // One left out of the slideshow can still be set by hand. It is remembered after a restart, and never dealt.
    auto pictures = numbered(4);
    pictures.push_back(excluded);
    deck.reconcile(pictures);
    deck.set_current(L"tv", excluded.image.path);
    CHECK(deck.current_on(L"tv") == excluded.image.path);
    const auto state = fresh_dir("left_out_state") / "deck.json";
    DeckRuntimeState runtime;
    CHECK(!deck.save_state(state, runtime));
    ShuffledDeck restarted(5);
    restarted.reconcile(pictures);
    CHECK(!restarted.load_state(state, runtime));
    CHECK(restarted.current_on(L"tv") == excluded.image.path);
    for (int i = 0; i < 12; ++i) {
        for (const auto& assignment : restarted.next(kDisplays)) CHECK(assignment.image != excluded.image.path);
    }
    deck.reconcile({});  // pictures removed from the library are no longer reported
    CHECK(!deck.current_on(L"primary").has_value());
    CHECK(!deck.current_on(L"tv").has_value());
}

// Thumbnails are made once, renamed when the file changes, and stale ones are removed.
void thumbnails_made_indexed_and_pruned() {
    CHECK(thumbnail_size({3840, 2160}).width == 640 && thumbnail_size({3840, 2160}).height == 360);
    CHECK(thumbnail_size({1000, 4000}).width == 160 && thumbnail_size({1000, 4000}).height == 640);
    CHECK(thumbnail_size({100, 50}).width == 100);
    CHECK(thumbnail_size({5000, 1}).height == 1);

    const auto dir = fresh_dir("thumbnails");
    const auto library = dir / "library";
    write_file(library / "A.bmp", bmp(1280, 720, {200, 10, 10}));
    write_file(library / "broken.bmp", "BM not really");
    const auto thumbs = dir / "thumbs";
    write_file(thumbs / "keep-me.txt", "not ours");
    write_file(thumbs / "t0123456789abcdef.png", "stale");

    auto scan = scan_library({library}, dir / "library.json");
    LibraryItem broken;
    broken.path = library / "broken.bmp";
    broken.width = broken.height = 10;
    scan.items.push_back(broken);

    auto report = update_thumbnails(scan.items, thumbs, {});
    CHECK(report.made == 1 && report.failed == 1 && report.deleted == 1);
    const auto name = thumbnail_name(scan.items[0]);
    CHECK(fs::exists(thumbs / name));
    CHECK(fs::exists(thumbs / "keep-me.txt"));
    CHECK(!fs::exists(thumbs / "t0123456789abcdef.png"));
    const auto index = read_file(thumbs / "index.json");
    CHECK(index.find("A.bmp") != std::string::npos && index.find("broken.bmp") == std::string::npos);

    CHECK(index.find("\"hue\"") != std::string::npos && index.find("\"done\": 2") != std::string::npos);

    report = update_thumbnails({scan.items[0]}, thumbs, {});
    CHECK(report.made == 0 && report.failed == 0 && report.deleted == 0);

    const auto red = main_colour({2, 1, {0xFFFF0000u, 0xFFFF0000u}});  // OKLCH red is about 0.628 0.258 29
    CHECK(red.hue > 19.0 && red.hue < 39.0 && red.chroma > 0.25 && red.light > 0.6);

    // A stopped batch makes nothing and deletes nothing.
    std::stop_source stopped;
    stopped.request_stop();
    auto unfinished = scan.items[0];
    unfinished.size_bytes += 2;
    report = update_thumbnails({unfinished}, thumbs, {}, stopped.get_token());
    CHECK(report.made == 0 && report.deleted == 0 && fs::exists(thumbs / name));

    auto changed = scan.items[0];
    changed.size_bytes += 1;
    CHECK(thumbnail_name(changed) != name);
    auto other_case = scan.items[0];
    other_case.path = library / "a.BMP";
    CHECK(thumbnail_name(other_case) == name);
}

void replace_file_writes_and_overwrites() {
    const auto dir = fresh_dir("replace_file");
    CHECK(!replace_file(dir / "status.json", "one").has_value());
    CHECK(!replace_file(dir / "status.json", "two").has_value());
    CHECK(read_file(dir / "status.json") == "two");
    CHECK(!fs::exists(dir / "status.json.tmp"));
    CHECK(replace_file(dir / "missing" / "status.json", "x").has_value());
    CHECK(!replace_file(dir / "config.json", "damaged", /*durable=*/true).has_value());
    CHECK(set_aside(dir / "config.json"));
    CHECK(!fs::exists(dir / "config.json") && read_file(dir / "config.damaged.json") == "damaged");
    CHECK(!set_aside(dir / "config.json"));
}

// With as many pictures as displays, everything is on screen when a cycle ends.
void deck_small_library_keeps_advancing() {
    ShuffledDeck deck(1);
    deck.reconcile(numbered(2));
    CHECK(deck.next(kDisplays).size() == 2);
    int later_assignments = 0;
    for (int tick = 0; tick < 5; ++tick) later_assignments += static_cast<int>(deck.next(kDisplays).size());
    CHECK(later_assignments > 0);
}

void deck_files_added_and_removed_mid_cycle() {
    for (std::uint32_t seed = 0; seed < 50; ++seed) {
        ShuffledDeck added(seed);
        added.reconcile(numbered(6));
        std::set<std::wstring> seen;
        for (const auto& assignment : added.next(kDisplays)) seen.insert(assignment.image.filename().wstring());
        added.reconcile(numbered(10));
        CHECK(rest_of_cycle(added, seen).size() == 10);

        ShuffledDeck removed(seed);
        removed.reconcile(numbered(10));
        removed.next(kDisplays);
        removed.reconcile(numbered(4));
        for (const auto& name : shown_on(removed, L"primary", 8)) CHECK(name < L"4");
    }
}

void deck_every_panoramic_appears_each_cycle() {
    for (std::uint32_t seed = 0; seed < 50; ++seed) {
        ShuffledDeck deck(seed);
        auto items = numbered(8);
        for (const auto* name : {L"p0.png", L"p1.png", L"p2.png"}) items.push_back(item(name, 5120, 1440));
        deck.reconcile(items);
        CHECK(rest_of_cycle(deck).size() == 11);
    }
}

bool same(const Placement& p, int x, int y, std::uint32_t width, std::uint32_t height) {
    return p.x == x && p.y == y && p.width == width && p.height == height;
}

void layout_fit_modes_and_frames() {
    const Size screen{2560, 1440};
    CHECK(same(place_fit(FitMode::fill, {4000, 2000}, screen), -160, 0, 2880, 1440));
    CHECK(same(place_fit(FitMode::fit, {4000, 2000}, screen), 0, 80, 2560, 1280));
    CHECK(same(place_fit(FitMode::stretch, {4000, 2000}, screen), 0, 0, 2560, 1440));
    CHECK(same(place_fit(FitMode::center, {1920, 1080}, screen), 320, 180, 1920, 1080));
    CHECK(same(place_framed({1920, 1080}, screen, 64), 320, 180, 1920, 1080));
    CHECK(same(place_framed({2550, 1000}, screen, 64), 64, 243, 2432, 954));
}

void layout_panoramic_follows_screen_arrangement() {
    const std::vector<ScreenRect> screens = {{0, 0, 2560, 1440}, {2560, -359, 3840, 2160}};
    const auto flush = place_panoramic({7680, 2160}, screens, 0);
    CHECK(flush.size() == 2);
    CHECK(same(flush.at(0), 0, 0, 5120, 1440));
    CHECK(same(flush.at(1), -3840, 0, 7680, 2160));

    const auto taller = place_panoramic({12800, 4000}, screens, 0);
    CHECK(taller.size() == 2);
    CHECK(same(taller.at(0), 0, -80, 5120, 1600));
    CHECK(same(taller.at(1), -3840, -120, 7680, 2400));

    const auto gapped = place_panoramic({7680, 2160}, screens, 100);
    CHECK(gapped.size() == 2);
    CHECK(same(gapped.at(0), 0, -9, 5187, 1459));
    CHECK(same(gapped.at(1), -3940, -14, 7780, 2188));

    // When the 4K screen sits to the left of the 1440p primary, outputs stay aligned to input order.
    const std::vector<ScreenRect> reversed = {{0, 0, 2560, 1440}, {-3840, -359, 3840, 2160}};
    const auto flipped = place_panoramic({7680, 2160}, reversed, 0);
    CHECK(flipped.size() == 2);
    CHECK(same(flipped.at(0), -2560, 0, 5120, 1440));
    CHECK(same(flipped.at(1), 0, 0, 7680, 2160));
}

// The parts of a moving wallpaper that go on each screen.
void layout_panoramic_crops_split_the_picture() {
    const auto is = [](const Crop& c, std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t h) {
        return c.x == x && c.y == y && c.width == w && c.height == h;
    };
    // Two 16:9 screens of different sizes each get exactly half of a 32:9 picture.
    auto parts = panoramic_crops({3840, 1080}, {{0, 0, 2560, 1440}, {2560, -359, 3840, 2160}}, 0);
    CHECK(parts.size() == 2 && is(parts.at(0), 0, 0, 1920, 1080) && is(parts.at(1), 1920, 0, 1920, 1080));
    parts = panoramic_crops({3840, 1080}, {{0, 0, 2560, 1440}, {-3840, -359, 3840, 2160}}, 0);
    CHECK(parts.size() == 2 && is(parts.at(0), 1920, 0, 1920, 1080) && is(parts.at(1), 0, 0, 1920, 1080));
    // A 16:9 picture loses its top and bottom; an ultrawide next to a 16:9 screen gets the larger share.
    parts = panoramic_crops({3840, 2160}, {{0, 0, 1920, 1080}, {1920, 0, 1920, 1080}}, 0);
    CHECK(parts.size() == 2 && is(parts.at(0), 0, 540, 1920, 1080) && is(parts.at(1), 1920, 540, 1920, 1080));
    parts = panoramic_crops({3840, 1080}, {{0, 0, 3440, 1440}, {3440, 0, 1920, 1080}}, 0);
    CHECK(parts.size() == 2 && parts.at(0).width > parts.at(1).width);
    // One above the other, and every part stays inside the picture even with a large gap.
    parts = panoramic_crops({1920, 2160}, {{0, 0, 1920, 1080}, {0, 1080, 1920, 1080}}, 0);
    CHECK(parts.size() == 2 && is(parts.at(0), 0, 0, 1920, 1080) && is(parts.at(1), 0, 1080, 1920, 1080));
    for (const auto& part : panoramic_crops({3840, 1080}, {{0, 0, 2560, 1440}, {2560, -359, 3840, 2160}}, 300))
        CHECK(part.width > 0 && part.x + part.width <= 3840 && part.height > 0 && part.y + part.height <= 1080);
    CHECK(panoramic_crops({0, 0}, {{0, 0, 1920, 1080}}, 0).empty());
}

// Screens that are not side by side (overlapping x-ranges) fall back to the bounding-box layout
// instead of the single-row strip model, so each screen gets the part of the picture it actually
// sits under rather than a horizontal slice as if every screen were in one row.
void layout_panoramic_handles_stacked_screens() {
    const std::vector<ScreenRect> stacked = {{0, 0, 2560, 1440}, {0, 1440, 2560, 1440}};
    const auto placed = place_panoramic({2560, 2880}, stacked, 0);
    CHECK(placed.size() == 2);
    CHECK(same(placed.at(0), 0, 0, 2560, 2880));
    CHECK(same(placed.at(1), 0, -1440, 2560, 2880));
}

void frame_styles_from_config() {
    auto presets = load_config(fresh_dir("styles") / "config.json").config.border_presets;
    CHECK(make_frame_style("solid", presets).style.margin() == 0);
    CHECK(make_frame_style("clean_matte", presets).style.margin() == 20);
    CHECK(make_frame_style("picture_frame", presets).style.margin() == 64);
    CHECK(make_frame_style("sampled_edge", presets).style.sample_edge);
    presets["picture_frame"]["style"] = "museum_mat";
    CHECK(make_frame_style("picture_frame", presets).style.margin() == 104);
    CHECK(make_frame_style("nope", presets).error.has_value());
    presets["solid"]["bg_color"] = "blue";
    CHECK(make_frame_style("solid", presets).error.has_value());
}

void compositor_renders_expected_pixels() {
    const auto dir = fresh_dir("compose");
    const Colour red{255, 0, 0};
    const Colour back{1, 2, 3};
    const auto source = dir / "red.bmp";
    write_file(source, bmp(40, 20, red));
    const auto original = read_file(source);

    const auto fit = render_fitted(source, {100, 100}, FitMode::fit, back);
    CHECK(!fit.error);
    if (!fit.error) CHECK(fit.canvas.at(50, 50) == red && fit.canvas.at(50, 10) == back);

    for (const auto mode : {FitMode::fill, FitMode::stretch, FitMode::tile}) {
        const auto result = render_fitted(source, {100, 100}, mode, back);
        CHECK(!result.error);
        if (!result.error) CHECK(result.canvas.at(0, 0) == red && result.canvas.at(99, 99) == red);
    }

    const auto presets = load_config(dir / "config.json").config.border_presets;
    const auto framed = render_framed(source, {400, 300}, make_frame_style("picture_frame", presets).style);
    CHECK(!framed.error);
    if (!framed.error) {
        CHECK(framed.canvas.at(200, 150) == red);
        CHECK((framed.canvas.at(170, 150) == Colour{0xFF, 0xF6, 0xFA}));  // mat
        CHECK((framed.canvas.at(130, 150) == Colour{0x7A, 0x4E, 0x2D}));  // wood
        CHECK((framed.canvas.at(10, 10) == Colour{0x26, 0x20, 0x38}));    // background
    }

    const auto sampled = render_framed(source, {100, 100}, make_frame_style("sampled_edge", presets).style);
    CHECK(!sampled.error);
    if (!sampled.error) CHECK((sampled.canvas.at(0, 0) == Colour{216, 0, 0}));

    const auto panorama = render_panoramic(source, {{0, 0, 100, 100}, {100, -20, 150, 150}}, 5, back);
    CHECK(!panorama.error);
    CHECK(panorama.canvases.size() == 2);
    if (panorama.canvases.size() == 2) {
        CHECK(panorama.canvases[0].width == 100 && panorama.canvases[1].width == 150);
        CHECK(panorama.canvases[0].at(50, 50) == red && panorama.canvases[1].at(75, 75) == red);
    }

    // Equal-height split across mixed-resolution 16:9 screens: left half red, right half blue.
    const Colour blue{0, 0, 255};
    Canvas split_src{128, 36, std::vector<std::uint32_t>(128 * 36, 0xFF0000FFu)};
    for (std::uint32_t y = 0; y < 36; ++y) {
        for (std::uint32_t x = 0; x < 64; ++x) split_src.pixels[y * 128 + x] = 0xFFFF0000u;
    }
    const auto split_path = dir / "split.bmp";
    CHECK(!save_bmp(split_path, split_src));
    const auto mixed = render_panoramic(split_path, {{0, 0, 64, 36}, {64, -18, 128, 72}}, 0, back);
    CHECK(!mixed.error);
    CHECK(mixed.canvases.size() == 2);
    if (mixed.canvases.size() == 2) {
        CHECK(mixed.canvases[0].width == 64 && mixed.canvases[0].height == 36);
        CHECK(mixed.canvases[1].width == 128 && mixed.canvases[1].height == 72);
        CHECK(mixed.canvases[0].at(0, 0) == red && mixed.canvases[0].at(60, 35) == red);
        CHECK(mixed.canvases[1].at(4, 0) == blue && mixed.canvases[1].at(127, 71) == blue);
    }

    if (!fit.error) {
        const auto png = dir / "cache" / "out.png";
        CHECK(!save_png(png, fit.canvas));
        const auto reloaded = render_fitted(png, {100, 100}, FitMode::center, {});
        CHECK(!reloaded.error);
        CHECK(reloaded.canvas.pixels == fit.canvas.pixels);

        const auto bmp_out = dir / "cache" / "out.bmp";
        CHECK(!save_bmp(bmp_out, fit.canvas));
        const auto reloaded_bmp = render_fitted(bmp_out, {100, 100}, FitMode::center, {});
        CHECK(!reloaded_bmp.error);
        CHECK(reloaded_bmp.canvas.pixels == fit.canvas.pixels);
    }

    CHECK(render_fitted(dir / "missing.png", {10, 10}, FitMode::fill, back).error.has_value());
    CHECK(read_file(source) == original);
}

void deck_span_is_panoramic() {
    ShuffledDeck deck(1);
    auto spanned = item(L"span.png");
    spanned.fit_mode = "span";
    deck.reconcile({spanned});
    const auto assignments = deck.next(kDisplays);
    CHECK(assignments.size() == 1 && assignments[0].panoramic);
    auto video = item(L"wide.mp4", 3840, 1080, true);
    video.span_both_screens = true;
    auto shown = ShuffledDeck::preview(video, kDisplays);
    CHECK(shown.size() == 1 && shown[0].panoramic && shown[0].display_ids.size() == 2);
    video.span_both_screens.reset();  // wide enough to span without being asked
    shown = ShuffledDeck::preview(video, kDisplays);
    CHECK(shown.size() == 1 && shown[0].panoramic);
    video.span_both_screens = false;  // too low for the TV when it is not spanned
    shown = ShuffledDeck::preview(video, kDisplays);
    CHECK(shown.size() == 1 && !shown[0].panoramic);
    const auto ordinary = item(L"ordinary.mp4", 3840, 2160, true);
    shown = ShuffledDeck::preview(ordinary, kDisplays);
    CHECK(shown.size() == 2 && !shown[0].panoramic && !shown[1].panoramic);
}

void tick_chooses_fit_or_frame() {
    Config config;
    config.default_border_preset = "picture_frame";
    const Size qhd{2560, 1440};
    const Size fhd{1920, 1080};
    const Size uhd{3840, 2160};

    const auto big = choose_rendering(item(L"big.png"), qhd, config);
    CHECK(!big.framed && big.fit == FitMode::fill);
    const auto qhd_on_4k = choose_rendering(item(L"qhd.png", 2560, 1440), uhd, config);
    CHECK(!qhd_on_4k.framed && qhd_on_4k.fit == FitMode::fill);

    auto small = item(L"small.png", 1920, 1080);
    CHECK(choose_rendering(small, qhd, config).framed);
    CHECK(choose_rendering(small, qhd, config).preset == "picture_frame");
    CHECK(!choose_rendering(small, fhd, config).framed);
    CHECK(choose_rendering(small, fhd, config).fit == FitMode::fill);
    CHECK(choose_rendering(item(L"tiny.png", 1280, 720), fhd, config).framed);
    small.border_preset = "solid";
    small.fit_mode = "center";
    CHECK(choose_rendering(small, qhd, config).framed && choose_rendering(small, qhd, config).preset == "solid");
    small.fit_mode = "stretch";
    CHECK(!choose_rendering(small, qhd, config).framed);
    CHECK(choose_rendering(small, qhd, config).fit == FitMode::stretch);
}

void tick_cache_keeps_current_and_previous() {
    const auto dir = fresh_dir("prune");
    const auto prefix = cache_prefix(L"monitor-a");
    const auto other = cache_prefix(L"monitor-b");
    CHECK(prefix != other);
    for (std::uint64_t stamp = 1; stamp <= 2; ++stamp) write_file(dir / cache_name(prefix, stamp, L".png"), "x");
    for (std::uint64_t stamp = 3; stamp <= 4; ++stamp) write_file(dir / cache_name(prefix, stamp, L".bmp"), "x");
    write_file(dir / cache_name(other, 1, L".bmp"), "x");
    write_file(dir / (prefix + L"_notes.png"), "x");

    CHECK(prune_cache(dir, prefix, 2) == 2);
    CHECK(!fs::exists(dir / cache_name(prefix, 1, L".png")) && !fs::exists(dir / cache_name(prefix, 2, L".png")));
    CHECK(fs::exists(dir / cache_name(prefix, 3, L".bmp")) && fs::exists(dir / cache_name(prefix, 4, L".bmp")));
    CHECK(fs::exists(dir / cache_name(other, 1, L".bmp")));
    CHECK(fs::exists(dir / (prefix + L"_notes.png")));
}

void deck_state_survives_restart() {
    const auto file = fresh_dir("deck_state") / "deck_state.json";
    ShuffledDeck first(1);
    first.reconcile(numbered(10));
    std::set<std::wstring> seen;
    for (int tick = 0; tick < 2; ++tick) {
        for (const auto& assignment : first.next(kDisplays)) seen.insert(assignment.image.filename().wstring());
    }
    DeckRuntimeState runtime;
    runtime.playback = PlaybackState::paused;
    runtime.next_change_utc = "2026-11-29T17:00:00Z";
    CHECK(!first.save_state(file, runtime));

    ShuffledDeck second(99);
    second.reconcile(numbered(10));
    DeckRuntimeState restored;
    CHECK(!second.load_state(file, restored));
    CHECK(restored.playback == PlaybackState::paused);
    CHECK(restored.next_change_utc == runtime.next_change_utc);
    CHECK(rest_of_cycle(second, seen).size() == 10);

    write_file(file, "{ broken");
    CHECK(second.load_state(file, restored).has_value());
    CHECK(read_file(file) == "{ broken");
}

void video_corrupt_file_reports_error() {
    const auto dir = fresh_dir("bad_video");
    const auto bad = dir / "broken.mp4";
    write_file(bad, "not a real mp4 file");

    const auto scan = scan_library({dir}, dir / "cache.json");
    CHECK(scan.items.empty());
    CHECK(!scan.issues.empty());

    const auto frame = render_video_frame(bad, {64, 36}, {1, 2, 3});
    CHECK(frame.error.has_value());
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);  // keep output if a test crashes
    const struct { const char* name; void (*run)(); } tests[] = {
        {"config_missing_gives_defaults", config_missing_gives_defaults},
        {"config_damaged_is_reported_and_untouched", config_damaged_is_reported_and_untouched},
        {"config_interval_range", config_interval_range},
        {"config_partial_and_round_trip", config_partial_and_round_trip},
        {"overrides_round_trip_ignores_case", overrides_round_trip_ignores_case},
        {"deck_eligibility", deck_eligibility},
        {"deck_no_repeats_and_cycle_boundary", deck_no_repeats_and_cycle_boundary},
        {"deck_small_library_keeps_advancing", deck_small_library_keeps_advancing},
        {"deck_files_added_and_removed_mid_cycle", deck_files_added_and_removed_mid_cycle},
        {"deck_every_panoramic_appears_each_cycle", deck_every_panoramic_appears_each_cycle},
        {"deck_state_survives_restart", deck_state_survives_restart},
        {"scanner_indexes_supported_files", scanner_indexes_supported_files},
        {"layout_fit_modes_and_frames", layout_fit_modes_and_frames},
        {"layout_panoramic_follows_screen_arrangement", layout_panoramic_follows_screen_arrangement},
        {"layout_panoramic_crops_split_the_picture", layout_panoramic_crops_split_the_picture},
        {"layout_panoramic_handles_stacked_screens", layout_panoramic_handles_stacked_screens},
        {"frame_styles_from_config", frame_styles_from_config},
        {"compositor_renders_expected_pixels", compositor_renders_expected_pixels},
        {"deck_span_is_panoramic", deck_span_is_panoramic},
        {"tick_chooses_fit_or_frame", tick_chooses_fit_or_frame},
        {"tick_cache_keeps_current_and_previous", tick_cache_keeps_current_and_previous},
        {"deck_cycle_complete_and_reshuffle", deck_cycle_complete_and_reshuffle},
        {"tick_deadline_rules", tick_deadline_rules},
        {"deck_preview_and_current", deck_preview_and_current},
        {"thumbnails_made_indexed_and_pruned", thumbnails_made_indexed_and_pruned},
        {"replace_file_writes_and_overwrites", replace_file_writes_and_overwrites},
        {"video_corrupt_file_reports_error", video_corrupt_file_reports_error},
    };
    for (const auto& test : tests) {
        const int before = failures;
        std::printf("%s\n", test.name);
        try {
            test.run();
        } catch (const std::exception& error) {
            std::printf("  FAIL exception: %s\n", error.what());
            ++failures;
        }
        if (failures == before) std::printf("  ok\n");
    }
    std::printf("%d failed check(s)\n", failures);
    return failures == 0 ? 0 : 1;
}
