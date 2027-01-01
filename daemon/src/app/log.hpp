#pragma once

// Messages from rdwallpapers. Each line goes to the console or redirected output when there is
// one, and to the log file once open() has been called. Safe to call from any thread.

#include <filesystem>
#include <string>

namespace rdwallpapers::app::log {

// Starts appending to `file`. At about 1 MB it is renamed to "<stem>.old<ext>", replacing the
// previous one, and a new file is started.
void open(const std::filesystem::path& file);

void info(const std::string& text);

// Also remembered as this thread's latest warning, for take_warning().
void warn(const std::string& text);

// Returns and clears this thread's latest warning; empty when there was none.
std::string take_warning();

}  // namespace rdwallpapers::app::log
