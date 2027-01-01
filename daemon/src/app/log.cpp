#include "log.hpp"

#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <mutex>
#include <utility>

namespace rdwallpapers::app::log {
namespace {

constexpr std::uintmax_t kLimit = 1024 * 1024;

std::mutex guard;
std::filesystem::path log_file;  // empty until open()
thread_local std::string latest_warning;

void write(FILE* stream, const char* level, const std::string& text) {
    std::lock_guard lock(guard);
    std::fprintf(stream, "%s\n", text.c_str());
    if (log_file.empty()) return;

    std::error_code ec;
    if (std::filesystem::file_size(log_file, ec) >= kLimit && !ec) {
        auto old = log_file;
        old.replace_extension(L".old" + log_file.extension().wstring());
        MoveFileExW(log_file.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING);
    }
    FILE* out = _wfopen(log_file.c_str(), L"ab");
    if (!out) return;
    SYSTEMTIME now{};
    GetLocalTime(&now);
    std::fprintf(out, "%04u-%02u-%02u %02u:%02u:%02u %s %s\r\n", now.wYear, now.wMonth, now.wDay, now.wHour,
                 now.wMinute, now.wSecond, level, text.c_str());
    std::fclose(out);
}

}  // namespace

void open(const std::filesystem::path& file) {
    std::lock_guard lock(guard);
    log_file = file;
}

void info(const std::string& text) { write(stdout, "info", text); }

void warn(const std::string& text) {
    latest_warning = text;
    write(stderr, "WARN", text);
}

std::string take_warning() { return std::exchange(latest_warning, {}); }

}  // namespace rdwallpapers::app::log
