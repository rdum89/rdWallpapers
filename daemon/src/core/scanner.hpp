#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <stop_token>
#include <string>
#include <vector>

namespace rdwallpapers::core {

struct LibraryItem {
    std::filesystem::path path;
    std::uintmax_t size_bytes = 0;
    std::filesystem::file_time_type modified_time{};
    std::int64_t created_ticks = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    bool animated = false;
    bool operator==(const LibraryItem&) const = default;
};

struct ScanIssue {
    std::filesystem::path path;
    std::string reason;
};

struct ScanResult {
    std::vector<LibraryItem> items;
    std::vector<ScanIssue> issues;
    std::size_t cloud_only = 0;  // left out because opening them would download them (OneDrive and others)
    std::size_t unreadable = 0;  // supported file types that Windows could not open
    bool stopped = false;        // ended by a stop request: the result is incomplete and was not cached
};

// Recursively indexes supported image paths and reads dimensions through WIC.
// A file with no installed WIC decoder is reported in issues and is not indexed.
// Decoded metadata is reused when file size and modification time match the cache entry.
ScanResult scan_library(const std::vector<std::filesystem::path>& folders,
                        const std::filesystem::path& cache_file, std::stop_token stop = {});

} // namespace rdwallpapers::core
